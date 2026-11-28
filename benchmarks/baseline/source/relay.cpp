#include "relay.hpp"

#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <netinet/in.h>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

namespace labchat::relay {
namespace {

using protocol::ChatFrame;
using protocol::JsonObject;
using protocol::MessageType;
using storage::FriendRequestRecord;
using storage::MessageRecord;
using storage::RoomInviteRecord;
using storage::RoomRecord;
using storage::UserRecord;

std::string json_string_field(std::string_view key, std::string_view value) {
    return protocol::json_quote(key) + ":" + protocol::json_quote(value);
}

std::string json_uint_field(std::string_view key, std::uint64_t value) {
    return protocol::json_quote(key) + ":" + std::to_string(value);
}

std::string json_bool_field(std::string_view key, bool value) {
    return protocol::json_quote(key) + ":" + (value ? "true" : "false");
}

std::string make_frame(MessageType type, std::uint64_t request_id,
                       std::string body) {
    return protocol::encode_frame(ChatFrame{.type = type, .flags = 0,
                                            .request_id = request_id,
                                            .body = std::move(body)});
}

std::string make_error_body(const char* code, const char* message) {
    return "{" + json_string_field("code", code) + "," +
           json_string_field("message", message) + "}";
}

std::string make_system_body(std::string_view event,
                             std::string_view message) {
    return "{" + json_string_field("event", event) + "," +
           json_string_field("message", message) + "}";
}

bool is_authenticated(const std::shared_ptr<Client>& client) {
    std::lock_guard lock(client->session_mutex);
    return client->state == SessionState::Authenticated;
}

bool backpressure_expired(const std::shared_ptr<Client>& client) {
    std::lock_guard lock(client->output_mutex);
    return client->write_backpressured &&
           client->pending_output_bytes > kNormalOutputLowWatermark &&
           std::chrono::steady_clock::now() - client->backpressure_since >=
               kBackpressureTimeout;
}

bool valid_username(std::string_view username) {
    if (username.empty() || username.size() > kMaxUsernameBytes)
        return false;
    for (const unsigned char character : username) {
        if ((character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9') || character == '_' ||
            character == '-')
            continue;
        return false;
    }
    return true;
}

bool valid_text(std::string_view text) {
    return !text.empty() && text.size() <= kMaxChatMessageBytes;
}

bool parse_object(const ChatFrame& frame, JsonObject& object,
                  const std::shared_ptr<Client>& client) {
    std::string error;
    if (protocol::parse_json_object(frame.body, object, error))
        return true;
    send_error(client, frame.request_id, "BAD_JSON", error.c_str());
    return false;
}

void send_system(const std::shared_ptr<Client>& client, std::string_view event,
                 std::string_view message, std::uint64_t request_id = 0) {
    enqueue_frame(client,
                  make_frame(MessageType::System, request_id,
                             make_system_body(event, message)),
                  true);
}

std::shared_ptr<Client> online_user(const std::shared_ptr<Registry>& registry,
                                    std::uint64_t user_id) {
    std::lock_guard lock(registry->mutex);
    for (const auto& [id, client] : registry->clients) {
        std::lock_guard session_lock(client->session_mutex);
        if (client->user_id == user_id &&
            client->state == SessionState::Authenticated &&
            !client->closing.load())
            return client;
    }
    return {};
}

std::vector<std::shared_ptr<Client>> online_users(
    const std::shared_ptr<Registry>& registry,
    const std::vector<std::uint64_t>& user_ids) {
    std::vector<std::shared_ptr<Client>> result;
    std::lock_guard lock(registry->mutex);
    for (const auto user_id : user_ids) {
        for (const auto& [id, client] : registry->clients) {
            std::lock_guard session_lock(client->session_mutex);
            if (client->user_id == user_id &&
                client->state == SessionState::Authenticated &&
                !client->closing.load()) {
                result.push_back(client);
                break;
            }
        }
    }
    return result;
}

std::string message_body(const MessageRecord& message) {
    std::string body = "{" + json_uint_field("message_id", message.id) + "," +
                       json_uint_field("room_id", message.room_id) + "," +
                       json_uint_field("sender_id", message.sender_id) + "," +
                       json_string_field("sender_username",
                                         message.sender_username) + "," +
                       json_string_field("text", message.text) + "," +
                       json_string_field("scope",
                                         message.room_message ? "room"
                                                               : "direct");
    if (message.room_message)
        body += "," + json_string_field("room_name", message.room_name);
    else
        body += "," + json_string_field("recipient_username",
                                         message.recipient_username);
    return body + "}";
}

void deliver_message(const std::shared_ptr<Client>& recipient,
                     const MessageRecord& message, bool control = false) {
    enqueue_frame(recipient,
                  make_frame(MessageType::ChatMessage, 0,
                             message_body(message)),
                  control);
}

void send_friend_request_list(const std::shared_ptr<Client>& client,
                              std::uint64_t request_id) {
    auto requests = client->registry->database_pool
                        ->submit([database = client->registry->database,
                                  user_id = client->user_id] {
                            return database->pending_friend_requests(user_id);
                        })
                        .get();
    if (requests.empty()) {
        send_system(client, "friend_requests", "暂无新的好友申请", request_id);
        return;
    }
    std::string message = "新的好友申请:\n";
    for (const auto& request : requests)
        message += "#" + std::to_string(request.id) + " " +
                   request.from_username + " (使用 /accept " +
                   std::to_string(request.id) + " 接受)\n";
    send_system(client, "friend_requests", message, request_id);
}

void send_room_invite_list(const std::shared_ptr<Client>& client,
                           std::uint64_t request_id) {
    auto invites = client->registry->database_pool
                       ->submit([database = client->registry->database,
                                 user_id = client->user_id] {
                           return database->pending_room_invites(user_id);
                       })
                       .get();
    if (invites.empty()) {
        send_system(client, "room_invites", "暂无新的群聊邀请", request_id);
        return;
    }
    std::string message = "新的群聊邀请:\n";
    for (const auto& invite : invites)
        message += "#" + std::to_string(invite.id) + " " +
                   invite.inviter_username + " 邀请你加入 " + invite.room_name +
                   " (使用 /accept-room " + std::to_string(invite.id) + ")\n";
    send_system(client, "room_invites", message, request_id);
}

void handle_register(const std::shared_ptr<Client>& client,
                     const ChatFrame& frame) {
    if (is_authenticated(client)) {
        send_error(client, frame.request_id, "INVALID_STATE",
                   "log out before registering another account");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::string username;
    std::string password;
    if (!protocol::json_get_string(object, "username", username) ||
        !protocol::json_get_string(object, "password", password) ||
        !valid_username(username) || password.empty() || password.size() > 128) {
        send_error(client, frame.request_id, "INVALID_CREDENTIALS",
                   "username or password is invalid");
        return;
    }
    UserRecord user;
    auto result = client->registry->database_pool
                      ->submit([database = client->registry->database,
                                username = std::move(username),
                                password = std::move(password), &user]() mutable {
                          return database->register_user(
                              std::move(username), storage::hash_password(password),
                              user);
                      })
                      .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "REGISTER_FAILED",
                   result.error.c_str());
        return;
    }
    const auto body = "{" + json_bool_field("ok", true) + "," +
                      json_uint_field("user_id", user.id) + "," +
                      json_string_field("username", user.username) + "}";
    enqueue_frame(client,
                  make_frame(MessageType::RegisterResult, frame.request_id,
                             body),
                  true);
}

void handle_login(const std::shared_ptr<Client>& client,
                  const ChatFrame& frame) {
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::string username;
    std::string password;
    if (!protocol::json_get_string(object, "username", username) ||
        !protocol::json_get_string(object, "password", password) ||
        !valid_username(username) || password.empty()) {
        send_error(client, frame.request_id, "INVALID_CREDENTIALS",
                   "username or password is invalid");
        return;
    }

    UserRecord user;
    const auto authenticated = client->registry->database_pool
                                   ->submit([database = client->registry->database,
                                             username, password, &user] {
                                       return database->authenticate(
                                           username, storage::hash_password(password),
                                           user);
                                   })
                                   .get();
    if (!authenticated) {
        send_error(client, frame.request_id, "LOGIN_FAILED",
                   "username or password is incorrect");
        return;
    }

    bool already_authenticated = false;
    bool username_online = false;
    {
        std::lock_guard registry_lock(client->registry->mutex);
        std::lock_guard session_lock(client->session_mutex);
        already_authenticated = client->state == SessionState::Authenticated;
        auto online_it = client->registry->users.find(user.username);
        if (!already_authenticated && online_it != client->registry->users.end()) {
            auto existing = online_it->second.lock();
            username_online = existing && existing != client &&
                              !existing->closing.load();
        }
        if (!already_authenticated && !username_online) {
            client->user_id = user.id;
            client->username = user.username;
            client->state = SessionState::Authenticated;
            client->registry->users[user.username] = client;
            client->registry->lobby_members.insert(client->id);
        }
    }
    if (already_authenticated) {
        send_error(client, frame.request_id, "INVALID_STATE",
                   "client is already logged in");
        return;
    }
    if (username_online) {
        send_error(client, frame.request_id, "USERNAME_ONLINE",
                   "this user is already connected");
        return;
    }

    if (client->registry->presence)
        client->registry->presence->set_online(user.id, user.username);
    const auto body = "{" + json_bool_field("ok", true) + "," +
                      json_uint_field("user_id", user.id) + "," +
                      json_string_field("username", user.username) + "}";
    enqueue_frame(client,
                  make_frame(MessageType::LoginResult, frame.request_id, body),
                  true);
    auto offline = client->registry->database_pool
                       ->submit([database = client->registry->database,
                                 user_id = user.id] {
                           return database->take_offline_messages(user_id);
                       })
                       .get();
    for (const auto& message : offline)
        deliver_message(client, message, true);
    send_friend_request_list(client, 0);
    send_room_invite_list(client, 0);
}

void handle_user_search(const std::shared_ptr<Client>& client,
                        const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::string query;
    protocol::json_get_string(object, "query", query);
    auto users = client->registry->database_pool
                     ->submit([database = client->registry->database,
                               query = std::move(query)] {
                         return database->search_users(query);
                     })
                     .get();
    std::string message = users.empty() ? "没有找到用户" : "用户搜索结果:\n";
    for (const auto& user : users)
        message += "- " + user.username + " (id=" + std::to_string(user.id) + ")\n";
    send_system(client, "user_search", message, frame.request_id);
}

void handle_friend_request(const std::shared_ptr<Client>& client,
                           const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::string username;
    if (!protocol::json_get_string(object, "username", username)) {
        send_error(client, frame.request_id, "INVALID_USER", "username is required");
        return;
    }
    FriendRequestRecord request;
    const auto result = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      user_id = client->user_id,
                                      username = std::move(username), &request] {
                                return database->create_friend_request(
                                    user_id, username, request);
                            })
                            .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "FRIEND_REQUEST_FAILED",
                   result.error.c_str());
        return;
    }
    enqueue_frame(client,
                  make_frame(MessageType::FriendRequestResult, frame.request_id,
                             "{" + json_bool_field("ok", true) + "," +
                                 json_uint_field("request_id", request.id) + "}"),
                  true);
    if (const auto target = online_user(client->registry, request.to_user_id))
        send_system(target, "new_friend", request.from_username +
                                          " 请求添加你为好友，请使用 /friends 查看");
}

