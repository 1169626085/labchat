#include "storage.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <sstream>

#ifdef LABCHAT_HAS_MYSQL
#include <mysql.h>
#endif

namespace labchat::storage {
namespace {

std::string lower_copy(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const unsigned char character : value)
        result.push_back(static_cast<char>(std::tolower(character)));
    return result;
}

std::uint64_t parse_uint_env(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    char* end = nullptr;
    const auto parsed = std::strtoull(value, &end, 10);
    return end && *end == '\0' && parsed <= 65535 ? parsed : fallback;
}

}  // namespace

Database::Database(DatabaseConfig config) : config_(std::move(config)) {
#ifdef LABCHAT_HAS_MYSQL
    connect_mysql();
#else
    mysql_available_ = false;
#endif
}

Database::~Database() {
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_connection_)
        mysql_close(static_cast<MYSQL*>(mysql_connection_));
#endif
}

#ifdef LABCHAT_HAS_MYSQL
void Database::connect_mysql() {
    auto* connection = mysql_init(nullptr);
    if (!connection)
        return;
    unsigned int connect_timeout = 3;
    mysql_options(connection, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
    if (!mysql_real_connect(connection, config_.host.c_str(), config_.user.c_str(),
                           config_.password.c_str(), nullptr, config_.port,
                           nullptr, CLIENT_MULTI_STATEMENTS)) {
        std::fprintf(stderr, "mysql connect %s:%u failed: %s\n",
                     config_.host.c_str(), config_.port, mysql_error(connection));
        mysql_close(connection);
        return;
    }
    mysql_connection_ = connection;
    execute_mysql("CREATE DATABASE IF NOT EXISTS `" + config_.database +
                  "` CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci");
    if (mysql_select_db(connection, config_.database.c_str()) != 0) {
        std::fprintf(stderr, "mysql select database failed: %s\n",
                     mysql_error(connection));
        mysql_close(connection);
        mysql_connection_ = nullptr;
        return;
    }
    for (const auto& statement : mysql_schema_sql())
        execute_mysql(statement);
    load_mysql_users();
    mysql_available_ = true;
    load_mysql_state();
}

void Database::execute_mysql(std::string_view sql) {
    auto* connection = static_cast<MYSQL*>(mysql_connection_);
    if (!connection || mysql_query(connection, std::string(sql).c_str()) != 0)
        if (connection)
            std::fprintf(stderr, "mysql query failed: %s\n", mysql_error(connection));
}

std::string Database::mysql_quote(std::string_view value) const {
    auto* connection = static_cast<MYSQL*>(mysql_connection_);
    if (!connection)
        return {};
    std::string escaped(value.size() * 2 + 1, '\0');
    const auto length = mysql_real_escape_string(
        connection, escaped.data(), value.data(), value.size());
    escaped.resize(length);
    return "'" + escaped + "'";
}

void Database::load_mysql_users() {
    auto* connection = static_cast<MYSQL*>(mysql_connection_);
    if (!connection || mysql_query(connection,
                                  "SELECT id,username,password_hash FROM users") != 0)
        return;
    MYSQL_RES* result = mysql_store_result(connection);
    if (!result)
        return;
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(result)) != nullptr) {
        if (!row[0] || !row[1] || !row[2])
            continue;
        UserRecord user{std::strtoull(row[0], nullptr, 10), row[1], row[2]};
        users_by_id_[user.id] = user;
        user_ids_by_name_[user.username] = user.id;
        next_user_id_ = std::max(next_user_id_, user.id + 1);
    }
    mysql_free_result(result);
}

