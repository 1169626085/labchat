#include "password.hpp"
#include "platform/storage/sql.hpp"
#include <array>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

namespace labchat::platform {
namespace {
std::string hex(const unsigned char *data, std::size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        result += digits[data[i] >> 4];
        result += digits[data[i] & 15];
    }
    return result;
}
std::string derive(std::string_view value, const std::string &salt) {
    std::array<unsigned char, 32> hash{};
    require(PKCS5_PBKDF2_HMAC(value.data(), static_cast<int>(value.size()),
                              reinterpret_cast<const unsigned char *>(salt.data()),
                              static_cast<int>(salt.size()), 600000, EVP_sha256(), hash.size(),
                              hash.data()) == 1,
            "INTERNAL", "密码处理失败");
    return hex(hash.data(), hash.size());
}
} // namespace
std::string random_hex(std::size_t bytes) {
    std::string data(bytes, '\0');
    require(RAND_bytes(reinterpret_cast<unsigned char *>(data.data()), data.size()) == 1,
            "INTERNAL", "随机数生成失败");
    return hex(reinterpret_cast<const unsigned char *>(data.data()), data.size());
}
std::string hash_secret(std::string_view value) {
    auto salt = random_hex(16);
    return "pbkdf2-sha256$600000$" + salt + "$" + derive(value, salt);
}
bool verify_secret(std::string_view value, const std::string &encoded) {
    if (encoded.starts_with("legacy$")) {
        const auto actual = storage::hash_password(value), expected = encoded.substr(7);
        return actual.size() == expected.size() &&
               CRYPTO_memcmp(actual.data(), expected.data(), actual.size()) == 0;
    }
    const std::string prefix = "pbkdf2-sha256$600000$";
    if (!encoded.starts_with(prefix))
        return false;
    const auto delimiter = encoded.find('$', prefix.size());
    if (delimiter == std::string::npos)
        return false;
    auto expected = encoded.substr(delimiter + 1);
    auto actual = derive(value, encoded.substr(prefix.size(), delimiter - prefix.size()));
    return actual.size() == expected.size() &&
           CRYPTO_memcmp(actual.data(), expected.data(), actual.size()) == 0;
}
std::string token_digest(std::string_view token) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char *>(token.data()), token.size(), digest.data());
    return hex(digest.data(), digest.size());
}
} // namespace labchat::platform
