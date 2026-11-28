#pragma once

#include "protocol.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace labchat::protocol {

class FrameDecoder {
public:
    std::vector<ChatFrame> feed(std::span<const std::byte> bytes);

    bool failed() const noexcept { return failed_; }
    const std::string& error_message() const noexcept { return error_; }

private:
    bool fail(std::string message);
    void compact();

    std::vector<std::byte> buffer_;
    std::size_t read_offset_ = 0;
    bool failed_ = false;
    std::string error_;
};

}  // namespace labchat::protocol
