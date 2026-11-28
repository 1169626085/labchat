#include "frame_decoder.hpp"

#include <cstring>
#include <utility>

namespace labchat::protocol {
namespace {

std::uint16_t read_u16(const std::byte* data) noexcept {
    return static_cast<std::uint16_t>(
        (std::to_integer<std::uint8_t>(data[0]) << 8) |
        std::to_integer<std::uint8_t>(data[1]));
}

std::uint32_t read_u32(const std::byte* data) noexcept {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[0]))
            << 24) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[1]))
            << 16) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[2]))
            << 8) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(data[3]));
}

std::uint64_t read_u64(const std::byte* data) noexcept {
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < 8; ++index)
        value = (value << 8) |
                std::to_integer<std::uint8_t>(data[index]);
    return value;
}

std::string copy_bytes(const std::byte* data, std::size_t size) {
    return std::string(reinterpret_cast<const char*>(data), size);
}

}  // namespace

bool FrameDecoder::fail(std::string message) {
    failed_ = true;
    error_ = std::move(message);
    return false;
}

void FrameDecoder::compact() {
    if (read_offset_ == 0)
        return;
    if (read_offset_ < 4096 && read_offset_ * 2 < buffer_.size())
        return;

    buffer_.erase(buffer_.begin(), buffer_.begin() +
                                      static_cast<std::ptrdiff_t>(read_offset_));
    read_offset_ = 0;
}

std::vector<ChatFrame> FrameDecoder::feed(std::span<const std::byte> bytes) {
    std::vector<ChatFrame> frames;
    if (failed_ || bytes.empty())
        return frames;

    compact();
    buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());

    while (buffer_.size() - read_offset_ >= kFrameHeaderSize) {
        const auto* header = buffer_.data() + read_offset_;
        if (read_u32(header) != kMagic) {
            fail("invalid frame magic");
            return {};
        }
        if (std::to_integer<std::uint8_t>(header[4]) != kVersion) {
            fail("unsupported frame version");
            return {};
        }
        const auto type = std::to_integer<std::uint8_t>(header[5]);
        if (!is_known_message_type(type)) {
            fail("unknown message type");
            return {};
        }
        const auto flags = read_u16(header + 6);
        if (flags != 0) {
            fail("unsupported frame flags");
            return {};
        }
        const auto body_size = static_cast<std::size_t>(read_u32(header + 8));
        if (body_size > kMaxBodySize) {
            fail("frame body is too large");
            return {};
        }
        const auto frame_size = kFrameHeaderSize + body_size;
        if (buffer_.size() - read_offset_ < frame_size)
            break;

        ChatFrame frame;
        frame.type = static_cast<MessageType>(type);
        frame.flags = flags;
        frame.request_id = read_u64(header + 12);
        frame.body = copy_bytes(header + kFrameHeaderSize, body_size);
        frames.push_back(std::move(frame));
        read_offset_ += frame_size;
    }

    if (buffer_.size() - read_offset_ > kMaxFrameSize) {
        fail("incomplete frame exceeds buffer limit");
        return {};
    }
    compact();
    return frames;
}

}  // namespace labchat::protocol