void Database::load_mysql_state() {
    auto* connection = static_cast<MYSQL*>(mysql_connection_);
    if (!connection)
        return;
    if (mysql_query(connection,
                    "SELECT id,name,owner_id FROM rooms") == 0) {
        if (auto* result = mysql_store_result(connection)) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result)) != nullptr) {
                if (!row[0] || !row[1] || !row[2])
                    continue;
                RoomRecord room{std::strtoull(row[0], nullptr, 10), row[1],
                                 std::strtoull(row[2], nullptr, 10), 0};
                rooms_[room.id] = room;
                next_room_id_ = std::max(next_room_id_, room.id + 1);
            }
            mysql_free_result(result);
        }
    }
    if (mysql_query(connection, "SELECT room_id,user_id FROM room_members") == 0) {
        if (auto* result = mysql_store_result(connection)) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result)) != nullptr) {
                if (!row[0] || !row[1])
                    continue;
                const auto room_id = std::strtoull(row[0], nullptr, 10);
                const auto user_id = std::strtoull(row[1], nullptr, 10);
                room_members_[room_id].insert(user_id);
                if (rooms_.contains(room_id))
                    rooms_[room_id].member_count = room_members_[room_id].size();
            }
            mysql_free_result(result);
        }
    }
    const char* request_sql =
        "SELECT fr.id,fr.from_user_id,uf.username,fr.to_user_id,ut.username,fr.status "
        "FROM friend_requests fr JOIN users uf ON uf.id=fr.from_user_id "
        "JOIN users ut ON ut.id=fr.to_user_id";
    if (mysql_query(connection, request_sql) == 0) {
        if (auto* result = mysql_store_result(connection)) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result)) != nullptr) {
                if (!row[0] || !row[1] || !row[2] || !row[3] || !row[4] || !row[5])
                    continue;
                FriendRequestRecord request{
                    std::strtoull(row[0], nullptr, 10),
                    std::strtoull(row[1], nullptr, 10), row[2],
                    std::strtoull(row[3], nullptr, 10), row[4], row[5]};
                friend_requests_[request.id] = request;
                next_friend_request_id_ = std::max(next_friend_request_id_, request.id + 1);
            }
            mysql_free_result(result);
        }
    }
    const char* invite_sql =
        "SELECT ri.id,ri.room_id,r.name,ri.inviter_id,ui.username,ri.invitee_id,ue.username,ri.status "
        "FROM room_invites ri JOIN rooms r ON r.id=ri.room_id "
        "JOIN users ui ON ui.id=ri.inviter_id JOIN users ue ON ue.id=ri.invitee_id";
    if (mysql_query(connection, invite_sql) == 0) {
        if (auto* result = mysql_store_result(connection)) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result)) != nullptr) {
                if (!row[0] || !row[1] || !row[2] || !row[3] || !row[4] ||
                    !row[5] || !row[6] || !row[7])
                    continue;
                RoomInviteRecord invite{
                    std::strtoull(row[0], nullptr, 10),
                    std::strtoull(row[1], nullptr, 10), row[2],
                    std::strtoull(row[3], nullptr, 10), row[4],
                    std::strtoull(row[5], nullptr, 10), row[6], row[7]};
                room_invites_[invite.id] = invite;
                next_room_invite_id_ = std::max(next_room_invite_id_, invite.id + 1);
            }
            mysql_free_result(result);
        }
    }
    const char* message_sql =
        "SELECT m.id,COALESCE(m.room_id,0),COALESCE(r.name,''),m.sender_id,us.username,"
        "COALESCE(m.recipient_id,0),COALESCE(ur.username,''),m.body "
        "FROM messages m JOIN users us ON us.id=m.sender_id "
        "LEFT JOIN rooms r ON r.id=m.room_id LEFT JOIN users ur ON ur.id=m.recipient_id "
        "ORDER BY m.id";
    if (mysql_query(connection, message_sql) == 0) {
        if (auto* result = mysql_store_result(connection)) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result)) != nullptr) {
                if (!row[0] || !row[1] || !row[2] || !row[3] || !row[4] ||
                    !row[5] || !row[6] || !row[7])
                    continue;
                MessageRecord message{
                    std::strtoull(row[0], nullptr, 10),
                    std::strtoull(row[1], nullptr, 10), row[2],
                    std::strtoull(row[3], nullptr, 10), row[4],
                    std::strtoull(row[5], nullptr, 10), row[6], row[7],
                    std::strtoull(row[1], nullptr, 10) != 0};
                messages_.push_back(message);
                next_message_id_ = std::max(next_message_id_, message.id + 1);
            }
            mysql_free_result(result);
        }
    }
    if (mysql_query(connection,
                    "SELECT om.user_id,m.id,COALESCE(m.room_id,0),COALESCE(r.name,''),m.sender_id,us.username,COALESCE(m.recipient_id,0),COALESCE(ur.username,''),m.body FROM offline_messages om JOIN messages m ON m.id=om.message_id JOIN users us ON us.id=m.sender_id LEFT JOIN rooms r ON r.id=m.room_id LEFT JOIN users ur ON ur.id=m.recipient_id WHERE om.delivered_at IS NULL") == 0) {
        if (auto* result = mysql_store_result(connection)) {
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result)) != nullptr) {
                if (!row[0] || !row[1] || !row[2] || !row[3] || !row[4] ||
                    !row[5] || !row[6] || !row[7] || !row[8])
                    continue;
                offline_[std::strtoull(row[0], nullptr, 10)].push_back(
                    MessageRecord{std::strtoull(row[1], nullptr, 10),
                                  std::strtoull(row[2], nullptr, 10), row[3],
                                  std::strtoull(row[4], nullptr, 10), row[5],
                                  std::strtoull(row[6], nullptr, 10), row[7], row[8],
                                  std::strtoull(row[2], nullptr, 10) != 0});
            }
            mysql_free_result(result);
        }
    }
}
#endif

