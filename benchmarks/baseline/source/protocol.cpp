#include "protocol.hpp"

#include <charconv>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace labchat::protocol {
namespace {

void put_u16(std::string& output, std::size_t offset, std::uint16_t value) {
    output[offset] = static_cast<char>((value >> 8) & 0xff);
    output[offset + 1] = static_cast<char>(value & 0xff);
}

void put_u32(std::string& output, std::size_t offset, std::uint32_t value) {
    output[offset] = static_cast<char>((value >> 24) & 0xff);
    output[offset + 1] = static_cast<char>((value >> 16) & 0xff);
    output[offset + 2] = static_cast<char>((value >> 8) & 0xff);
    output[offset + 3] = static_cast<char>(value & 0xff);
}

void put_u64(std::string& output, std::size_t offset, std::uint64_t value) {
    for (int index = 7; index >= 0; --index)
        output[offset + static_cast<std::size_t>(7 - index)] =
            static_cast<char>((value >> (index * 8)) & 0xff);
}

bool valid_utf8(std::string_view input) noexcept {
    std::size_t index = 0;
    while (index < input.size()) {
        const auto first = static_cast<unsigned char>(input[index]);
        if (first <= 0x7f) {
            ++index;
            continue;
        }

        std::size_t length = 0;
        std::uint32_t code_point = 0;
        if (first >= 0xc2 && first <= 0xdf) {
            length = 2;
            code_point = first & 0x1f;
        } else if (first >= 0xe0 && first <= 0xef) {
            length = 3;
            code_point = first & 0x0f;
        } else if (first >= 0xf0 && first <= 0xf4) {
            length = 4;
            code_point = first & 0x07;
        } else {
            return false;
        }

        if (index + length > input.size())
            return false;
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(input[index + offset]);
            if ((next & 0xc0) != 0x80)
                return false;
            code_point = (code_point << 6) | (next & 0x3f);
        }

        if ((length == 3 && code_point < 0x800) ||
            (length == 4 && code_point < 0x10000) ||
            (code_point >= 0xd800 && code_point <= 0xdfff) ||
            code_point > 0x10ffff) {
            return false;
        }
        index += length;
    }
    return true;
}

void append_code_point(std::string& output, std::uint32_t code_point) {
    if (code_point <= 0x7f) {
        output.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (code_point >> 6)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
    } else if (code_point <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (code_point >> 12)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
    } else {
        output.push_back(static_cast<char>(0xf0 | (code_point >> 18)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3f)));
    }
}

bool parse_hex_quad(std::string_view input,
                    std::size_t& position,
                    std::uint32_t& value) {
    if (position + 4 > input.size())
        return false;
    value = 0;
    for (int index = 0; index < 4; ++index) {
        const char digit = input[position++];
        value <<= 4;
        if (digit >= '0' && digit <= '9')
            value |= static_cast<std::uint32_t>(digit - '0');
        else if (digit >= 'a' && digit <= 'f')
            value |= static_cast<std::uint32_t>(digit - 'a' + 10);
        else if (digit >= 'A' && digit <= 'F')
            value |= static_cast<std::uint32_t>(digit - 'A' + 10);
        else
            return false;
    }
    return true;
}

void skip_space(std::string_view input, std::size_t& position) {
    while (position < input.size()) {
        const char value = input[position];
        if (value != ' ' && value != '\t' && value != '\r' && value != '\n')
            break;
        ++position;
    }
}

bool parse_string(std::string_view input,
                  std::size_t& position,
                  std::string& output,
                  std::string& error) {
    if (position >= input.size() || input[position] != '"') {
        error = "expected JSON string";
        return false;
    }
    ++position;
    output.clear();
    while (position < input.size()) {
        const unsigned char value =
            static_cast<unsigned char>(input[position++]);
        if (value == '"') {
            if (!valid_utf8(output)) {
                error = "invalid UTF-8 string";
                return false;
            }
            return true;
        }
        if (value < 0x20) {
            error = "control character in JSON string";
            return false;
        }
        if (value != '\\') {
            output.push_back(static_cast<char>(value));
            continue;
        }

        if (position >= input.size()) {
            error = "unfinished JSON escape";
            return false;
        }
        const char escape = input[position++];
        switch (escape) {
        case '"': output.push_back('"'); break;
        case '\\': output.push_back('\\'); break;
        case '/': output.push_back('/'); break;
        case 'b': output.push_back('\b'); break;
        case 'f': output.push_back('\f'); break;
        case 'n': output.push_back('\n'); break;
        case 'r': output.push_back('\r'); break;
        case 't': output.push_back('\t'); break;
        case 'u': {
            std::uint32_t code_point = 0;
            if (!parse_hex_quad(input, position, code_point) ||
                (code_point >= 0xd800 && code_point <= 0xdfff)) {
                error = "invalid JSON unicode escape";
                return false;
            }
            append_code_point(output, code_point);
            break;
        }
        default:
            error = "unknown JSON escape";
            return false;
        }
    }
    error = "unterminated JSON string";
    return false;
}

bool parse_unsigned(std::string_view input,
                    std::size_t& position,
                    std::uint64_t& output,
                    std::string& error) {
    const std::size_t begin = position;
    while (position < input.size() && input[position] >= '0' &&
           input[position] <= '9') {
        ++position;
    }
    if (begin == position) {
        error = "expected JSON value";
        return false;
    }
    const auto result = std::from_chars(input.data() + begin,
                                        input.data() + position, output);
    if (result.ec != std::errc{} || result.ptr != input.data() + position) {
        error = "invalid JSON integer";
        return false;
    }
    return true;
}

}  // namespace

