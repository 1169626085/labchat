#pragma once
#include "redis_connection.hpp"
#include "platform/storage/sql.hpp"
#include <atomic>
#include <functional>
#include <thread>

namespace labchat::platform {
// Optional multi-instance mode: authoritative shared sessions plus Redis Pub/Sub
// for live events. Persisted inbox/history provide recovery across a bus outage.
class Coordinator {
  public:
    using Receive = std::function<void(Id, Json)>;
    Coordinator(storage::RedisConfig config, std::string name, Receive receive);
    ~Coordinator();
    Id authenticate(const std::string &digest) const;
    void issue(Id uid, const std::string &digest);
    void revoke(Id uid);
    void publish(Id uid, const Json &event);
  private:
    RedisReply command(const std::vector<std::string> &parts) const;
    void subscribe();
    void loop();
    storage::RedisConfig config_;
    std::string prefix_, channel_, instance_;
    Receive receive_;
    RedisConnection subscriber_;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};
}
