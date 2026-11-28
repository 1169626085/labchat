#include "redis_cache.hpp"

#include <cerrno>
#include <cstdlib>
#include <initializer_list>
#include <netdb.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace labchat::storage {
namespace {

std::uint16_t parse_port(const char *value, std::uint16_t fallback) {
    if (!value || !*value)
        return fallback;
    char *end = nullptr;
    const auto parsed = std::strtoul(value, &end, 10);
    return end && *end == '\0' && parsed > 0 && parsed <= 65535 ? static_cast<std::uint16_t>(parsed)
                                                                : fallback;
}

} // namespace

RedisPresence::RedisPresence(RedisConfig config) : config_(std::move(config)) {}

std::string RedisPresence::resp_command(std::initializer_list<std::string_view> parts) {
    std::string result = "*" + std::to_string(parts.size()) + "\r\n";
    for (const auto part : parts)
        result += "$" + std::to_string(part.size()) + "\r\n" + std::string(part) + "\r\n";
    return result;
}

bool RedisPresence::command(std::string_view command_value, std::string &response) const {
    std::lock_guard lock(mutex_);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *addresses = nullptr;
    const auto service = std::to_string(config_.port);
    if (::getaddrinfo(config_.host.c_str(), service.c_str(), &hints, &addresses) != 0)
        return false;

    int fd = -1;
    for (auto *address = addresses; address; address = address->ai_next) {
        fd = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0)
            continue;
        timeval timeout{0, 200000};
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        if (::connect(fd, address->ai_addr, address->ai_addrlen) == 0)
            break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(addresses);
    if (fd < 0)
        return false;

    const auto send_all = [fd](std::string_view value) {
        std::size_t offset = 0;
        while (offset < value.size()) {
            const auto sent =
                ::send(fd, value.data() + offset, value.size() - offset, MSG_NOSIGNAL);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR)
                continue;
            return false;
        }
        return true;
    };
    const auto receive_response = [fd](std::string &output) {
        char buffer[1024];
        const auto received = ::recv(fd, buffer, sizeof(buffer) - 1, 0);
        if (received <= 0)
            return false;
        output.assign(buffer, static_cast<std::size_t>(received));
        return output.front() != '-';
    };
    if (!config_.password.empty()) {
        if (!send_all(resp_command({"AUTH", config_.password})) || !receive_response(response)) {
            ::close(fd);
            return false;
        }
    }
    if (!send_all(command_value)) {
        ::close(fd);
        return false;
    }
    if (!receive_response(response)) {
        ::close(fd);
        return false;
    }
    ::close(fd);
    return response.front() == '+' || response.front() == ':' || response.front() == '$';
}

bool RedisPresence::set_online(std::uint64_t user_id, std::string_view username) {
    const auto key = "labchat:presence:" + std::to_string(user_id);
    std::string response;
    return command(resp_command({"SETEX", key, "3600", username}), response);
}

bool RedisPresence::set_offline(std::uint64_t user_id) {
    const auto key = "labchat:presence:" + std::to_string(user_id);
    std::string response;
    return command(resp_command({"DEL", key}), response);
}

bool RedisPresence::publish(std::string_view channel, std::string_view payload) {
    std::string response;
    return command(resp_command({"PUBLISH", channel, payload}), response);
}

bool RedisPresence::consume_verification(std::string_view email, std::string_view code) {
    const std::string key = "labchat:verify:" + std::string(email);
    const std::string attempts = key + ":attempts";
    const std::string script =
        "local n=redis.call('INCR',KEYS[2]); if n==1 then redis.call('EXPIRE',KEYS[2],600) end; "
        "if n>10 then return 0 end; if redis.call('GET',KEYS[1])==ARGV[1] then "
        "redis.call('DEL',KEYS[1],KEYS[2]); return 1 end; return 0";
    std::string response;
    return command(resp_command({"EVAL", script, "2", key, attempts, code}), response) &&
           response.starts_with(":1\r\n");
}

RedisConfig redis_config_from_environment() {
    RedisConfig config;
    if (const char *value = std::getenv("LABCHAT_REDIS_HOST"); value && *value)
        config.host = value;
    config.port = parse_port(std::getenv("LABCHAT_REDIS_PORT"), config.port);
    if (const char *value = std::getenv("LABCHAT_REDIS_PASSWORD"); value)
        config.password = value;
    return config;
}

} // namespace labchat::storage
