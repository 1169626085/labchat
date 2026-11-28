#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace labchat::protocol {

constexpr std::uint32_t kMagic = 0x4c434854;  // "LCHT"
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kFrameHeaderSize = 20;
constexpr std::size_t kMaxBodySize = 64 * 1024;
constexpr std::size_t kMaxFrameSize = kFrameHeaderSize + kMaxBodySize;

enum class MessageType : std::uint8_t {
    Login = 1,
    LoginResult = 2,
    ChatSend = 3,
    ChatMessage = 4,
    Heartbeat = 5,
    HeartbeatAck = 6,
    Error = 7,
    System = 8,
    Register = 9,
    RegisterResult = 10,
    UserSearch = 11,
    UserSearchResult = 12,
    FriendRequest = 13,
    FriendRequestResult = 14,
    FriendRequests = 15,
    FriendRespond = 16,
    RoomCreate = 17,
    RoomCreateResult = 18,
    RoomInvite = 19,
    RoomInviteResult = 20,
    RoomList = 21,
    RoomJoin = 22,
    RoomJoinResult = 23,
    RoomInvites = 24,
    RoomInviteRespond = 25,
    ChatHistory = 26,
    FriendList = 27,
    PlatformRequest = 40,
    PlatformResponse = 41,
    PlatformEvent = 42,
};

struct ChatFrame {
    MessageType type{};
    std::uint16_t flags{};
    std::uint64_t request_id{};
    std::string body;
};

bool is_known_message_type(std::uint8_t value) noexcept;

std::string encode_frame(const ChatFrame& frame);

struct JsonValue {
    enum class Kind { String, Unsigned, Boolean };

    Kind kind{Kind::String};
    std::string string_value;
    std::uint64_t unsigned_value{};
    bool boolean_value{};
};

using JsonObject = std::unordered_map<std::string, JsonValue>;

bool parse_json_object(std::string_view input,
                       JsonObject& output,
                       std::string& error);

const JsonValue* json_find(const JsonObject& object,
                           std::string_view key) noexcept;

bool json_get_string(const JsonObject& object,
                     std::string_view key,
                     std::string& value) noexcept;

bool json_get_uint64(const JsonObject& object,
                     std::string_view key,
                     std::uint64_t& value) noexcept;

bool json_get_bool(const JsonObject& object,
                   std::string_view key,
                   bool& value) noexcept;

std::string json_quote(std::string_view value);

}  // namespace labchat::protocol