std::string Database::backend_name() const {
    return mysql_available_ ? "mysql-compatible schema (C API enabled)"
                            : "in-memory compatibility store";
}

OperationResult Database::register_user(std::string username,
                                        std::string password_hash_value,
                                        UserRecord& result) {
    std::lock_guard lock(mutex_);
    if (user_ids_by_name_.contains(username))
        return {false, "username already exists"};
    if (username.empty() || username.size() > 32 || password_hash_value.empty())
        return {false, "username or password is invalid"};

    result = UserRecord{next_user_id_++, std::move(username),
                        std::move(password_hash_value)};
    user_ids_by_name_.emplace(result.username, result.id);
    users_by_id_.emplace(result.id, result);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("INSERT INTO users (id,username,password_hash) VALUES (" +
                      std::to_string(result.id) + "," + mysql_quote(result.username) +
                      "," + mysql_quote(result.password_hash) + ")");
#endif
    return {true, {}};
}

bool Database::authenticate(std::string_view username,
                            std::string_view password_hash_value,
                            UserRecord& result) const {
    std::lock_guard lock(mutex_);
    const auto name_it = user_ids_by_name_.find(std::string(username));
    if (name_it == user_ids_by_name_.end())
        return false;
    const auto user_it = users_by_id_.find(name_it->second);
    if (user_it == users_by_id_.end() ||
        user_it->second.password_hash != password_hash_value)
        return false;
    result = user_it->second;
    return true;
}

std::optional<UserRecord> Database::find_user(std::string_view username) const {
    std::lock_guard lock(mutex_);
    const auto name_it = user_ids_by_name_.find(std::string(username));
    if (name_it == user_ids_by_name_.end())
        return std::nullopt;
    const auto user_it = users_by_id_.find(name_it->second);
    if (user_it == users_by_id_.end())
        return std::nullopt;
    return user_it->second;
}

std::vector<UserRecord> Database::search_users(std::string_view query,
                                               std::size_t limit) const {
    std::vector<UserRecord> result;
    const auto normalized = lower_copy(query);
    std::lock_guard lock(mutex_);
    for (const auto& [id, user] : users_by_id_) {
        if (normalized.empty() || contains_case_insensitive(user.username,
                                                             normalized)) {
            result.push_back(user);
            if (result.size() >= limit)
                break;
        }
    }
    std::sort(result.begin(), result.end(),
              [](const UserRecord& first, const UserRecord& second) {
                  return first.username < second.username;
              });
    return result;
}

std::vector<UserRecord> Database::list_friends(std::uint64_t user_id) const {
    std::vector<UserRecord> result;
    std::lock_guard lock(mutex_);
    for (const auto& [id, request] : friend_requests_) {
        if (request.status != "accepted")
            continue;
        const auto friend_id = request.from_user_id == user_id
                                   ? request.to_user_id
                                   : request.to_user_id == user_id
                                         ? request.from_user_id
                                         : 0;
        if (friend_id == 0)
            continue;
        const auto friend_it = users_by_id_.find(friend_id);
        if (friend_it != users_by_id_.end())
            result.push_back(friend_it->second);
    }
    std::sort(result.begin(), result.end(),
              [](const auto& first, const auto& second) {
                  return first.username < second.username;
              });
    return result;
}

