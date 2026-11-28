#pragma once

#include "database_pool.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace labchat::storage {

struct DatabaseConfig {
    std::string host = "10.195.102.174";
    std::uint16_t port = 3308;
    std::string user = "root";
    std::string password = \"\";
    std::string database = "labchat";
};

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
    explicit Database(DatabaseConfig config = {});
    ~Database();

    const DatabaseConfig& config() const noexcept { return config_; }
    bool mysql_backend_available() const noexcept { return mysql_available_; }
    std::string backend_name() const;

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
    void connect_mysql();
    void execute_mysql(std::string_view sql);
    void load_mysql_users();
    void load_mysql_state();
    std::string mysql_quote(std::string_view value) const;
#endif

    DatabaseConfig config_;
    bool mysql_available_{};
#ifdef LABCHAT_HAS_MYSQL
    void* mysql_connection_{};
#endif
    mutable std::mutex mutex_;
    std::uint64_t next_user_id_{1};
    std::uint64_t next_friend_request_id_{1};
    std::uint64_t next_room_id_{1};
    std::uint64_t next_room_invite_id_{1};
    std::uint64_t next_message_id_{1};
    std::unordered_map<std::uint64_t, UserRecord> users_by_id_;
    std::unordered_map<std::string, std::uint64_t> user_ids_by_name_;
    std::unordered_map<std::uint64_t, FriendRequestRecord> friend_requests_;
    std::unordered_map<std::uint64_t, RoomRecord> rooms_;
    std::unordered_map<std::uint64_t, std::unordered_set<std::uint64_t>>
        room_members_;
    std::unordered_map<std::uint64_t, RoomInviteRecord> room_invites_;
    std::vector<MessageRecord> messages_;
    std::unordered_map<std::uint64_t, std::vector<MessageRecord>> offline_;
};

std::string hash_password(std::string_view password);
DatabaseConfig database_config_from_environment();

}  // namespace labchat::storage