void handle_friend_requests(const std::shared_ptr<Client>& client,
                            const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    send_friend_request_list(client, frame.request_id);
}

void handle_friend_list(const std::shared_ptr<Client>& client,
                        const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    auto friends = client->registry->database_pool
                       ->submit([database = client->registry->database,
                                 user_id = client->user_id] {
                           return database->list_friends(user_id);
                       })
                       .get();
    std::string message = friends.empty() ? "暂无好友，请先搜索并添加" : "好友列表:\n";
    for (const auto& friend_user : friends)
        message += "- " + friend_user.username + " (使用 /sayto " +
                   friend_user.username + " <消息> 私聊)\n";
    send_system(client, "friend_list", message, frame.request_id);
}

void handle_friend_respond(const std::shared_ptr<Client>& client,
                           const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::uint64_t request_id = 0;
    bool accept = false;
    if (!protocol::json_get_uint64(object, "request_id", request_id) ||
        !protocol::json_get_bool(object, "accept", accept)) {
        send_error(client, frame.request_id, "INVALID_REQUEST",
                   "request_id and accept are required");
        return;
    }
    const auto result = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      request_id, user_id = client->user_id,
                                      accept] {
                                return database->respond_friend_request(
                                    request_id, user_id, accept);
                            })
                            .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "FRIEND_RESPONSE_FAILED",
                   result.error.c_str());
        return;
    }
    send_system(client, "friend_response",
                accept ? "好友申请已接受" : "好友申请已拒绝", frame.request_id);
    const auto request = client->registry->database_pool
                             ->submit([database = client->registry->database,
                                       request_id] {
                                 return database->friend_request(request_id);
                             })
                             .get();
    if (request) {
        if (const auto requester = online_user(client->registry,
                                               request->from_user_id))
            send_system(requester, "friend_response",
                        client->username + (accept ? " 已接受你的好友申请"
                                                   : " 拒绝了你的好友申请"));
    }
}