OperationResult Database::create_friend_request(
    std::uint64_t from_user_id, std::string_view target_username,
    FriendRequestRecord& result) {
    std::lock_guard lock(mutex_);
    const auto from_it = users_by_id_.find(from_user_id);
    const auto target_it = user_ids_by_name_.find(std::string(target_username));
    if (from_it == users_by_id_.end() || target_it == user_ids_by_name_.end())
        return {false, "user not found"};
    if (from_user_id == target_it->second)
        return {false, "cannot add yourself"};
    for (const auto& [id, existing] : friend_requests_) {
        if (existing.status == "accepted" &&
            ((existing.from_user_id == from_user_id &&
              existing.to_user_id == target_it->second) ||
             (existing.from_user_id == target_it->second &&
              existing.to_user_id == from_user_id)))
            return {false, "users are already friends"};
    }
    for (const auto& [id, request] : friend_requests_) {
        if (request.status == "pending" &&
            ((request.from_user_id == from_user_id &&
              request.to_user_id == target_it->second) ||
             (request.from_user_id == target_it->second &&
              request.to_user_id == from_user_id)))
            return {false, "friend request is already pending"};
    }

    result.id = next_friend_request_id_++;
    result.from_user_id = from_user_id;
    result.from_username = from_it->second.username;
    result.to_user_id = target_it->second;
    result.to_username = target_it->first;
    result.status = "pending";
    friend_requests_.emplace(result.id, result);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("INSERT INTO friend_requests (id,from_user_id,to_user_id,status) VALUES (" +
                      std::to_string(result.id) + "," +
                      std::to_string(result.from_user_id) + "," +
                      std::to_string(result.to_user_id) + ",'pending')");
#endif
    return {true, {}};
}

std::vector<FriendRequestRecord> Database::pending_friend_requests(
    std::uint64_t user_id) const {
    std::vector<FriendRequestRecord> result;
    std::lock_guard lock(mutex_);
    for (const auto& [id, request] : friend_requests_) {
        if (request.to_user_id == user_id && request.status == "pending")
            result.push_back(request);
    }
    std::sort(result.begin(), result.end(),
              [](const auto& first, const auto& second) {
                  return first.id < second.id;
              });
    return result;
}

std::optional<FriendRequestRecord> Database::friend_request(
    std::uint64_t request_id) const {
    std::lock_guard lock(mutex_);
    const auto it = friend_requests_.find(request_id);
    return it == friend_requests_.end() ? std::nullopt
                                        : std::optional<FriendRequestRecord>(it->second);
}

OperationResult Database::respond_friend_request(std::uint64_t request_id,
                                                 std::uint64_t user_id,
                                                 bool accept) {
    std::lock_guard lock(mutex_);
    const auto it = friend_requests_.find(request_id);
    if (it == friend_requests_.end() || it->second.to_user_id != user_id)
        return {false, "friend request not found"};
    if (it->second.status != "pending")
        return {false, "friend request was already handled"};
    it->second.status = accept ? "accepted" : "rejected";
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("UPDATE friend_requests SET status=" +
                      mysql_quote(it->second.status) + " WHERE id=" +
                      std::to_string(request_id));
#endif
    return {true, {}};
}

bool Database::are_friends(std::uint64_t first, std::uint64_t second) const {
    for (const auto& [id, request] : friend_requests_) {
        if (request.status == "accepted" &&
            ((request.from_user_id == first && request.to_user_id == second) ||
             (request.from_user_id == second && request.to_user_id == first)))
            return true;
    }
    return false;
}

OperationResult Database::create_room(std::uint64_t owner_id,
                                      std::string name,
                                      RoomRecord& result) {
    std::lock_guard lock(mutex_);
    if (!users_by_id_.contains(owner_id))
        return {false, "owner not found"};
    if (name.empty() || name.size() > 64)
        return {false, "room name is invalid"};
    result = RoomRecord{next_room_id_++, std::move(name), owner_id, 1};
    rooms_.emplace(result.id, result);
    room_members_[result.id].insert(owner_id);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_) {
        execute_mysql("INSERT INTO rooms (id,name,owner_id) VALUES (" +
                      std::to_string(result.id) + "," + mysql_quote(result.name) +
                      "," + std::to_string(owner_id) + ")");
        execute_mysql("INSERT INTO room_members (room_id,user_id) VALUES (" +
                      std::to_string(result.id) + "," + std::to_string(owner_id) +
                      ")");
    }
