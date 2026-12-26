#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace selenite::sql_crypto
{
    std::array<unsigned char, 16> md5(const unsigned char* data, std::size_t length);
    std::string md5_hex(const unsigned char* data, std::size_t length);
    std::array<unsigned char, 20> sha1(const unsigned char* data, std::size_t length);
    std::array<unsigned char, 32> sha256(const unsigned char* data, std::size_t length);
    std::array<unsigned char, 32> hmac_sha256(const unsigned char* key, std::size_t key_length, const unsigned char* data, std::size_t data_length);
    std::array<unsigned char, 32> pbkdf2_hmac_sha256(const std::string& password, const std::vector<unsigned char>& salt, std::uint32_t iterations);
    std::string base64_encode(const unsigned char* data, std::size_t length);
    bool base64_decode(const std::string& text, std::string& out);
    std::string hex_encode_lower(const unsigned char* data, std::size_t length);
    bool constant_time_equals(const unsigned char* a, const unsigned char* b, std::size_t length);
    void secure_zero(void* data, std::size_t length);
} // namespace selenite::sql_crypto