void handle_room_create(const std::shared_ptr<Client>& client,
                        const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::string name;
    if (!protocol::json_get_string(object, "name", name) || name.empty()) {
        send_error(client, frame.request_id, "INVALID_ROOM", "room name is required");
        return;
    }
    RoomRecord room;
    const auto result = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      user_id = client->user_id,
                                      name = std::move(name), &room] {
                                return database->create_room(user_id,
                                                              std::move(name), room);
                            })
                            .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "ROOM_CREATE_FAILED",
                   result.error.c_str());
        return;
    }
    enqueue_frame(client,
                  make_frame(MessageType::RoomCreateResult, frame.request_id,
                             "{" + json_bool_field("ok", true) + "," +
                                 json_uint_field("room_id", room.id) + "," +
                                 json_string_field("room_name", room.name) + "}"),
                  true);
}

void handle_room_list(const std::shared_ptr<Client>& client,
                      const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    auto rooms = client->registry->database_pool
                     ->submit([database = client->registry->database,
                               user_id = client->user_id] {
                         return database->list_rooms(user_id);
                     })
                     .get();
    std::string message = rooms.empty() ? "你还没有加入群聊" : "我的群聊:\n";
    for (const auto& room : rooms)
        message += "- #" + std::to_string(room.id) + " " + room.name +
                   " (" + std::to_string(room.member_count) + "人)\n";
    send_system(client, "room_list", message, frame.request_id);
}

