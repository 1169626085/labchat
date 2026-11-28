#include "redis_connection.hpp"
#include "platform/storage/sql.hpp"
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace labchat::platform {
namespace {
[[noreturn]] void unavailable() { throw Error("CACHE_UNAVAILABLE", "共享会话服务暂时不可用"); }
}
RedisConnection::~RedisConnection() { close(); }
void RedisConnection::close() { if (fd_ >= 0) ::close(fd_); fd_ = -1; buffer_.clear(); }
void RedisConnection::connect() {
    addrinfo hints{}, *addresses = nullptr;
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    if (::getaddrinfo(config_.host.c_str(), std::to_string(config_.port).c_str(), &hints, &addresses)) unavailable();
    for (auto *address = addresses; address; address = address->ai_next) {
        fd_ = ::socket(address->ai_family, SOCK_STREAM | SOCK_CLOEXEC, address->ai_protocol);
        if (fd_ < 0) continue;
        const auto flags = ::fcntl(fd_, F_GETFL, 0);
        ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
        auto result = ::connect(fd_, address->ai_addr, address->ai_addrlen);
        if (result < 0 && errno == EINPROGRESS) {
            pollfd item{fd_, POLLOUT, 0};
            if (::poll(&item, 1, 1000) > 0) {
                int error = 0; socklen_t size = sizeof(error);
                if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0) result = 0;
            }
        }
        if (result == 0) {
            ::fcntl(fd_, F_SETFL, flags);
            timeval timeout{1, 0};
            ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            int on = 1; ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
            break;
        }
        close();
    }
    ::freeaddrinfo(addresses);
    if (fd_ < 0) unavailable();
    if (!config_.password.empty()) { send({"AUTH", config_.password}); receive(); }
}
void RedisConnection::send(const std::vector<std::string> &parts) {
    std::string bytes = "*" + std::to_string(parts.size()) + "\r\n";
    for (const auto &part : parts) bytes += "$" + std::to_string(part.size()) + "\r\n" + part + "\r\n";
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = ::send(fd_, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) unavailable();
        offset += count;
    }
}
void RedisConnection::fill() {
    char bytes[8192];
    ssize_t count;
    do { count = ::recv(fd_, bytes, sizeof(bytes), 0); } while (count < 0 && errno == EINTR);
    if (count <= 0) unavailable();
    buffer_.append(bytes, count);
    require(buffer_.size() <= 16 * 1024 * 1024, "CACHE_UNAVAILABLE", "共享服务响应过大");
}
std::string RedisConnection::take(std::size_t count) {
    while (buffer_.size() < count) fill();
    auto result = buffer_.substr(0, count); buffer_.erase(0, count); return result;
}
std::string RedisConnection::line() {
    std::size_t end;
    while ((end = buffer_.find("\r\n")) == std::string::npos) fill();
    auto result = buffer_.substr(0, end); buffer_.erase(0, end + 2); return result;
}
RedisReply RedisConnection::receive(unsigned depth) {
    require(depth <= 8, "CACHE_UNAVAILABLE", "共享服务响应格式错误");
    const auto type = take(1)[0];
    const auto value = line();
    RedisReply reply;
    if (type == '+' || type == ':') reply.text = value;
    else if (type == '-') unavailable();
    else if (type == '$' || type == '*') {
        const auto count = std::stoll(value);
        require(count >= -1 && count <= 16 * 1024 * 1024, "CACHE_UNAVAILABLE", "共享服务响应过大");
        if (count == -1) reply.nil = true;
        else if (type == '$') { reply.text = take(count); require(take(2) == "\r\n", "CACHE_UNAVAILABLE", "共享服务响应格式错误"); }
        else {
            require(count <= 1024, "CACHE_UNAVAILABLE", "共享服务响应过大");
            for (long long i = 0; i < count; ++i) reply.items.push_back(receive(depth + 1));
        }
    } else unavailable();
    return reply;
}
RedisReply RedisConnection::command(const std::vector<std::string> &parts) {
    try { if (fd_ < 0) connect(); send(parts); return receive(); }
    catch (...) { close(); throw; } // Never replay a command with an unknown outcome.
}
bool RedisConnection::readable(int timeout_ms) {
    if (!buffer_.empty()) return true;
    pollfd item{fd_, POLLIN, 0};
    const auto count = ::poll(&item, 1, timeout_ms);
    if (count < 0 && errno == EINTR) return false;
    if (count < 0) unavailable();
    return count > 0;
}
}
