#pragma once
#include "platform/storage/sql.hpp"
#include "event_queue.hpp"
#include "platform/cluster/coordinator.hpp"
#include "storage/redis_cache.hpp"
#include <functional>
#include <shared_mutex>
#include <unordered_map>

namespace labchat::platform {
class Service {
  public:
    using Emit = std::function<void(Id, const Json &)>;
    using Completion = std::function<void(Json)>;
    Service(storage::DatabaseConfig config, storage::RedisConfig redis);
    ~Service();
    void shutdown();
    void request_async(const Json &request, Completion completion);
    void set_emit(Emit emit);
    bool session_valid(const std::string &token, Id user_id) const;

  private:
    Json request(const Json &request);
    struct Session {
        Id user_id;
        std::chrono::steady_clock::time_point expires;
    };
    Sql sql_;
    storage::RedisConfig redis_;
    mutable std::shared_mutex session_mutex_;
    std::unordered_map<std::string, Session> sessions_;
    std::unordered_map<Id, std::string> active_;
    EventQueue events_;
    std::unique_ptr<Coordinator> coordinator_;
    struct PendingSend {
        Id uid;
        std::string token;
        Json params;
        Completion completion;
        std::chrono::steady_clock::time_point deadline;
        bool isolated{false};
    };
    std::mutex send_mutex_;
    std::condition_variable send_ready_;
    std::vector<std::deque<std::shared_ptr<PendingSend>>> send_queues_;
    std::vector<std::thread> send_threads_;
    std::size_t send_outstanding_{0};
    bool send_stopping_{false};
    std::size_t batch_size_;
    std::uint32_t batch_wait_ms_;
    std::size_t queue_capacity_;
    void batch_loop(std::size_t partition);
    void enqueue_send(Id uid, const Json &p, const std::string &token, Completion completion);
    struct PreparedSend {
        Id uid{}, mid{};
        std::string key, client;
        Json content, sender, result, reply;
        std::vector<std::pair<Id, Id>> recipients;
    };
    struct SendContext {
        std::unordered_map<std::string, std::vector<std::pair<Id, Id>>> members;
        std::unordered_set<std::string> friendships, attachments;
    };
    PreparedSend prepare_send(Sql::Connection &db, const PendingSend &job,
                              const Json &sender, SendContext &context);
    void persist_sends(Sql::Connection &db, const std::vector<PreparedSend *> &messages,
                       std::vector<std::pair<Id, Json>> &outgoing);
    Json auth(const std::string &op, const Json &p, const std::string &token);
    Json accounts(Id uid, const std::string &op, const Json &p);
    Json social(Id uid, const std::string &op, const Json &p);
    Json groups(Id uid, const std::string &op, const Json &p);
    Json messaging(Id uid, const std::string &op, const Json &p);
    Json conversations(Sql::Connection &db, Id uid, const Json &p);
    Json acknowledge(Sql::Connection &db, Id uid, const Json &p);
    Json attachments(Id uid, const std::string &op, const Json &p);
    Id authenticate(const std::string &token) const;
    void revoke(Id uid);
    Json profile(Sql::Connection &db, Id uid);
    static Json profile_row(const std::vector<std::string> &row);
    Json update_avatar(Id uid, const Json &params);
    void publish_profile(Sql::Connection &db, Id uid, Json user);
    void notify(Id uid, const std::string &event, Json data = Json::object());
    bool friends(Sql::Connection &db, Id first, Id second);
    void befriend(Sql::Connection &db, Id first, Id second);
    Id managed_actor(Sql::Connection &db, Id uid, const Json &p);
    Json group_info(Sql::Connection &db, Id gid);
    std::string member_role(Sql::Connection &db, Id gid, Id uid);
    void add_member(Sql::Connection &db, Id gid, Id uid);
    bool can_read(Sql::Connection &db, Id uid, const std::string &conversation, Id message_id = 0);
    Json message_json(Sql::Connection &db, const std::vector<std::string> &row, Id uid);
    std::vector<Json> message_page(Sql::Connection &db,
                                  const std::vector<std::vector<std::string>> &rows, Id uid);
};
std::string required_text(const Json &p, const char *key, std::size_t maximum = 4096);
Id required_id(const Json &p, const char *key);
std::size_t page_limit(const Json &p);
} // namespace labchat::platform