void handle_room_join(const std::shared_ptr<Client>& client,
                      const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::uint64_t room_id = 0;
    if (!protocol::json_get_uint64(object, "room_id", room_id)) {
        send_error(client, frame.request_id, "INVALID_ROOM", "room_id is required");
        return;
    }
    const auto result = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      room_id, user_id = client->user_id] {
                                return database->join_room(room_id, user_id);
                            })
                            .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "ROOM_JOIN_FAILED", result.error.c_str());
        return;
    }
    send_system(client, "room_joined", "已加入群聊 #" + std::to_string(room_id),
                frame.request_id);
}

void handle_room_invite(const std::shared_ptr<Client>& client,
                        const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::uint64_t room_id = 0;
    std::string username;
    if (!protocol::json_get_uint64(object, "room_id", room_id) ||
        !protocol::json_get_string(object, "username", username)) {
        send_error(client, frame.request_id, "INVALID_INVITE",
                   "room_id and username are required");
        return;
    }
    RoomInviteRecord invite;
    const auto result = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      user_id = client->user_id, room_id,
                                      username = std::move(username), &invite] {
                                return database->create_room_invite(
                                    user_id, room_id, username, invite);
                            })
                            .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "ROOM_INVITE_FAILED", result.error.c_str());
        return;
    }
    send_system(client, "room_invite_sent", "群聊邀请已发送", frame.request_id);
    if (const auto target = online_user(client->registry, invite.invitee_id))
        send_system(target, "new_room_invite", invite.inviter_username +
                                               " 邀请你加入群聊 " + invite.room_name +
                                               "，请使用 /room-invites 查看");
}

void handle_room_invites(const std::shared_ptr<Client>& client,
                         const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    send_room_invite_list(client, frame.request_id);
}

void handle_room_invite_respond(const std::shared_ptr<Client>& client,
                                const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::uint64_t invite_id = 0;
    bool accept = false;
    if (!protocol::json_get_uint64(object, "invite_id", invite_id) ||
        !protocol::json_get_bool(object, "accept", accept)) {
        send_error(client, frame.request_id, "INVALID_INVITE",
                   "invite_id and accept are required");
        return;
    }
    const auto result = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      invite_id, user_id = client->user_id,
                                      accept] {
                                return database->respond_room_invite(
                                    invite_id, user_id, accept);
                            })
                            .get();
    if (!result.ok) {
        send_error(client, frame.request_id, "ROOM_INVITE_RESPONSE_FAILED",
                   result.error.c_str());
        return;
    }
    send_system(client, "room_invite_response",
                accept ? "群聊邀请已接受" : "群聊邀请已拒绝", frame.request_id);
    const auto invite = client->registry->database_pool
                            ->submit([database = client->registry->database,
                                      invite_id] {
                                return database->room_invite(invite_id);
                            })
                            .get();
    if (invite) {
        if (const auto inviter = online_user(client->registry, invite->inviter_id))
            send_system(inviter, "room_invite_response",
                        client->username + (accept ? " 已加入你的群聊"
                                                   : " 拒绝了你的群聊邀请"));
    }
}