bool is_known_message_type(std::uint8_t value) noexcept {
    return value >= static_cast<std::uint8_t>(MessageType::Login) &&
           value <= static_cast<std::uint8_t>(MessageType::FriendList);
}

std::string encode_frame(const ChatFrame& frame) {
    const auto type = static_cast<std::uint8_t>(frame.type);
    if (!is_known_message_type(type))
        throw std::invalid_argument("unknown message type");
    if (frame.flags != 0)
        throw std::invalid_argument("unsupported frame flags");
    if (frame.body.size() > kMaxBodySize)
        throw std::invalid_argument("frame body is too large");

    std::string output(kFrameHeaderSize + frame.body.size(), '\0');
    put_u32(output, 0, kMagic);
    output[4] = static_cast<char>(kVersion);
    output[5] = static_cast<char>(type);
    put_u16(output, 6, frame.flags);
    put_u32(output, 8, static_cast<std::uint32_t>(frame.body.size()));
    put_u64(output, 12, frame.request_id);
    output.replace(kFrameHeaderSize, frame.body.size(), frame.body);
    return output;
}

bool parse_json_object(std::string_view input,
                       JsonObject& output,
                       std::string& error) {
    output.clear();
    error.clear();
    if (!valid_utf8(input)) {
        error = "JSON input is not UTF-8";
        return false;
    }

    std::size_t position = 0;
    skip_space(input, position);
    if (position >= input.size() || input[position++] != '{') {
        error = "JSON object must start with '{'";
        return false;
    }
    skip_space(input, position);
    if (position < input.size() && input[position] == '}') {
        ++position;
        skip_space(input, position);
        if (position != input.size()) {
            error = "trailing JSON data";
            return false;
        }
        return true;
    }

    while (position < input.size()) {
        std::string key;
        if (!parse_string(input, position, key, error))
            return false;
        skip_space(input, position);
        if (position >= input.size() || input[position++] != ':') {
            error = "expected ':' after JSON key";
            return false;
        }
        skip_space(input, position);
        if (position >= input.size()) {
            error = "missing JSON value";
            return false;
        }

        JsonValue value;
        if (input[position] == '"') {
            value.kind = JsonValue::Kind::String;
            if (!parse_string(input, position, value.string_value, error))
                return false;
        } else if (input.compare(position, 4, "true") == 0) {
            value.kind = JsonValue::Kind::Boolean;
            value.boolean_value = true;
            position += 4;
        } else if (input.compare(position, 5, "false") == 0) {
            value.kind = JsonValue::Kind::Boolean;
            value.boolean_value = false;
            position += 5;
        } else {
            value.kind = JsonValue::Kind::Unsigned;
            if (!parse_unsigned(input, position, value.unsigned_value, error))
                return false;
        }

        if (!output.emplace(std::move(key), std::move(value)).second) {
            error = "duplicate JSON key";
            return false;
        }
        skip_space(input, position);
        if (position >= input.size()) {
            error = "unterminated JSON object";
            return false;
        }
        if (input[position] == '}') {
            ++position;
            skip_space(input, position);
            if (position != input.size()) {
                error = "trailing JSON data";
                return false;
            }
            return true;
        }
        if (input[position++] != ',') {
            error = "expected ',' between JSON fields";
            return false;
        }
        skip_space(input, position);
    }

    error = "unterminated JSON object";
    return false;
}

const JsonValue* json_find(const JsonObject& object,
                           std::string_view key) noexcept {
    const auto it = object.find(std::string(key));
    return it == object.end() ? nullptr : &it->second;
}

bool json_get_string(const JsonObject& object,
                     std::string_view key,
                     std::string& value) noexcept {
    const auto* entry = json_find(object, key);
    if (!entry || entry->kind != JsonValue::Kind::String)
        return false;
    value = entry->string_value;
    return true;
}

bool json_get_uint64(const JsonObject& object,
                     std::string_view key,
                     std::uint64_t& value) noexcept {
    const auto* entry = json_find(object, key);
    if (!entry || entry->kind != JsonValue::Kind::Unsigned)
        return false;
    value = entry->unsigned_value;
    return true;
}

bool json_get_bool(const JsonObject& object,
                   std::string_view key,
                   bool& value) noexcept {
    const auto* entry = json_find(object, key);
    if (!entry || entry->kind != JsonValue::Kind::Boolean)
        return false;
    value = entry->boolean_value;
    return true;
}

std::string json_quote(std::string_view value) {
    std::string output;
    output.reserve(value.size() + 2);
    output.push_back('"');
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char character : value) {
        switch (character) {
        case '"': output += "\\\""; break;
        case '\\': output += "\\\\"; break;
        case '\b': output += "\\b"; break;
        case '\f': output += "\\f"; break;
        case '\n': output += "\\n"; break;
        case '\r': output += "\\r"; break;
        case '\t': output += "\\t"; break;
        default:
            if (character < 0x20) {
                output += "\\u00";
                output.push_back(hex[(character >> 4) & 0xf]);
                output.push_back(hex[character & 0xf]);
            } else {
                output.push_back(static_cast<char>(character));
            }
        }
    }
    output.push_back('"');
    return output;
}

}  // namespace labchat::protocol