#endif
    return {true, {}};
}

std::vector<RoomRecord> Database::list_rooms(std::uint64_t user_id) const {
    std::vector<RoomRecord> result;
    std::lock_guard lock(mutex_);
    for (const auto& [id, members] : room_members_) {
        if (!members.contains(user_id))
            continue;
        const auto room_it = rooms_.find(id);
        if (room_it == rooms_.end())
            continue;
        auto room = room_it->second;
        room.member_count = members.size();
        result.push_back(std::move(room));
    }
    std::sort(result.begin(), result.end(),
              [](const auto& first, const auto& second) {
                  return first.id < second.id;
              });
    return result;
}

bool Database::is_room_member(std::uint64_t room_id,
                              std::uint64_t user_id) const {
    std::lock_guard lock(mutex_);
    const auto it = room_members_.find(room_id);
    return it != room_members_.end() && it->second.contains(user_id);
}

std::optional<RoomRecord> Database::find_room(std::uint64_t room_id) const {
    std::lock_guard lock(mutex_);
    const auto it = rooms_.find(room_id);
    if (it == rooms_.end())
        return std::nullopt;
    auto room = it->second;
    const auto members = room_members_.find(room_id);
    room.member_count = members == room_members_.end() ? 0 : members->second.size();
    return room;
}

std::vector<std::uint64_t> Database::room_members(std::uint64_t room_id) const {
    std::lock_guard lock(mutex_);
    const auto it = room_members_.find(room_id);
    if (it == room_members_.end())
        return {};
    return {it->second.begin(), it->second.end()};
}

OperationResult Database::join_room(std::uint64_t room_id,
                                     std::uint64_t user_id) {
    std::lock_guard lock(mutex_);
    if (!users_by_id_.contains(user_id) || !rooms_.contains(room_id))
        return {false, "room or user not found"};
    room_members_[room_id].insert(user_id);
    rooms_[room_id].member_count = room_members_[room_id].size();
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("INSERT IGNORE INTO room_members (room_id,user_id) VALUES (" +
                      std::to_string(room_id) + "," + std::to_string(user_id) + ")");
#endif
    return {true, {}};
}

OperationResult Database::create_room_invite(
    std::uint64_t inviter_id, std::uint64_t room_id,
    std::string_view target_username, RoomInviteRecord& result) {
    std::lock_guard lock(mutex_);
    const auto room_it = rooms_.find(room_id);
    const auto inviter_it = users_by_id_.find(inviter_id);
    const auto target_it = user_ids_by_name_.find(std::string(target_username));
    if (room_it == rooms_.end() || inviter_it == users_by_id_.end() ||
        target_it == user_ids_by_name_.end())
        return {false, "room or user not found"};
    if (!room_members_[room_id].contains(inviter_id))
        return {false, "you are not a room member"};
    if (room_members_[room_id].contains(target_it->second))
        return {false, "user is already in the room"};
    for (const auto& [id, invite] : room_invites_) {
        if (invite.status == "pending" && invite.room_id == room_id &&
            invite.invitee_id == target_it->second)
            return {false, "room invite is already pending"};
    }
    result = RoomInviteRecord{next_room_invite_id_++, room_id, room_it->second.name,
                              inviter_id, inviter_it->second.username,
                              target_it->second, target_it->first, "pending"};
    room_invites_.emplace(result.id, result);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("INSERT INTO room_invites (id,room_id,inviter_id,invitee_id,status) VALUES (" +
                      std::to_string(result.id) + "," + std::to_string(room_id) + "," +
                      std::to_string(inviter_id) + "," + std::to_string(result.invitee_id) +
                      ",'pending')");
#endif
    return {true, {}};
}

std::vector<RoomInviteRecord> Database::pending_room_invites(
    std::uint64_t user_id) const {
    std::vector<RoomInviteRecord> result;
    std::lock_guard lock(mutex_);
    for (const auto& [id, invite] : room_invites_) {
        if (invite.invitee_id == user_id && invite.status == "pending")
            result.push_back(invite);
    }
    std::sort(result.begin(), result.end(),
              [](const auto& first, const auto& second) {
                  return first.id < second.id;
              });
    return result;
}