void handle_chat_impl(const std::shared_ptr<Client>& sender,
                      const ChatFrame& frame, bool room_routed) {
    if (!is_authenticated(sender)) {
        send_error(sender, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, sender))
        return;
    std::string text;
    if (!protocol::json_get_string(object, "text", text) || !valid_text(text)) {
        send_error(sender, frame.request_id, "INVALID_MESSAGE",
                   "text must not be empty and must be at most 4 KiB");
        return;
    }
    std::uint64_t room_id = 0;
    std::string target_username;
    const bool room_message = protocol::json_get_uint64(object, "room_id", room_id);
    const bool direct_message = protocol::json_get_string(object, "to_username",
                                                           target_username);
    if (room_message && direct_message) {
        send_error(sender, frame.request_id, "INVALID_TARGET",
                   "choose a room or a friend");
        return;
    }
    if (!room_routed && room_message && sender->registry->shards && sender->shard) {
        auto& owner = sender->registry->shards->room_shard(room_id);
        if (&owner != sender->shard) {
            if (!owner.post_ordered([sender, frame] {
                    handle_chat_impl(sender, frame, true);
                }))
                send_error(sender, frame.request_id, "SHARD_BACKPRESSURE",
                           "room shard queue is full");
            return;
        }
    }
    MessageRecord message;
    message.sender_id = sender->user_id;
    message.sender_username = sender->username;
    message.text = std::move(text);
    std::vector<std::uint64_t> recipient_ids;
    std::vector<std::shared_ptr<Client>> recipients;

    if (room_message) {
        if (!sender->registry->database_pool->submit(
                [database = sender->registry->database, room_id,
                 user_id = sender->user_id] {
                    return database->is_room_member(room_id, user_id);
                })
                .get()) {
            send_error(sender, frame.request_id, "NOT_ROOM_MEMBER",
                       "join the room before sending messages");
            return;
        }
        recipient_ids = sender->registry->database_pool
                            ->submit([database = sender->registry->database, room_id] {
                                return database->room_members(room_id);
                            })
                            .get();
        message.room_message = true;
        message.room_id = room_id;
        const auto room = sender->registry->database_pool
                              ->submit([database = sender->registry->database, room_id] {
                                  return database->find_room(room_id);
                              })
                              .get();
        message.room_name = room ? room->name : "群聊#" + std::to_string(room_id);
        recipients = online_users(sender->registry, recipient_ids);
    } else if (direct_message) {
        const auto target = sender->registry->database_pool
                                ->submit([database = sender->registry->database,
                                          target_username] {
                                    return database->find_user(target_username);
                                })
                                .get();
        if (!target || target->id == sender->user_id) {
            send_error(sender, frame.request_id, "USER_NOT_FOUND",
                       "target user does not exist");
            return;
        }
        if (!sender->registry->database_pool
                 ->submit([database = sender->registry->database,
                           first = sender->user_id, second = target->id] {
                     return database->are_friends(first, second);
                 })
                 .get()) {
            send_error(sender, frame.request_id, "NOT_FRIENDS",
                       "send and accept a friend request first");
            return;
        }
        recipient_ids.push_back(target->id);
        message.recipient_id = target->id;
        message.recipient_username = target->username;
        if (const auto target_client = online_user(sender->registry, target->id))
            recipients.push_back(target_client);
    } else {
        std::lock_guard lock(sender->registry->mutex);
        for (const auto& [id, client] : sender->registry->clients) {
            std::lock_guard session_lock(client->session_mutex);
            if (client->state == SessionState::Authenticated &&
                !client->closing.load())
                recipients.push_back(client);
        }
        message.room_message = true;
        message.room_name = "大厅";
    }

    std::unordered_set<std::uint64_t> online_ids;
    for (const auto& recipient : recipients)
        online_ids.insert(recipient->user_id);
    std::vector<std::uint64_t> offline_ids;
    for (const auto user_id : recipient_ids) {
        if (user_id != sender->user_id && !online_ids.contains(user_id))
            offline_ids.push_back(user_id);
    }
    const auto stored = sender->registry->database_pool
                            ->submit([database = sender->registry->database,
                                      &message, offline_ids]() mutable {
                                return database->store_message(message, offline_ids);
                            })
                            .get();
    if (!stored.ok) {
        send_error(sender, frame.request_id, "MESSAGE_STORE_FAILED",
                   stored.error.c_str());
        return;
    }
    for (const auto& recipient : recipients)
        deliver_message(recipient, message);
    if (direct_message && recipients.empty())
        send_system(sender, "offline_message", "好友当前不在线，消息已保存", frame.request_id);
}

