#include "selenite_nats.hpp"
#include "selenite_socket_stream.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_SODIUM
    #include <sodium.h>
#elif defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <bcrypt.h>
#endif

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
    #include <openssl/evp.h>
#endif

#include "selenite_lua_util.hpp"
#include "selenite_nats_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace nats_detail;

    namespace nats_detail
    {
        std::uint16_t nkeys_crc16(const unsigned char* data, std::size_t length)
        {
            std::uint16_t crc = 0;
            for (std::size_t i = 0; i < length; ++i)
            {
                crc ^= static_cast<std::uint16_t>(data[i]) << 8;
                for (int bit = 0; bit < 8; ++bit)
                {
                    if ((crc & 0x8000) != 0)
                    {
                        crc = static_cast<std::uint16_t>((crc << 1) ^ 0x1021);
                    }
                    else
                    {
                        crc = static_cast<std::uint16_t>(crc << 1);
                    }
                }
            }
            return crc;
        }

        int nkeys_base32_value(char c)
        {
            if (c >= 'A' && c <= 'Z')
            {
                return c - 'A';
            }
            if (c >= '2' && c <= '7')
            {
                return c - '2' + 26;
            }
            return -1;
        }

        bool nkeys_base32_decode(const std::string& text, std::vector<unsigned char>& out)
        {
            out.clear();
            out.reserve(text.size() * 5 / 8);
            std::uint32_t buffer = 0;
            int bits = 0;
            for (char c : text)
            {
                if (c == '\r' || c == '\n' || c == ' ' || c == '\t')
                {
                    continue;
                }
                int value = nkeys_base32_value(c);
                if (value < 0)
                {
                    return false;
                }
                buffer = (buffer << 5) | static_cast<std::uint32_t>(value);
                bits += 5;
                if (bits >= 8)
                {
                    bits -= 8;
                    out.push_back(static_cast<unsigned char>((buffer >> bits) & 0xFF));
                }
            }
            if (bits >= 5)
            {
                return false;
            }
            if (bits > 0)
            {
                std::uint32_t mask = (1u << bits) - 1u;
                if ((buffer & mask) != 0)
                {
                    return false;
                }
            }
            return true;
        }

        std::string nkeys_base32_encode(const unsigned char* data, std::size_t length)
        {
            static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
            std::string out;
            out.reserve((length * 8 + 4) / 5);
            std::uint32_t buffer = 0;
            int bits = 0;
            for (std::size_t i = 0; i < length; ++i)
            {
                buffer = (buffer << 8) | data[i];
                bits += 8;
                while (bits >= 5)
                {
                    bits -= 5;
                    out.push_back(alphabet[(buffer >> bits) & 31u]);
                }
            }
            if (bits > 0)
            {
                out.push_back(alphabet[(buffer << (5 - bits)) & 31u]);
            }
            return out;
        }

        std::string nkeys_encode_public(unsigned char prefix, const std::array<unsigned char, 32>& key)
        {
            std::vector<unsigned char> raw;
            raw.reserve(35);
            raw.push_back(prefix);
            raw.insert(raw.end(), key.begin(), key.end());
            std::uint16_t crc = nkeys_crc16(raw.data(), raw.size());
            raw.push_back(static_cast<unsigned char>(crc & 0xFF));
            raw.push_back(static_cast<unsigned char>((crc >> 8) & 0xFF));
            return nkeys_base32_encode(raw.data(), raw.size());
        }

        bool nkeys_validate_public(const std::string& text)
        {
            std::vector<unsigned char> raw;
            if (!nkeys_base32_decode(text, raw) || raw.size() != 35)
            {
                return false;
            }
            std::uint16_t expected = static_cast<std::uint16_t>(raw[33]) | (static_cast<std::uint16_t>(raw[34]) << 8);
            if (nkeys_crc16(raw.data(), 33) != expected)
            {
                return false;
            }
            return raw[0] == k_nkey_user_prefix;
        }

        bool ed25519_public_from_seed(const std::array<unsigned char, 32>& seed, std::array<unsigned char, 32>& public_key)
        {
#if SELENITE_ENABLE_SODIUM
            std::array<unsigned char, 64> secret_key{};
            if (crypto_sign_seed_keypair(public_key.data(), secret_key.data(), seed.data()) != 0)
            {
                sodium_memzero(secret_key.data(), secret_key.size());
                return false;
            }
            sodium_memzero(secret_key.data(), secret_key.size());
            return true;
#elif SELENITE_ENABLE_TLS
            EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
            if (key == nullptr)
            {
                return false;
            }
            std::size_t length = public_key.size();
            bool ok = EVP_PKEY_get_raw_public_key(key, public_key.data(), &length) == 1 && length == public_key.size();
            EVP_PKEY_free(key);
            return ok;
#else
            (void)seed;
            (void)public_key;
            return false;
#endif
        }

        bool ed25519_sign(const std::array<unsigned char, 32>& seed, const std::string& message, std::array<unsigned char, 64>& signature)
        {
#if SELENITE_ENABLE_SODIUM
            std::array<unsigned char, 32> public_key{};
            std::array<unsigned char, 64> secret_key{};
            if (crypto_sign_seed_keypair(public_key.data(), secret_key.data(), seed.data()) != 0)
            {
                sodium_memzero(secret_key.data(), secret_key.size());
                return false;
            }
            unsigned long long written = 0;
            bool ok = crypto_sign_detached(
                          signature.data(), &written, reinterpret_cast<const unsigned char*>(message.data()),
                          static_cast<unsigned long long>(message.size()), secret_key.data())
                    == 0
                && written == signature.size();
            sodium_memzero(secret_key.data(), secret_key.size());
            return ok;
#elif SELENITE_ENABLE_TLS
            EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
            if (key == nullptr)
            {
                return false;
            }
            EVP_MD_CTX* ctx = EVP_MD_CTX_new();
            bool ok = false;
            if (ctx != nullptr)
            {
                std::size_t length = signature.size();
                if (EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1
                    && EVP_DigestSign(ctx, signature.data(), &length, reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1)
                {
                    ok = length == signature.size();
                }
                EVP_MD_CTX_free(ctx);
            }
            EVP_PKEY_free(key);
            return ok;
#else
            (void)seed;
            (void)message;
            (void)signature;
            return false;
#endif
        }

        std::string base64url_encode_nopad(const unsigned char* data, std::size_t length)
        {
            static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
            std::string out;
            out.reserve((length * 4 + 2) / 3);
            std::size_t i = 0;
            while (i + 3 <= length)
            {
                std::uint32_t value = (static_cast<std::uint32_t>(data[i]) << 16) | (static_cast<std::uint32_t>(data[i + 1]) << 8) | data[i + 2];
                out.push_back(alphabet[(value >> 18) & 63u]);
                out.push_back(alphabet[(value >> 12) & 63u]);
                out.push_back(alphabet[(value >> 6) & 63u]);
                out.push_back(alphabet[value & 63u]);
                i += 3;
            }
            if (i < length)
            {
                std::uint32_t value = static_cast<std::uint32_t>(data[i]) << 16;
                bool second = i + 1 < length;
                if (second)
                {
                    value |= static_cast<std::uint32_t>(data[i + 1]) << 8;
                }
                out.push_back(alphabet[(value >> 18) & 63u]);
                out.push_back(alphabet[(value >> 12) & 63u]);
                if (second)
                {
                    out.push_back(alphabet[(value >> 6) & 63u]);
                }
            }
            return out;
        }

        std::string base64url_encode_padded(const unsigned char* data, std::size_t length)
        {
            std::string out = base64url_encode_nopad(data, length);
            while ((out.size() & 3u) != 0)
            {
                out.push_back('=');
            }
            return out;
        }

        int base64_any_value(char c)
        {
            if (c >= 'A' && c <= 'Z')
            {
                return c - 'A';
            }
            if (c >= 'a' && c <= 'z')
            {
                return c - 'a' + 26;
            }
            if (c >= '0' && c <= '9')
            {
                return c - '0' + 52;
            }
            if (c == '+' || c == '-')
            {
                return 62;
            }
            if (c == '/' || c == '_')
            {
                return 63;
            }
            return -1;
        }

        bool base64_decode_any(const std::string& text, std::string& out)
        {
            out.clear();
            out.reserve(text.size() * 3 / 4);
            std::uint32_t buffer = 0;
            int bits = 0;
            for (char c : text)
            {
                if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t')
                {
                    continue;
                }
                int value = base64_any_value(c);
                if (value < 0)
                {
                    return false;
                }
                buffer = (buffer << 6) | static_cast<std::uint32_t>(value);
                bits += 6;
                if (bits >= 8)
                {
                    bits -= 8;
                    out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
                }
            }
            return true;
        }

        std::array<unsigned char, 32> sha256_digest(const unsigned char* data, std::size_t length)
        {
            static const std::uint32_t k[64] = {
                0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
                0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
                0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
                0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
                0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
                0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
                0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
            };
            auto rotr = [](std::uint32_t value, unsigned bits) { return (value >> bits) | (value << (32 - bits)); };
            std::uint32_t h[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
            auto process_block = [&](const unsigned char* block) {
                std::uint32_t w[64] = {};
                for (int i = 0; i < 16; ++i)
                {
                    const unsigned char* p = block + i * 4;
                    w[i] = (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
                        | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
                }
                for (int i = 16; i < 64; ++i)
                {
                    std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }
                std::uint32_t a = h[0];
                std::uint32_t b = h[1];
                std::uint32_t c = h[2];
                std::uint32_t d = h[3];
                std::uint32_t e = h[4];
                std::uint32_t f = h[5];
                std::uint32_t g = h[6];
                std::uint32_t hh = h[7];
                for (int i = 0; i < 64; ++i)
                {
                    std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                    std::uint32_t ch = (e & f) ^ ((~e) & g);
                    std::uint32_t temp1 = hh + s1 + ch + k[i] + w[i];
                    std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                    std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                    std::uint32_t temp2 = s0 + maj;
                    hh = g;
                    g = f;
                    f = e;
                    e = d + temp1;
                    d = c;
                    c = b;
                    b = a;
                    a = temp1 + temp2;
                }
                h[0] += a;
                h[1] += b;
                h[2] += c;
                h[3] += d;
                h[4] += e;
                h[5] += f;
                h[6] += g;
                h[7] += hh;
            };
            std::size_t offset = 0;
            while (length - offset >= 64)
            {
                process_block(data + offset);
                offset += 64;
            }
            unsigned char tail[128] = {};
            const std::size_t remaining = length - offset;
            if (remaining > 0)
            {
                std::memcpy(tail, data + offset, remaining);
            }
            tail[remaining] = 0x80;
            const std::size_t tail_size = remaining < 56 ? 64 : 128;
            const std::uint64_t bits = static_cast<std::uint64_t>(length) * 8u;
            for (int i = 0; i < 8; ++i)
            {
                tail[tail_size - 1 - static_cast<std::size_t>(i)] = static_cast<unsigned char>((bits >> (i * 8)) & 0xFF);
            }
            process_block(tail);
            if (tail_size == 128)
            {
                process_block(tail + 64);
            }
            std::array<unsigned char, 32> digest{};
            for (int i = 0; i < 8; ++i)
            {
                digest[i * 4] = static_cast<unsigned char>((h[i] >> 24) & 0xFF);
                digest[i * 4 + 1] = static_cast<unsigned char>((h[i] >> 16) & 0xFF);
                digest[i * 4 + 2] = static_cast<unsigned char>((h[i] >> 8) & 0xFF);
                digest[i * 4 + 3] = static_cast<unsigned char>(h[i] & 0xFF);
            }
            return digest;
        }

        std::string trim_ascii(const std::string& value)
        {
            std::size_t start = 0;
            while (start < value.size() && (value[start] == ' ' || value[start] == '\t' || value[start] == '\r' || value[start] == '\n'))
            {
                ++start;
            }
            std::size_t end = value.size();
            while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r' || value[end - 1] == '\n'))
            {
                --end;
            }
            return value.substr(start, end - start);
        }

        void secure_zero_memory(void* data, std::size_t length)
        {
            if (data == nullptr || length == 0)
            {
                return;
            }
            volatile unsigned char* bytes = static_cast<volatile unsigned char*>(data);
            for (std::size_t i = 0; i < length; ++i)
            {
                bytes[i] = 0;
            }
        }

        void secure_zero_string(std::string& value)
        {
            if (!value.empty())
            {
                secure_zero_memory(&value[0], value.size());
            }
            value.clear();
        }

        bool creds_marker_line(const std::string& line, const std::string& marker)
        {
            return line.size() >= marker.size() + 10 && line.compare(0, 5, "-----") == 0 && line.compare(line.size() - 5, 5, "-----") == 0
                && line.find(marker) != std::string::npos;
        }

        bool extract_creds_block(const std::string& text, const std::string& begin_marker, const std::string& end_marker, std::string& out)
        {
            out.clear();
            std::size_t offset = 0;
            bool in_block = false;
            while (offset <= text.size())
            {
                std::size_t line_end = text.find('\n', offset);
                std::string line = text.substr(offset, line_end == std::string::npos ? std::string::npos : line_end - offset);
                line = trim_ascii(line);
                if (!in_block)
                {
                    if (creds_marker_line(line, begin_marker))
                    {
                        in_block = true;
                    }
                }
                else if (creds_marker_line(line, end_marker))
                {
                    return !out.empty();
                }
                else if (!line.empty())
                {
                    for (char c : line)
                    {
                        if (c != ' ' && c != '\t' && c != '\r')
                        {
                            out.push_back(c);
                        }
                    }
                }
                if (line_end == std::string::npos)
                {
                    break;
                }
                offset = line_end + 1;
            }
            out.clear();
            return false;
        }

        bool parse_nats_creds(const std::string& creds, std::string& jwt_out, std::string& seed_out)
        {
            return extract_creds_block(creds, "BEGIN NATS USER JWT", "END NATS USER JWT", jwt_out)
                && extract_creds_block(creds, "BEGIN USER NKEY SEED", "END USER NKEY SEED", seed_out);
        }

        bool nkeys_decode_seed(const std::string& text, std::array<unsigned char, 32>& seed, std::string& public_key)
        {
            std::vector<unsigned char> raw;
            if (!nkeys_base32_decode(text, raw) || raw.size() != 36)
            {
                return false;
            }
            SecureVectorWipe raw_wipe{ raw };
            std::uint16_t expected = static_cast<std::uint16_t>(raw[34]) | (static_cast<std::uint16_t>(raw[35]) << 8);
            if (nkeys_crc16(raw.data(), 34) != expected)
            {
                return false;
            }
            if ((raw[0] & 0xF8) != k_nkey_seed_prefix || (raw[1] & 0x07) != 0)
            {
                return false;
            }
            unsigned char prefix = static_cast<unsigned char>(((raw[0] & 0x07) << 5) | ((raw[1] & 0xF8) >> 3));
            if (prefix != k_nkey_user_prefix || raw[0] != (k_nkey_seed_prefix | (prefix >> 5)))
            {
                return false;
            }
            std::copy(raw.begin() + 2, raw.begin() + 34, seed.begin());
            std::array<unsigned char, 32> derived{};
            if (!ed25519_public_from_seed(seed, derived))
            {
                return false;
            }
            public_key = nkeys_encode_public(k_nkey_user_prefix, derived);
            return true;
        }

        bool ed25519_available()
        {
            return SELENITE_ENABLE_SODIUM || SELENITE_ENABLE_TLS;
        }

    } // namespace nats_detail

} // namespace selenite