std::optional<RoomInviteRecord> Database::room_invite(
    std::uint64_t invite_id) const {
    std::lock_guard lock(mutex_);
    const auto it = room_invites_.find(invite_id);
    return it == room_invites_.end() ? std::nullopt
                                     : std::optional<RoomInviteRecord>(it->second);
}

OperationResult Database::respond_room_invite(std::uint64_t invite_id,
                                              std::uint64_t user_id,
                                              bool accept) {
    std::lock_guard lock(mutex_);
    const auto it = room_invites_.find(invite_id);
    if (it == room_invites_.end() || it->second.invitee_id != user_id)
        return {false, "room invite not found"};
    if (it->second.status != "pending")
        return {false, "room invite was already handled"};
    it->second.status = accept ? "accepted" : "rejected";
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("UPDATE room_invites SET status=" + mysql_quote(it->second.status) +
                      " WHERE id=" + std::to_string(invite_id));
#endif
    if (accept) {
        room_members_[it->second.room_id].insert(user_id);
        rooms_[it->second.room_id].member_count =
            room_members_[it->second.room_id].size();
#ifdef LABCHAT_HAS_MYSQL
        if (mysql_available_)
            execute_mysql("INSERT IGNORE INTO room_members (room_id,user_id) VALUES (" +
                          std::to_string(it->second.room_id) + "," +
                          std::to_string(user_id) + ")");
#endif
    }
    return {true, {}};
}

OperationResult Database::store_message(
    MessageRecord& message, const std::vector<std::uint64_t>& offline_recipients) {
    std::lock_guard lock(mutex_);
    message.id = next_message_id_++;
    messages_.push_back(message);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("INSERT INTO messages (id,room_id,sender_id,recipient_id,body) VALUES (" +
                      std::to_string(message.id) + "," +
                      (message.room_message ? std::to_string(message.room_id) : "NULL") +
                      "," + std::to_string(message.sender_id) + "," +
                      (message.room_message ? "NULL" : std::to_string(message.recipient_id)) +
                      "," + mysql_quote(message.text) + ")");
#endif
    for (const auto user_id : offline_recipients)
        offline_[user_id].push_back(message);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_) {
        for (const auto user_id : offline_recipients)
            execute_mysql("INSERT INTO offline_messages (user_id,message_id) VALUES (" +
                          std::to_string(user_id) + "," + std::to_string(message.id) + ")");
    }
#endif
    return {true, {}};
}

std::vector<MessageRecord> Database::take_offline_messages(std::uint64_t user_id) {
    std::lock_guard lock(mutex_);
    auto it = offline_.find(user_id);
    if (it == offline_.end())
        return {};
    auto result = std::move(it->second);
    offline_.erase(it);
#ifdef LABCHAT_HAS_MYSQL
    if (mysql_available_)
        execute_mysql("UPDATE offline_messages SET delivered_at=CURRENT_TIMESTAMP WHERE user_id=" +
                      std::to_string(user_id) + " AND delivered_at IS NULL");
#endif
    return result;
}