void handle_chat(const std::shared_ptr<Client>& sender,
                 const ChatFrame& frame) {
    handle_chat_impl(sender, frame, false);
}

void handle_history(const std::shared_ptr<Client>& client,
                    const ChatFrame& frame) {
    if (!is_authenticated(client)) {
        send_error(client, frame.request_id, "NOT_LOGGED_IN", "login is required");
        return;
    }
    JsonObject object;
    if (!parse_object(frame, object, client))
        return;
    std::uint64_t room_id = 0;
    std::string username;
    std::vector<MessageRecord> history;
    if (protocol::json_get_uint64(object, "room_id", room_id)) {
        history = client->registry->database_pool
                      ->submit([database = client->registry->database, room_id] {
                          return database->history_room(room_id, 50);
                      })
                      .get();
    } else if (protocol::json_get_string(object, "to_username", username)) {
        const auto target = client->registry->database_pool
                                ->submit([database = client->registry->database,
                                          username] {
                                    return database->find_user(username);
                                })
                                .get();
        if (!target) {
            send_error(client, frame.request_id, "USER_NOT_FOUND", "user not found");
            return;
        }
        history = client->registry->database_pool
                      ->submit([database = client->registry->database,
                                first = client->user_id, second = target->id] {
                          return database->history_direct(first, second, 50);
                      })
                      .get();
    } else {
        send_error(client, frame.request_id, "INVALID_HISTORY",
                   "room_id or to_username is required");
        return;
    }
    if (history.empty()) {
        send_system(client, "history", "没有历史消息", frame.request_id);
        return;
    }
    for (const auto& message : history)
        deliver_message(client, message, true);
    send_system(client, "history_end", "历史消息结束", frame.request_id);
}

void handle_heartbeat(const std::shared_ptr<Client>& client,
                      const ChatFrame& frame) {
    if (!frame.body.empty()) {
        JsonObject object;
        if (!parse_object(frame, object, client))
            return;
    }
    enqueue_frame(client,
                  make_frame(MessageType::HeartbeatAck, frame.request_id, "{}"),
                  true);
}

void handle_frame(const std::shared_ptr<Client>& client,
                  const ChatFrame& frame) {
    switch (frame.type) {
    case MessageType::Register: handle_register(client, frame); break;
    case MessageType::Login: handle_login(client, frame); break;
    case MessageType::ChatSend: handle_chat(client, frame); break;
    case MessageType::UserSearch: handle_user_search(client, frame); break;
    case MessageType::FriendRequest: handle_friend_request(client, frame); break;
    case MessageType::FriendRequests: handle_friend_requests(client, frame); break;
    case MessageType::FriendList: handle_friend_list(client, frame); break;
    case MessageType::FriendRespond: handle_friend_respond(client, frame); break;
    case MessageType::RoomCreate: handle_room_create(client, frame); break;
    case MessageType::RoomList: handle_room_list(client, frame); break;
    case MessageType::RoomJoin: handle_room_join(client, frame); break;
    case MessageType::RoomInvite: handle_room_invite(client, frame); break;
    case MessageType::RoomInvites: handle_room_invites(client, frame); break;
    case MessageType::RoomInviteRespond: handle_room_invite_respond(client, frame); break;
    case MessageType::ChatHistory: handle_history(client, frame); break;
    case MessageType::Heartbeat: handle_heartbeat(client, frame); break;
    default:
        send_error(client, frame.request_id, "UNKNOWN_MESSAGE_TYPE",
                   "message type is not a client request");
        break;
    }
}

}  // namespace

Client::~Client() {
    if (fd >= 0)
        ::close(fd);
}

void close_client(const std::shared_ptr<Client>& client, const char* reason) {
    if (!client || client->closing.exchange(true))
        return;
    {
        std::lock_guard registry_lock(client->registry->mutex);
        client->registry->clients.erase(client->id);
        client->registry->lobby_members.erase(client->id);
        if (!client->username.empty()) {
            auto user_it = client->registry->users.find(client->username);
            if (user_it != client->registry->users.end()) {
                auto registered = user_it->second.lock();
                if (!registered || registered == client)
                    client->registry->users.erase(user_it);
            }
        }
        std::lock_guard session_lock(client->session_mutex);
        client->state = SessionState::Closing;
    }
    if (client->registry->presence && client->user_id != 0)
        client->registry->presence->set_offline(client->user_id);
    if (client->shard) {
        client->shard->remove_client(client->id);
        client->shard->record_closed();
    }
    std::fprintf(stderr, "closing client=%llu fd=%d: %s\n",
                 static_cast<unsigned long long>(client->id), client->fd, reason);
    if (client->fd >= 0)
        ::shutdown(client->fd, SHUT_RDWR);
}

