#pragma once

#include "database_pool.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef LABCHAT_HAS_MYSQL
#include <mysql.h>
#endif

namespace labchat::storage {

struct DatabaseConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 3306;
    std::string user = "root";
    std::string password;
    std::string database = "labchat";
    std::size_t pool_size = 8;
    std::size_t message_batch_size = 100;
    std::uint32_t message_batch_wait_ms = 5;
    std::size_t message_queue_capacity = 10000;
};

#ifdef LABCHAT_HAS_MYSQL
class MySqlConnectionPool {
public:
    class Lease {
    public:
        Lease() = default;
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept;
        Lease& operator=(Lease&& other) noexcept;
        ~Lease();

        explicit operator bool() const noexcept { return connection_ != nullptr; }
        MYSQL* get() const noexcept { return connection_; }
        void invalidate() noexcept { healthy_ = false; }

    private:
        friend class MySqlConnectionPool;
        Lease(MySqlConnectionPool* pool, MYSQL* connection) noexcept;
        void release() noexcept;
        MySqlConnectionPool* pool_{};
        MYSQL* connection_{};
        bool healthy_{true};
    };

    explicit MySqlConnectionPool(DatabaseConfig config);
    ~MySqlConnectionPool();
    MySqlConnectionPool(const MySqlConnectionPool&) = delete;
    MySqlConnectionPool& operator=(const MySqlConnectionPool&) = delete;
    Lease acquire();

private:
    void release(MYSQL* connection, bool healthy) noexcept;
    DatabaseConfig config_;
    std::mutex mutex_;
    std::condition_variable available_;
    std::vector<MYSQL*> idle_;
    std::size_t total_{};
};
#endif

struct UserRecord {
    std::uint64_t id{};
    std::string username;
    std::string password_hash;
};

struct FriendRequestRecord {
    std::uint64_t id{};
    std::uint64_t from_user_id{};
    std::string from_username;
    std::uint64_t to_user_id{};
    std::string to_username;
    std::string status;
};

struct RoomRecord {
    std::uint64_t id{};
    std::string name;
    std::uint64_t owner_id{};
    std::size_t member_count{};
};

struct RoomInviteRecord {
    std::uint64_t id{};
    std::uint64_t room_id{};
    std::string room_name;
    std::uint64_t inviter_id{};
    std::string inviter_username;
    std::uint64_t invitee_id{};
    std::string invitee_username;
    std::string status;
};

struct MessageRecord {
    std::uint64_t id{};
    std::uint64_t room_id{};
    std::string room_name;
    std::uint64_t sender_id{};
    std::string sender_username;
    std::uint64_t recipient_id{};
    std::string recipient_username;
    std::string text;
    bool room_message{};
};

struct OperationResult {
    bool ok{};
    std::string error;
};

class Database {
public:
    struct MessageBatchStats {
        std::uint64_t batches{};
        std::uint64_t messages{};
        std::size_t largest_batch{};
        std::uint64_t rejected{};
    };

    explicit Database(DatabaseConfig config = {});
    ~Database();

    const DatabaseConfig& config() const noexcept { return config_; }
    bool mysql_backend_available() const noexcept { return mysql_available_; }
    std::string backend_name() const;
    MessageBatchStats message_batch_stats() const noexcept;
    void shutdown_message_batch();

    OperationResult register_user(std::string username,
                                  std::string password_hash,
                                  UserRecord& result);
    bool authenticate(std::string_view username,
                      std::string_view password_hash,
                      UserRecord& result) const;
    std::optional<UserRecord> find_user(std::string_view username) const;
    std::vector<UserRecord> search_users(std::string_view query,
                                         std::size_t limit = 20) const;
    std::vector<UserRecord> list_friends(std::uint64_t user_id) const;

    OperationResult create_friend_request(std::uint64_t from_user_id,
                                          std::string_view target_username,
                                          FriendRequestRecord& result);
    std::vector<FriendRequestRecord> pending_friend_requests(
        std::uint64_t user_id) const;
    std::optional<FriendRequestRecord> friend_request(
        std::uint64_t request_id) const;
    OperationResult respond_friend_request(std::uint64_t request_id,
                                           std::uint64_t user_id,
                                           bool accept);
    bool are_friends(std::uint64_t first, std::uint64_t second) const;

    OperationResult create_room(std::uint64_t owner_id,
                                std::string name,
                                RoomRecord& result);
    std::vector<RoomRecord> list_rooms(std::uint64_t user_id) const;
    bool is_room_member(std::uint64_t room_id, std::uint64_t user_id) const;
    std::optional<RoomRecord> find_room(std::uint64_t room_id) const;
    std::vector<std::uint64_t> room_members(std::uint64_t room_id) const;
    OperationResult join_room(std::uint64_t room_id, std::uint64_t user_id);

