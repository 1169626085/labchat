#include "chat/relay.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

std::size_t environment_size(const char *name, std::size_t fallback, std::size_t maximum) {
    const char *value = std::getenv(name);
    if (!value || *value == '\0')
        return fallback;
    char *end = nullptr;
    const auto parsed = std::strtoull(value, &end, 10);
    if (end == value || *end != '\0' || parsed == 0)
        return fallback;
    return std::min<std::size_t>(static_cast<std::size_t>(parsed), maximum);
}

void print_metrics(const labchat::relay::ShardManager &shards) {
    for (const auto &metric : shards.metrics()) {
        std::printf("shard=%zu connections=%zu queue=%zu queue_high_watermark=%zu "
                    "received=%llu sent=%llu rejected=%llu closed=%llu\n",
                    metric.shard_id, metric.connections, metric.queue_size,
                    metric.queue_high_watermark,
                    static_cast<unsigned long long>(metric.received_messages),
                    static_cast<unsigned long long>(metric.sent_messages),
                    static_cast<unsigned long long>(metric.rejected_tasks),
                    static_cast<unsigned long long>(metric.closed_connections));
    }
}
} // namespace

int main(int argc, char **argv) {
    std::uint16_t port =
        argc > 1 ? static_cast<std::uint16_t>(std::strtoul(argv[1], nullptr, 10)) : 9999;
    if (port == 0) {
        std::fprintf(stderr, "invalid port\n");
        return 1;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    int listen_fd = labchat::relay::make_listener(port);
    if (listen_fd < 0) {
        std::perror("listen");
        return 1;
    }

    try {
        const auto hardware_threads = std::thread::hardware_concurrency();
        const auto default_shards =
            std::clamp<std::size_t>(hardware_threads == 0 ? 2 : hardware_threads, 1, 16);
        const auto shard_count = environment_size("LABCHAT_IO_SHARDS", default_shards, 16);
        const auto queue_capacity = environment_size("LABCHAT_IO_QUEUE_CAPACITY", 4096, 1 << 20);
        auto shards = std::make_shared<labchat::relay::ShardManager>(shard_count, queue_capacity);
        auto registry = std::make_shared<labchat::relay::Registry>();
        registry->shards = shards;
        auto database_config = labchat::storage::database_config_from_environment();
        registry->platform = std::make_shared<labchat::platform::Service>(
            database_config, labchat::storage::redis_config_from_environment());
        std::weak_ptr<labchat::relay::Registry> weak_registry = registry;
        registry->platform->set_emit([weak_registry](labchat::platform::Id uid,
                                                     const labchat::platform::Json &event) {
            auto shared = weak_registry.lock();
            if (!shared)
                return;
            if (uid == 0 && event.value("event", std::string{}) == "cluster.disconnected") {
                labchat::relay::close_all(shared);
                return;
            }
            std::vector<std::shared_ptr<labchat::relay::Client>> clients;
            {
                std::lock_guard lock(shared->mutex);
                auto it = shared->users.find(uid);
                if (it != shared->users.end())
                    for (const auto &[id, weak] : it->second)
                        if (auto c = weak.lock()) clients.push_back(std::move(c));
            }
            const auto name = event.value("event", std::string{});
            const bool revoked = name == "session.revoked" || name == "session.replaced";
            auto payload = revoked ? labchat::platform::Json{{"event", "session.revoked"},
                                                        {"data", labchat::platform::Json::object()}} : event;
            const auto frame = labchat::protocol::encode_frame(
                {.type = labchat::protocol::MessageType::PlatformEvent, .flags = 0,
                 .request_id = 0, .body = payload.dump()});
            for (auto &c : clients) {
                std::string token;
                bool matches = false;
                {
                    std::lock_guard lock(c->session_mutex);
                    matches = c->user_id == uid;
                    token = c->token;
                }
                if (!matches)
                    continue;
                bool valid = shared->platform->session_valid(token, uid);
                if (revoked && valid)
                    continue;
                if (!revoked && !valid)
                    continue;
                labchat::relay::enqueue_frame(c, frame);
            }
        });
        const auto database_threads = environment_size("LABCHAT_DB_THREADS", 8, 32);
        registry->database_pool =
            std::make_shared<labchat::storage::DatabaseThreadPool>(database_threads,
                environment_size("LABCHAT_DB_QUEUE_CAPACITY", 4096, 65536));
        registry->auth_pool = std::make_shared<labchat::storage::DatabaseThreadPool>(
            environment_size("LABCHAT_AUTH_THREADS", 2, 16), 128);
        registry->request_capacity = environment_size("LABCHAT_REQUEST_CAPACITY", 8192, 65536);
        const auto redis_config = labchat::storage::redis_config_from_environment();
        std::printf("storage: %s, mysql=%s:%u database=%s pool=%zu workers=%zu, redis=%s:%u\n",
                    "MySQL platform v2", database_config.host.c_str(), database_config.port,
                    database_config.database.c_str(), database_config.pool_size, database_threads,
                    redis_config.host.c_str(), redis_config.port);
        std::uint64_t next_id = 1;
        auto &accept_shard = shards->shard(0);
        accept_shard.executor().spawn(labchat::relay::accept_loop(accept_shard.executor(), registry,
                                                                  listen_fd, &next_id, *shards));

        std::printf("LabChat listening on %u with %zu I/O shards (queue=%zu)\n", port,
                    shards->size(), queue_capacity);
        auto next_metrics = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!g_stop) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (std::chrono::steady_clock::now() >= next_metrics) {
                print_metrics(*shards);
                next_metrics = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            }
        }

        registry->stopping.store(true, std::memory_order_release);
        shards->request_stop();
        ::close(listen_fd);
        labchat::relay::close_all(registry);
        registry->database_pool->wait_idle();
        registry->auth_pool->wait_idle();
        registry->platform->shutdown();
        shards->shutdown();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "fatal: %s\n", error.what());
        ::close(listen_fd);
        return 1;
    }
    return 0;
}