namespace {

EnqueueResult enqueue_frame_local(const std::shared_ptr<Client>& client,
                                  std::string frame, bool control) {
    if (!client || client->closing.load())
        return EnqueueResult::Closed;
    bool start_writer = false;
    bool close_for_backpressure = false;
    EnqueueResult result = EnqueueResult::Accepted;
    {
        std::lock_guard lock(client->output_mutex);
        if (client->closing.load())
            return EnqueueResult::Closed;
        const auto now = std::chrono::steady_clock::now();
        if (!control) {
            if (client->write_backpressured &&
                client->pending_output_bytes > kNormalOutputLowWatermark) {
                if (now - client->backpressure_since >= kBackpressureTimeout)
                    close_for_backpressure = true;
                else
                    return EnqueueResult::Backpressured;
            }
            if (!close_for_backpressure &&
                (frame.size() > kMaxPendingOutputBytes - client->pending_output_bytes ||
                 client->pending_output_bytes + frame.size() >
                     kNormalOutputHighWatermark)) {
                if (!client->write_backpressured) {
                    client->write_backpressured = true;
                    client->backpressure_since = now;
                }
                result = EnqueueResult::Backpressured;
            }
            if (result == EnqueueResult::Accepted) {
                client->pending_output_bytes += frame.size();
                client->output.push_back(std::move(frame));
            }
        } else if (frame.size() > kMaxControlOutputBytes - client->pending_control_bytes ||
                   frame.size() > kMaxPendingOutputBytes - client->pending_output_bytes) {
            close_for_backpressure = true;
        } else {
            client->pending_control_bytes += frame.size();
            client->pending_output_bytes += frame.size();
            client->control_output.push_back(std::move(frame));
        }
        if (!close_for_backpressure && result == EnqueueResult::Accepted &&
            !client->writer_running) {
            client->writer_running = true;
            start_writer = true;
        }
    }
    if (close_for_backpressure) {
        close_client(client, "outbound queue limit exceeded");
        return EnqueueResult::Closed;
    }
    if (start_writer)
        client->executor->spawn(writer_loop(*client->executor, client));
    return result;
}

}  // namespace

EnqueueResult enqueue_frame(const std::shared_ptr<Client>& client,
                            std::string frame, bool control) {
    if (!client || client->closing.load())
        return EnqueueResult::Closed;
    if (!client->shard || client->shard->owns_current_ordered_job())
        return enqueue_frame_local(client, std::move(frame), control);

    auto task = [client, frame = std::move(frame), control]() mutable {
        enqueue_frame_local(client, std::move(frame), control);
    };
    if (!client->shard->post_ordered(std::move(task))) {
        if (!control)
            return EnqueueResult::Backpressured;
        close_client(client, "shard queue is full");
        return EnqueueResult::Closed;
    }
    return EnqueueResult::Accepted;
}

void send_error(const std::shared_ptr<Client>& client,
                std::uint64_t request_id, const char* code,
                const char* message) {
    enqueue_frame(client,
                  make_frame(MessageType::Error, request_id,
                             make_error_body(code, message)),
                  true);
}

coro::Task<void> writer_loop(coro::UringExecutor& executor,
                             std::shared_ptr<Client> client) {
    while (!client->closing.load()) {
        std::string message;
        bool control = false;
        {
            std::lock_guard lock(client->output_mutex);
            if (!client->control_output.empty()) {
                message = client->control_output.front();
                control = true;
            } else if (!client->output.empty()) {
                message = client->output.front();
            } else {
                client->writer_running = false;
                co_return;
            }
        }
        std::size_t offset = 0;
        try {
            while (offset < message.size()) {
                const int sent = co_await executor.async_send(
                    client->fd, message.data() + offset,
                    message.size() - offset, MSG_NOSIGNAL, 30);
                if (sent <= 0)
                    throw std::system_error(EPIPE, std::system_category(),
                                            "send returned zero");
                offset += static_cast<std::size_t>(sent);
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "writer client=%llu: %s\n",
                         static_cast<unsigned long long>(client->id), error.what());
            close_client(client, "send failed");
            co_return;
        }
        {
            std::lock_guard lock(client->output_mutex);
            if (control && !client->control_output.empty()) {
                client->pending_control_bytes -= client->control_output.front().size();
                client->pending_output_bytes -= client->control_output.front().size();
                client->control_output.pop_front();
            } else if (!control && !client->output.empty()) {
                client->pending_output_bytes -= client->output.front().size();
                client->output.pop_front();
            }
            if (client->pending_output_bytes <= kNormalOutputLowWatermark) {
                client->write_backpressured = false;
                client->backpressure_since = {};
            }
        }
        if (client->shard)
            client->shard->record_sent();
    }
}