    OperationResult create_room_invite(std::uint64_t inviter_id,
                                       std::uint64_t room_id,
                                       std::string_view target_username,
                                       RoomInviteRecord& result);
    std::vector<RoomInviteRecord> pending_room_invites(
        std::uint64_t user_id) const;
    std::optional<RoomInviteRecord> room_invite(std::uint64_t invite_id) const;
    OperationResult respond_room_invite(std::uint64_t invite_id,
                                        std::uint64_t user_id,
                                        bool accept);

    OperationResult store_message(MessageRecord& message,
                                  const std::vector<std::uint64_t>&
                                      offline_recipients);
    void store_message_async(
        MessageRecord message, std::vector<std::uint64_t> offline_recipients,
        std::function<void(OperationResult, MessageRecord)> completion);
    std::vector<MessageRecord> take_offline_messages(std::uint64_t user_id);
    std::vector<MessageRecord> history_direct(std::uint64_t first,
                                               std::uint64_t second,
                                               std::size_t limit) const;
    std::vector<MessageRecord> history_room(std::uint64_t room_id,
                                            std::size_t limit) const;

    static std::vector<std::string> mysql_schema_sql();

private:
    static bool contains_case_insensitive(std::string_view value,
                                          std::string_view query);

#ifdef LABCHAT_HAS_MYSQL
    struct PendingMessage;
    void connect_mysql();
    bool execute_mysql(MYSQL* connection, std::string_view sql);
    bool execute_mysql(MySqlConnectionPool::Lease& lease, std::string_view sql);
    bool execute_transaction(MySqlConnectionPool::Lease& lease,
                             const std::vector<std::string>& statements);
    void load_mysql_users(MYSQL* connection);
    void load_mysql_state(MYSQL* connection);
    std::string mysql_quote(MYSQL* connection, std::string_view value) const;
    void message_batch_loop();
    bool write_message_batch(
        const std::vector<std::shared_ptr<PendingMessage>>& batch);
    std::future<OperationResult> enqueue_message(
        MessageRecord& message, std::vector<std::uint64_t> offline_recipients,
        std::function<void(OperationResult, MessageRecord)> completion = {});
#endif

    DatabaseConfig config_;
    bool mysql_available_{};
#ifdef LABCHAT_HAS_MYSQL
    struct PendingMessage {
        MessageRecord message;
        std::vector<std::uint64_t> offline_recipients;
        std::promise<OperationResult> completion;
        std::function<void(OperationResult, MessageRecord)> callback;
    };
    std::unique_ptr<MySqlConnectionPool> mysql_pool_;
    std::mutex message_queue_mutex_;
    std::condition_variable message_queue_ready_;
    std::deque<std::shared_ptr<PendingMessage>> message_queue_;
    std::thread message_batch_thread_;
    bool message_batch_stopping_{};
    std::atomic<std::uint64_t> message_batch_count_{0};
    std::atomic<std::uint64_t> message_batch_messages_{0};
    std::atomic<std::size_t> largest_message_batch_{0};
    std::atomic<std::uint64_t> rejected_messages_{0};
#endif
    // Lock order: users, rooms, invites/friends. Message and offline locks
    // never nest with those locks.
    mutable std::shared_mutex users_mutex_;
    mutable std::shared_mutex friends_mutex_;
    mutable std::shared_mutex rooms_mutex_;
    mutable std::shared_mutex invites_mutex_;
    mutable std::mutex offline_map_mutex_;
    std::array<std::mutex, 64> offline_user_mutexes_;
    std::uint64_t next_user_id_{1};
    std::uint64_t next_friend_request_id_{1};
    std::uint64_t next_room_id_{1};
    std::uint64_t next_room_invite_id_{1};
    std::atomic<std::uint64_t> next_message_id_{1};
    std::unordered_map<std::uint64_t, UserRecord> users_by_id_;
    std::unordered_map<std::string, std::uint64_t> user_ids_by_name_;
    std::unordered_map<std::uint64_t, FriendRequestRecord> friend_requests_;
    std::unordered_map<std::uint64_t, RoomRecord> rooms_;
    std::unordered_map<std::uint64_t, std::unordered_set<std::uint64_t>>
        room_members_;
    std::unordered_map<std::uint64_t, RoomInviteRecord> room_invites_;
    struct MessageBucket {
        mutable std::mutex mutex;
        std::vector<MessageRecord> messages;
    };
    std::array<MessageBucket, 64> message_buckets_;
    static std::size_t message_bucket(const MessageRecord& message);
    static std::size_t direct_bucket(std::uint64_t first, std::uint64_t second);
    static std::size_t room_bucket(std::uint64_t room_id);
    void cache_message(const MessageRecord& message);
    std::unordered_map<std::uint64_t, std::vector<MessageRecord>> offline_;
#ifdef LABCHAT_HAS_MYSQL
    std::condition_variable offline_pending_done_;
    std::unordered_map<std::uint64_t, std::size_t> offline_pending_;
#endif
};

std::string hash_password(std::string_view password);
DatabaseConfig database_config_from_environment();

}  // namespace labchat::storage
