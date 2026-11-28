#include "relay.hpp"

#include "protocol/protocol.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>

namespace labchat::relay {
namespace {

using protocol::ChatFrame;
using protocol::MessageType;

std::string make_frame(MessageType type, std::uint64_t request_id, std::string body) {
    return protocol::encode_frame(
        {.type = type, .flags = 0, .request_id = request_id, .body = std::move(body)});
}
std::string make_error_body(const char *code, const char *message) {
    return platform::Json{{"code", code}, {"message", message}}.dump();
}
std::string make_system_body(std::string_view event, std::string_view message) {
    return platform::Json{{"event", event}, {"message", message}}.dump();
}
bool is_authenticated(const std::shared_ptr<Client> &client) {
    std::lock_guard lock(client->session_mutex);
    return client->state == SessionState::Authenticated;
}
bool backpressure_expired(const std::shared_ptr<Client> &client) {
    std::lock_guard lock(client->output_mutex);
    return client->write_backpressured &&
           client->pending_output_bytes > kNormalOutputLowWatermark &&
           std::chrono::steady_clock::now() - client->backpressure_since >= kBackpressureTimeout;
}
void complete_request(const std::shared_ptr<Client> &client, const platform::Json &body,
                      std::uint64_t request_id, platform::Json response) noexcept {
    struct Release {
        std::shared_ptr<Client> client;
        ~Release() {
            client->pending_requests.fetch_sub(1);
            client->registry->pending_requests.fetch_sub(1);
        }
    } release{client};
    try {
        if (response.value("ok", false) && body.value("op", std::string{}) == "auth.resume" &&
            body.value("params", platform::Json::object()).value("subscribe", false)) {
            std::lock_guard registry_lock(client->registry->mutex);
            std::lock_guard lock(client->session_mutex);
            if (!client->closing.load()) {
                if (client->user_id) {
                    auto it = client->registry->users.find(client->user_id);
                    if (it != client->registry->users.end()) {
                        it->second.erase(client->id);
                        if (it->second.empty()) client->registry->users.erase(it);
                    }
                }
                client->user_id = response["data"]["user"]["id"].get<std::uint64_t>();
                client->username = response["data"]["user"]["username"].get<std::string>();
                client->token = body.value("token", std::string{});
                client->state = SessionState::Authenticated;
                client->registry->users[client->user_id][client->id] = client;
            }
        }
        try {
            enqueue_frame(
                client, make_frame(MessageType::PlatformResponse, request_id, response.dump()));
        } catch (const std::exception &) {
            send_error(client, request_id, "RESPONSE_TOO_LARGE", "结果过大，请缩小分页数量");
        }
    } catch (...) {
        try { send_error(client, request_id, "INTERNAL", "请求处理失败"); } catch (...) {}
    }
}
void handle_frame(const std::shared_ptr<Client> &client, const ChatFrame &frame) {
    if (frame.type == MessageType::Heartbeat) {
        enqueue_frame(client, make_frame(MessageType::HeartbeatAck, frame.request_id, "{}"), true);
        return;
    }
    if (frame.type != MessageType::PlatformRequest) {
        send_error(client, frame.request_id, "UPGRADE_REQUIRED", "请使用新版 LabChat API");
        return;
    }
    if (client->pending_requests.fetch_add(1) >= 32) {
        client->pending_requests.fetch_sub(1);
        send_error(client, frame.request_id, "BUSY", "并发请求过多");
        return;
    }
    if (client->registry->pending_requests.fetch_add(1) >= client->registry->request_capacity) {
        client->registry->pending_requests.fetch_sub(1);
        client->pending_requests.fetch_sub(1);
        send_error(client, frame.request_id, "BUSY", "全局在途请求已满");
        return;
    }
    try {
        auto body = platform::Json::parse(frame.body);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        const auto op = body.value("op", std::string{});
        const bool expensive = op == "auth.login" || op == "auth.register" || op == "auth.password" || op == "agent.claim";
        auto &pool = expensive ? client->registry->auth_pool : client->registry->database_pool;
        pool->submit([client, body = std::move(body), deadline, request_id = frame.request_id] {
            if (std::chrono::steady_clock::now() >= deadline) {
                send_error(client, request_id, "BUSY", "请求排队超时");
                client->pending_requests.fetch_sub(1);
                client->registry->pending_requests.fetch_sub(1);
                return;
            }
            client->registry->platform->request_async(body, [client, body, request_id](platform::Json response) {
                complete_request(client, body, request_id, std::move(response));
            });
        });
    } catch (const storage::QueueFull &) {
        client->pending_requests.fetch_sub(1);
        client->registry->pending_requests.fetch_sub(1);
        send_error(client, frame.request_id, "BUSY", "业务任务队列已满");
    } catch (const std::exception &) {
        client->pending_requests.fetch_sub(1);
        client->registry->pending_requests.fetch_sub(1);
        send_error(client, frame.request_id, "BAD_JSON", "无效的 JSON 请求");
    }
}

} // namespace

Client::~Client() {
    if (fd >= 0)
        ::close(fd);
}

void close_client(const std::shared_ptr<Client> &client, const char *reason) {
    if (!client || client->closing.exchange(true))
        return;
    {
        std::lock_guard registry_lock(client->registry->mutex);
        client->registry->clients.erase(client->id);
        std::lock_guard session_lock(client->session_mutex);
        if (auto it = client->registry->users.find(client->user_id); it != client->registry->users.end()) {
            it->second.erase(client->id);
            if (it->second.empty()) client->registry->users.erase(it);
        }
        client->state = SessionState::Closing;
    }
    if (client->shard) {
        client->shard->remove_client(client->id);
        client->shard->record_closed();
    }
    std::fprintf(stderr, "closing client=%llu fd=%d: %s\n",
                 static_cast<unsigned long long>(client->id), client->fd, reason);
    if (client->fd >= 0)
        ::shutdown(client->fd, SHUT_RDWR);
}

namespace {

EnqueueResult enqueue_frame_local(const std::shared_ptr<Client> &client, std::string frame,
                                  bool control) {
    if (!client || client->closing.load())
        return EnqueueResult::Closed;
    bool start_writer = false;
    bool close_for_backpressure = false;
    EnqueueResult result = EnqueueResult::Accepted;
    {
        std::lock_guard lock(client->output_mutex);
        if (client->closing.load())
            return EnqueueResult::Closed;
        const auto now = std::chrono::steady_clock::now();
        if (!control) {
            if (client->write_backpressured &&
                client->pending_output_bytes > kNormalOutputLowWatermark) {
                if (now - client->backpressure_since >= kBackpressureTimeout)
                    close_for_backpressure = true;
                else
                    return EnqueueResult::Backpressured;
            }
            if (!close_for_backpressure &&
                (frame.size() > kMaxPendingOutputBytes - client->pending_output_bytes ||
                 client->pending_output_bytes + frame.size() > kNormalOutputHighWatermark)) {
                if (!client->write_backpressured) {
                    client->write_backpressured = true;
                    client->backpressure_since = now;
                }
                result = EnqueueResult::Backpressured;
            }
            if (result == EnqueueResult::Accepted) {
                client->pending_output_bytes += frame.size();
                client->output.push_back(std::move(frame));
            }
        } else if (frame.size() > kMaxControlOutputBytes - client->pending_control_bytes ||
                   frame.size() > kMaxPendingOutputBytes - client->pending_output_bytes) {
            close_for_backpressure = true;
        } else {
            client->pending_control_bytes += frame.size();
            client->pending_output_bytes += frame.size();
            client->control_output.push_back(std::move(frame));
        }
        if (!close_for_backpressure && result == EnqueueResult::Accepted &&
            !client->writer_running) {
            client->writer_running = true;
            start_writer = true;
        }
    }
    if (close_for_backpressure) {
        close_client(client, "outbound queue limit exceeded");
        return EnqueueResult::Closed;
    }
    if (start_writer)
        client->executor->spawn(writer_loop(*client->executor, client));
    return result;
}

} // namespace

EnqueueResult enqueue_frame(const std::shared_ptr<Client> &client, std::string frame,
                            bool control) {
    if (!client || client->closing.load())
        return EnqueueResult::Closed;
    if (!client->shard || client->shard->owns_current_ordered_job())
        return enqueue_frame_local(client, std::move(frame), control);

    auto task = [client, frame = std::move(frame), control]() mutable {
        enqueue_frame_local(client, std::move(frame), control);
    };
    if (!client->shard->post_ordered(std::move(task))) {
        if (!control)
            return EnqueueResult::Backpressured;
        close_client(client, "shard queue is full");
        return EnqueueResult::Closed;
    }
    return EnqueueResult::Accepted;
}

void send_error(const std::shared_ptr<Client> &client, std::uint64_t request_id, const char *code,
                const char *message) {
    enqueue_frame(client,
                  make_frame(MessageType::Error, request_id, make_error_body(code, message)), true);
}

coro::Task<void> writer_loop(coro::UringExecutor &executor, std::shared_ptr<Client> client) {
    while (!client->closing.load()) {
        std::string message;
        bool control = false;
        {
            std::lock_guard lock(client->output_mutex);
            if (!client->control_output.empty()) {
                message = client->control_output.front();
                control = true;
            } else if (!client->output.empty()) {
                message = client->output.front();
            } else {
                client->writer_running = false;
                co_return;
            }
        }
        std::size_t offset = 0;
        try {
            while (offset < message.size()) {
                const int sent = co_await executor.async_send(
                    client->fd, message.data() + offset, message.size() - offset, MSG_NOSIGNAL, 30);
                if (sent <= 0)
                    throw std::system_error(EPIPE, std::system_category(), "send returned zero");
                offset += static_cast<std::size_t>(sent);
            }
        } catch (const std::exception &error) {
            std::fprintf(stderr, "writer client=%llu: %s\n",
                         static_cast<unsigned long long>(client->id), error.what());
            close_client(client, "send failed");
            co_return;
        }
        {
            std::lock_guard lock(client->output_mutex);
            if (control && !client->control_output.empty()) {
                client->pending_control_bytes -= client->control_output.front().size();
                client->pending_output_bytes -= client->control_output.front().size();
                client->control_output.pop_front();
            } else if (!control && !client->output.empty()) {
                client->pending_output_bytes -= client->output.front().size();
                client->output.pop_front();
            }
            if (client->pending_output_bytes <= kNormalOutputLowWatermark) {
                client->write_backpressured = false;
                client->backpressure_since = {};
            }
        }
        if (client->shard)
            client->shard->record_sent();
    }
}

coro::Task<void> client_loop(coro::UringExecutor &executor, std::shared_ptr<Client> client) {
    client->last_activity = std::chrono::steady_clock::now();
    enqueue_frame(
        client, make_frame(MessageType::System, 0, make_system_body("connected", "请先注册或登录")),
        true);
    std::array<std::byte, kReadBufferSize> buffer{};
    try {
        while (!client->closing.load()) {
            const bool authenticated = is_authenticated(client);
            const int timeout = authenticated ? static_cast<int>(kIdleTimeout.count())
                                              : static_cast<int>(kLoginTimeout.count());
            int received = 0;
            try {
                received =
                    co_await executor.async_recv(client->fd, buffer.data(), buffer.size(), timeout);
            } catch (const std::system_error &error) {
                if (error.code().value() == ETIME) {
                    close_client(client, authenticated ? "idle timeout" : "login timeout");
                    co_return;
                }
                if (!executor.stopping())
                    std::fprintf(stderr, "reader client=%llu: %s\n",
                                 static_cast<unsigned long long>(client->id), error.what());
                break;
            }
            if (received == 0)
                break;
            client->last_activity = std::chrono::steady_clock::now();
            const auto frames = client->decoder.feed(
                std::span<const std::byte>(buffer.data(), static_cast<std::size_t>(received)));
            if (client->decoder.failed()) {
                send_error(client, 0, "BAD_FRAME", client->decoder.error_message().c_str());
                break;
            }
            for (const auto &frame : frames) {
                if (client->shard)
                    client->shard->record_received();
                handle_frame(client, frame);
                if (client->closing.load())
                    break;
            }
            if (!client->closing.load() && backpressure_expired(client)) {
                close_client(client, "outbound backpressure timeout");
                break;
            }
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "reader client=%llu: %s\n",
                     static_cast<unsigned long long>(client->id), error.what());
    }
    close_client(client, "peer closed or receive failed");
}

coro::Task<void> accept_loop(coro::UringExecutor &executor,
                             const std::shared_ptr<Registry> &registry, int listen_fd,
                             std::uint64_t *next_id, ShardManager &shards) {
    while (!executor.stopping()) {
        sockaddr_storage peer{};
        socklen_t peer_length = sizeof(peer);
        int fd = -1;
        try {
            fd = co_await executor.async_accept(listen_fd, reinterpret_cast<sockaddr *>(&peer),
                                                &peer_length, 1);
        } catch (const std::system_error &error) {
            if (error.code().value() == ETIME)
                continue;
            if (!executor.stopping())
                std::fprintf(stderr, "accept: %s\n", error.what());
            co_return;
        }
        int no_delay = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
        auto client = std::make_shared<Client>();
        client->registry = registry;
        client->id = (*next_id)++;
        client->fd = fd;
        auto &target = shards.next_shard();
        client->shard = &target;
        client->shard_id = target.id();
        client->executor = &target.executor();
        std::printf("accepted client=%llu fd=%d\n", static_cast<unsigned long long>(client->id),
                    fd);
        if (!target.post([registry, client, &target] {
                if (registry->stopping.load(std::memory_order_acquire)) {
                    close_client(client, "server stopping");
                    return;
                }
                {
                    std::lock_guard lock(registry->mutex);
                    registry->clients.emplace(client->id, client);
                }
                target.add_client(client->id);
                target.executor().spawn(client_loop(target.executor(), client));
            })) {
            close_client(client, "shard queue is full");
        }
    }
}

int make_listener(std::uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    const char *bind_host = std::getenv("LABCHAT_SERVER_HOST");
    if (::inet_pton(AF_INET, bind_host && *bind_host ? bind_host : "127.0.0.1",
                    &address.sin_addr) != 1) {
        ::close(fd);
        errno = EINVAL;
        return -1;
    }
    address.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 ||
        ::listen(fd, SOMAXCONN) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void close_all(const std::shared_ptr<Registry> &registry) {
    std::vector<std::shared_ptr<Client>> clients;
    {
        std::lock_guard lock(registry->mutex);
        for (const auto &[id, client] : registry->clients)
            clients.push_back(client);
    }
    for (const auto &client : clients)
        close_client(client, "server stopping");
}

} // namespace labchat::relay
