#pragma once
#include <string>
#include <string_view>
namespace labchat::platform {
std::string random_hex(std::size_t bytes = 32);
std::string hash_secret(std::string_view value);
bool verify_secret(std::string_view value, const std::string &encoded);
std::string token_digest(std::string_view token);
} // namespace labchat::platform