std::vector<MessageRecord> Database::history_direct(std::uint64_t first,
                                                    std::uint64_t second,
                                                    std::size_t limit) const {
    std::vector<MessageRecord> result;
    std::lock_guard lock(mutex_);
    for (auto it = messages_.rbegin(); it != messages_.rend() &&
                                         result.size() < limit; ++it) {
        if (!it->room_message &&
            ((it->sender_id == first && it->recipient_id == second) ||
             (it->sender_id == second && it->recipient_id == first)))
            result.push_back(*it);
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<MessageRecord> Database::history_room(std::uint64_t room_id,
                                                   std::size_t limit) const {
    std::vector<MessageRecord> result;
    std::lock_guard lock(mutex_);
    for (auto it = messages_.rbegin(); it != messages_.rend() &&
                                         result.size() < limit; ++it) {
        if (it->room_message && it->room_id == room_id)
            result.push_back(*it);
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<std::string> Database::mysql_schema_sql() {
    return {
        "CREATE DATABASE IF NOT EXISTS labchat CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci",
        "CREATE TABLE IF NOT EXISTS users (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, username VARCHAR(32) NOT NULL UNIQUE, password_hash VARCHAR(128) NOT NULL, created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP) ENGINE=InnoDB",
        "CREATE TABLE IF NOT EXISTS friend_requests (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, from_user_id BIGINT UNSIGNED NOT NULL, to_user_id BIGINT UNSIGNED NOT NULL, status ENUM('pending','accepted','rejected') NOT NULL DEFAULT 'pending', created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, updated_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP, UNIQUE KEY unique_pending_pair (from_user_id,to_user_id,status), FOREIGN KEY (from_user_id) REFERENCES users(id), FOREIGN KEY (to_user_id) REFERENCES users(id)) ENGINE=InnoDB",
        "CREATE TABLE IF NOT EXISTS rooms (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, name VARCHAR(64) NOT NULL, owner_id BIGINT UNSIGNED NOT NULL, created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, FOREIGN KEY (owner_id) REFERENCES users(id)) ENGINE=InnoDB",
        "CREATE TABLE IF NOT EXISTS room_members (room_id BIGINT UNSIGNED NOT NULL, user_id BIGINT UNSIGNED NOT NULL, joined_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, PRIMARY KEY (room_id,user_id), FOREIGN KEY (room_id) REFERENCES rooms(id), FOREIGN KEY (user_id) REFERENCES users(id)) ENGINE=InnoDB",
        "CREATE TABLE IF NOT EXISTS room_invites (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, room_id BIGINT UNSIGNED NOT NULL, inviter_id BIGINT UNSIGNED NOT NULL, invitee_id BIGINT UNSIGNED NOT NULL, status ENUM('pending','accepted','rejected') NOT NULL DEFAULT 'pending', created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, FOREIGN KEY (room_id) REFERENCES rooms(id), FOREIGN KEY (inviter_id) REFERENCES users(id), FOREIGN KEY (invitee_id) REFERENCES users(id)) ENGINE=InnoDB",
        "CREATE TABLE IF NOT EXISTS messages (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, room_id BIGINT UNSIGNED NULL, sender_id BIGINT UNSIGNED NOT NULL, recipient_id BIGINT UNSIGNED NULL, body TEXT NOT NULL, created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, INDEX room_history (room_id,id), INDEX direct_history (recipient_id,sender_id,id), FOREIGN KEY (sender_id) REFERENCES users(id)) ENGINE=InnoDB",
        "CREATE TABLE IF NOT EXISTS offline_messages (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, user_id BIGINT UNSIGNED NOT NULL, message_id BIGINT UNSIGNED NOT NULL, delivered_at TIMESTAMP NULL, created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP, INDEX pending_offline (user_id,delivered_at), FOREIGN KEY (user_id) REFERENCES users(id), FOREIGN KEY (message_id) REFERENCES messages(id)) ENGINE=InnoDB",
    };
}

bool Database::contains_case_insensitive(std::string_view value,
                                         std::string_view query) {
    return lower_copy(value).find(lower_copy(query)) != std::string::npos;
}

std::string hash_password(std::string_view password) {
    // The storage contract keeps a hash rather than plaintext. Deployments
    // with a crypto library can replace this helper without changing the API.
    std::uint64_t first = 1469598103934665603ULL;
    std::uint64_t second = 1099511628211ULL;
    for (const unsigned char character : password) {
        first ^= character;
        first *= 1099511628211ULL;
        second ^= (static_cast<std::uint64_t>(character) + first);
        second *= 1469598103934665603ULL;
    }
    std::ostringstream output;
    output << std::hex << std::setw(16) << std::setfill('0') << first
           << std::setw(16) << second;
    return output.str();
}

DatabaseConfig database_config_from_environment() {
    DatabaseConfig config;
    if (const char* value = std::getenv("LABCHAT_MYSQL_HOST"); value && *value)
        config.host = value;
    config.port = static_cast<std::uint16_t>(
        parse_uint_env("LABCHAT_MYSQL_PORT", config.port));
    if (const char* value = std::getenv("LABCHAT_MYSQL_USER"); value && *value)
        config.user = value;
    if (const char* value = std::getenv("LABCHAT_MYSQL_PASSWORD"); value && *value)
        config.password = value;
    if (const char* value = std::getenv("LABCHAT_MYSQL_DATABASE"); value && *value)
        config.database = value;
    return config;
}

}  // namespace labchat::storage

