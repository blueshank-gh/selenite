#include "selenite_hash.hpp"

#include "selenite_hash_internal.hpp"
#include "selenite_lua_util.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace selenite
{
    namespace
    {
        constexpr std::uint32_t k_crc32_polynomial = 0xEDB88320u;
        constexpr std::uint32_t k_crc32c_polynomial = 0x82F63B78u;

        std::array<std::uint32_t, 256> make_crc_table(std::uint32_t polynomial)
        {
            std::array<std::uint32_t, 256> table{};
            for (std::uint32_t i = 0; i < 256; ++i)
            {
                std::uint32_t value = i;
                for (int bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) != 0 ? ((value >> 1) ^ polynomial) : (value >> 1);
                }
                table[i] = value;
            }
            return table;
        }

        const std::array<std::uint32_t, 256>& crc32_table()
        {
            static const std::array<std::uint32_t, 256> table = make_crc_table(k_crc32_polynomial);
            return table;
        }

        const std::array<std::uint32_t, 256>& crc32c_table()
        {
            static const std::array<std::uint32_t, 256> table = make_crc_table(k_crc32c_polynomial);
            return table;
        }

        std::uint32_t crc32_compute(const std::string& data, std::uint32_t seed, const std::array<std::uint32_t, 256>& table)
        {
            std::uint32_t value = seed ^ 0xFFFFFFFFu;
            for (unsigned char byte : data)
            {
                value = (value >> 8) ^ table[(value ^ byte) & 0xFFu];
            }
            return value ^ 0xFFFFFFFFu;
        }

        std::uint32_t adler32_compute(const std::string& data, std::uint32_t seed)
        {
            constexpr std::uint32_t mod = 65521u;
            std::uint32_t first = seed & 0xFFFFu;
            std::uint32_t second = (seed >> 16) & 0xFFFFu;
            std::size_t offset = 0;
            while (offset < data.size())
            {
                const std::size_t block = data.size() - offset > 5552 ? 5552 : data.size() - offset;
                for (std::size_t i = 0; i < block; ++i)
                {
                    first += static_cast<unsigned char>(data[offset + i]);
                    second += first;
                }
                first %= mod;
                second %= mod;
                offset += block;
            }
            return (second << 16) | first;
        }

        std::uint32_t rotate_right(std::uint32_t value, unsigned int bits)
        {
            return (value >> bits) | (value << (32u - bits));
        }

        std::uint32_t load_be32(const unsigned char* data)
        {
            return (static_cast<std::uint32_t>(data[0]) << 24) | (static_cast<std::uint32_t>(data[1]) << 16)
                | (static_cast<std::uint32_t>(data[2]) << 8) | static_cast<std::uint32_t>(data[3]);
        }

        void store_be32(unsigned char* data, std::uint32_t value)
        {
            data[0] = static_cast<unsigned char>((value >> 24) & 0xFFu);
            data[1] = static_cast<unsigned char>((value >> 16) & 0xFFu);
            data[2] = static_cast<unsigned char>((value >> 8) & 0xFFu);
            data[3] = static_cast<unsigned char>(value & 0xFFu);
        }

        struct Sha256Context
        {
            std::uint32_t state[8]{};
            std::uint64_t total_bytes = 0;
            unsigned char buffer[64]{};
            std::size_t buffered = 0;

            void init()
            {
                state[0] = 0x6a09e667u;
                state[1] = 0xbb67ae85u;
                state[2] = 0x3c6ef372u;
                state[3] = 0xa54ff53au;
                state[4] = 0x510e527fu;
                state[5] = 0x9b05688cu;
                state[6] = 0x1f83d9abu;
                state[7] = 0x5be0cd19u;
                total_bytes = 0;
                buffered = 0;
            }

            void update(const unsigned char* data, std::size_t length)
            {
                if (length == 0)
                {
                    return;
                }
                total_bytes += static_cast<std::uint64_t>(length);
                std::size_t offset = 0;
                if (buffered > 0)
                {
                    const std::size_t take = (64 - buffered < length) ? (64 - buffered) : length;
                    std::memcpy(buffer + buffered, data, take);
                    buffered += take;
                    offset += take;
                    if (buffered == 64)
                    {
                        process_block(buffer);
                        buffered = 0;
                    }
                }
                while (length - offset >= 64)
                {
                    process_block(data + offset);
                    offset += 64;
                }
                if (offset < length)
                {
                    const std::size_t remaining = length - offset;
                    std::memcpy(buffer, data + offset, remaining);
                    buffered = remaining;
                }
            }

            std::array<unsigned char, 32> final()
            {
                const std::uint64_t bit_length = total_bytes * 8u;
                std::size_t index = buffered;
                buffer[index++] = 0x80;
                if (index > 56)
                {
                    while (index < 64)
                    {
                        buffer[index++] = 0;
                    }
                    process_block(buffer);
                    index = 0;
                }
                while (index < 56)
                {
                    buffer[index++] = 0;
                }
                store_be32(buffer + 56, static_cast<std::uint32_t>((bit_length >> 32) & 0xFFFFFFFFu));
                store_be32(buffer + 60, static_cast<std::uint32_t>(bit_length & 0xFFFFFFFFu));
                process_block(buffer);
                std::array<unsigned char, 32> digest{};
                for (std::size_t i = 0; i < 8; ++i)
                {
                    store_be32(digest.data() + i * 4, state[i]);
                }
                return digest;
            }

            void process_block(const unsigned char* block)
            {
                static constexpr std::uint32_t k[64] = {
                    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
                    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
                    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
                    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
                    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
                    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
                    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
                };
                std::uint32_t w[64]{};
                for (int i = 0; i < 16; ++i)
                {
                    w[i] = load_be32(block + i * 4);
                }
                for (int i = 16; i < 64; ++i)
                {
                    const std::uint32_t s0 = rotate_right(w[i - 15], 7) ^ rotate_right(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    const std::uint32_t s1 = rotate_right(w[i - 2], 17) ^ rotate_right(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }
                std::uint32_t a = state[0];
                std::uint32_t b = state[1];
                std::uint32_t c = state[2];
                std::uint32_t d = state[3];
                std::uint32_t e = state[4];
                std::uint32_t f = state[5];
                std::uint32_t g = state[6];
                std::uint32_t h = state[7];
                for (int i = 0; i < 64; ++i)
                {
                    const std::uint32_t s1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
                    const std::uint32_t ch = (e & f) ^ ((~e) & g);
                    const std::uint32_t temp1 = h + s1 + ch + k[i] + w[i];
                    const std::uint32_t s0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
                    const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                    const std::uint32_t temp2 = s0 + maj;
                    h = g;
                    g = f;
                    f = e;
                    e = d + temp1;
                    d = c;
                    c = b;
                    b = a;
                    a = temp1 + temp2;
                }
                state[0] += a;
                state[1] += b;
                state[2] += c;
                state[3] += d;
                state[4] += e;
                state[5] += f;
                state[6] += g;
                state[7] += h;
            }
        };

        int hash_fail(lua_State* L, const std::string& code, const std::string& message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 3);
            lua_pushlstring(L, code.data(), code.size());
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "hash");
            lua_setfield(L, -2, "module");
            return 2;
        }

        bool get_string_arg(lua_State* L, int index, std::string& out)
        {
            if (lua_type(L, index) != LUA_TSTRING)
            {
                return false;
            }
            std::size_t length = 0;
            const char* data = lua_tolstring(L, index, &length);
            out.assign(data != nullptr ? data : "", length);
            return true;
        }

        bool read_seed(lua_State* L, int index, std::uint32_t fallback, std::uint32_t& out, std::string& message)
        {
            out = fallback;
            if (lua_isnoneornil(L, index))
            {
                return true;
            }
            long long value = 0;
            if (!lua_util::lua_to_int64(L, index, value) || value < 0 || value > 4294967295LL)
            {
                message = "seed must be an integer between 0 and 4294967295";
                return false;
            }
            out = static_cast<std::uint32_t>(value);
            return true;
        }

        int hash_crc_common(lua_State* L, bool castagnoli)
        {
            std::string data;
            if (!get_string_arg(L, 1, data))
            {
                return hash_fail(L, "invalid_argument", "data must be a string");
            }
            std::uint32_t seed = 0;
            std::string message;
            if (!read_seed(L, 2, 0, seed, message))
            {
                return hash_fail(L, "invalid_argument", message);
            }
            const std::uint32_t value = crc32_compute(data, seed, castagnoli ? crc32c_table() : crc32_table());
            lua_util::push_lua_unsigned(L, value);
            return 1;
        }

        int hash_crc32(lua_State* L)
        {
            return hash_crc_common(L, false);
        }

        int hash_crc32c(lua_State* L)
        {
            return hash_crc_common(L, true);
        }

        int hash_adler32(lua_State* L)
        {
            std::string data;
            if (!get_string_arg(L, 1, data))
            {
                return hash_fail(L, "invalid_argument", "data must be a string");
            }
            std::uint32_t seed = 1;
            std::string message;
            if (!read_seed(L, 2, 1, seed, message))
            {
                return hash_fail(L, "invalid_argument", message);
            }
            lua_util::push_lua_unsigned(L, adler32_compute(data, seed));
            return 1;
        }

        int hash_sha256(lua_State* L)
        {
            std::string data;
            if (!get_string_arg(L, 1, data))
            {
                return hash_fail(L, "invalid_argument", "data must be a string");
            }
            Sha256Context context;
            context.init();
            context.update(reinterpret_cast<const unsigned char*>(data.data()), data.size());
            const std::array<unsigned char, 32> digest = context.final();
            lua_pushlstring(L, reinterpret_cast<const char*>(digest.data()), digest.size());
            return 1;
        }

        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }
    } // namespace

    void hash_push_module(lua_State* L)
    {
        lua_createtable(L, 0, 4);
        set_function(L, "crc32", &hash_crc32);
        set_function(L, "crc32c", &hash_crc32c);
        set_function(L, "adler32", &hash_adler32);
        set_function(L, "sha256", &hash_sha256);
    }

    namespace hash_detail
    {
        std::uint32_t crc32_bytes(const unsigned char* data, std::size_t length, std::uint32_t seed)
        {
            std::uint32_t value = seed ^ 0xFFFFFFFFu;
            const std::array<std::uint32_t, 256>& table = crc32_table();
            for (std::size_t i = 0; i < length; ++i)
            {
                value = (value >> 8) ^ table[(value ^ data[i]) & 0xFFu];
            }
            return value ^ 0xFFFFFFFFu;
        }
    } // namespace hash_detail
} // namespace selenite