coro::Task<void> client_loop(coro::UringExecutor& executor,
                             std::shared_ptr<Client> client) {
    client->last_activity = std::chrono::steady_clock::now();
    enqueue_frame(client,
                  make_frame(MessageType::System, 0,
                             make_system_body("connected", "请先注册或登录")),
                  true);
    std::array<std::byte, kReadBufferSize> buffer{};
    try {
        while (!client->closing.load()) {
            const bool authenticated = is_authenticated(client);
            const int timeout = authenticated ? static_cast<int>(kIdleTimeout.count())
                                              : static_cast<int>(kLoginTimeout.count());
            int received = 0;
            try {
                received = co_await executor.async_recv(client->fd, buffer.data(),
                                                        buffer.size(), timeout);
            } catch (const std::system_error& error) {
                if (error.code().value() == ETIME) {
                    close_client(client, authenticated ? "idle timeout" : "login timeout");
                    co_return;
                }
                if (!executor.stopping())
                    std::fprintf(stderr, "reader client=%llu: %s\n",
                                 static_cast<unsigned long long>(client->id),
                                 error.what());
                break;
            }
            if (received == 0)
                break;
            client->last_activity = std::chrono::steady_clock::now();
            const auto frames = client->decoder.feed(
                std::span<const std::byte>(buffer.data(), static_cast<std::size_t>(received)));
            if (client->decoder.failed()) {
                send_error(client, 0, "BAD_FRAME", client->decoder.error_message().c_str());
                break;
            }
            for (const auto& frame : frames) {
                if (client->shard)
                    client->shard->record_received();
                handle_frame(client, frame);
                if (client->closing.load())
                    break;
            }
            if (!client->closing.load() && backpressure_expired(client)) {
                close_client(client, "outbound backpressure timeout");
                break;
            }
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "reader client=%llu: %s\n",
                     static_cast<unsigned long long>(client->id), error.what());
    }
    close_client(client, "peer closed or receive failed");
}

coro::Task<void> accept_loop(coro::UringExecutor& executor,
                             const std::shared_ptr<Registry>& registry,
                             int listen_fd, std::uint64_t* next_id,
                             ShardManager& shards) {
    while (!executor.stopping()) {
        sockaddr_storage peer{};
        socklen_t peer_length = sizeof(peer);
        int fd = -1;
        try {
            fd = co_await executor.async_accept(
                listen_fd, reinterpret_cast<sockaddr*>(&peer), &peer_length, 1);
        } catch (const std::system_error& error) {
            if (error.code().value() == ETIME)
                continue;
            if (!executor.stopping())
                std::fprintf(stderr, "accept: %s\n", error.what());
            co_return;
        }
        auto client = std::make_shared<Client>();
        client->registry = registry;
        client->id = (*next_id)++;
        client->fd = fd;
        auto& target = shards.next_shard();
        client->shard = &target;
        client->shard_id = target.id();
        client->executor = &target.executor();
        std::printf("accepted client=%llu fd=%d\n",
                    static_cast<unsigned long long>(client->id), fd);
        if (!target.post([registry, client, &target] {
                if (registry->stopping.load(std::memory_order_acquire)) {
                    close_client(client, "server stopping");
                    return;
                }
                {
                    std::lock_guard lock(registry->mutex);
                    registry->clients.emplace(client->id, client);
                }
                target.add_client(client->id);
                target.executor().spawn(client_loop(target.executor(), client));
            })) {
            close_client(client, "shard queue is full");
        }
    }
}

int make_listener(std::uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
        ::listen(fd, SOMAXCONN) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void close_all(const std::shared_ptr<Registry>& registry) {
    std::vector<std::shared_ptr<Client>> clients;
    {
        std::lock_guard lock(registry->mutex);
        for (const auto& [id, client] : registry->clients)
            clients.push_back(client);
    }
    for (const auto& client : clients)
        close_client(client, "server stopping");
}

}  // namespace labchat::relay
