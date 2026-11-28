#pragma once

#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>

namespace labchat::storage {

struct RedisConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;
    std::string password;
};

class RedisPresence {
  public:
    explicit RedisPresence(RedisConfig config = {});

    bool set_online(std::uint64_t user_id, std::string_view username);
    bool set_offline(std::uint64_t user_id);
    bool publish(std::string_view channel, std::string_view payload);
    bool consume_verification(std::string_view email, std::string_view code);

  private:
    bool command(std::string_view command, std::string &response) const;
    static std::string resp_command(std::initializer_list<std::string_view> parts);

    RedisConfig config_;
    mutable std::mutex mutex_;
};

RedisConfig redis_config_from_environment();

} // namespace labchat::storage
