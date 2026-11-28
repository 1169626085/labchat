#pragma once
#include "storage/redis_cache.hpp"
#include <vector>

namespace labchat::platform {
struct RedisReply {
    std::string text;
    std::vector<RedisReply> items;
    bool nil{false};
};
class RedisConnection {
  public:
    explicit RedisConnection(storage::RedisConfig config) : config_(std::move(config)) {}
    ~RedisConnection();
    RedisReply command(const std::vector<std::string> &parts);
    RedisReply receive(unsigned depth = 0);
    bool readable(int timeout_ms);
    void close();
  private:
    void connect();
    void send(const std::vector<std::string> &parts);
    std::string take(std::size_t count);
    std::string line();
    void fill();
    storage::RedisConfig config_;
    int fd_{-1};
    std::string buffer_;
};
}
