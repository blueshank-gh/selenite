#include "selenite_sql_crypto.hpp"

#include <cstring>
#include <utility>

namespace selenite::sql_crypto
{
    namespace
    {
        constexpr std::uint32_t rotl32(std::uint32_t value, unsigned int bits)
        {
            return (value << bits) | (value >> (32u - bits));
        }

        constexpr std::uint32_t rotr32(std::uint32_t value, unsigned int bits)
        {
            return (value >> bits) | (value << (32u - bits));
        }

        std::uint32_t read_be32(const unsigned char* data)
        {
            return (static_cast<std::uint32_t>(data[0]) << 24) | (static_cast<std::uint32_t>(data[1]) << 16)
                | (static_cast<std::uint32_t>(data[2]) << 8) | static_cast<std::uint32_t>(data[3]);
        }

        void write_be32(unsigned char* out, std::uint32_t value)
        {
            out[0] = static_cast<unsigned char>((value >> 24) & 0xFFu);
            out[1] = static_cast<unsigned char>((value >> 16) & 0xFFu);
            out[2] = static_cast<unsigned char>((value >> 8) & 0xFFu);
            out[3] = static_cast<unsigned char>(value & 0xFFu);
        }

        std::uint32_t read_le32(const unsigned char* data)
        {
            return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) | (static_cast<std::uint32_t>(data[2]) << 16)
                | (static_cast<std::uint32_t>(data[3]) << 24);
        }

        void write_le32(unsigned char* out, std::uint32_t value)
        {
            out[0] = static_cast<unsigned char>(value & 0xFFu);
            out[1] = static_cast<unsigned char>((value >> 8) & 0xFFu);
            out[2] = static_cast<unsigned char>((value >> 16) & 0xFFu);
            out[3] = static_cast<unsigned char>((value >> 24) & 0xFFu);
        }

        void zero_memory(void* data, std::size_t length)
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

        struct Md5Context
        {
            std::uint32_t state[4]{};
            std::uint64_t total_bytes{};
            unsigned char buffer[64]{};
            std::size_t buffered{};

            void init()
            {
                state[0] = 0x67452301u;
                state[1] = 0xefcdab89u;
                state[2] = 0x98badcfeu;
                state[3] = 0x10325476u;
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

            std::array<unsigned char, 16> final()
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
                write_le32(buffer + 56, static_cast<std::uint32_t>(bit_length & 0xFFFFFFFFu));
                write_le32(buffer + 60, static_cast<std::uint32_t>((bit_length >> 32) & 0xFFFFFFFFu));
                process_block(buffer);
                std::array<unsigned char, 16> digest{};
                for (std::size_t i = 0; i < 4; ++i)
                {
                    write_le32(digest.data() + i * 4, state[i]);
                }
                return digest;
            }

            void process_block(const unsigned char* block)
            {
                static constexpr std::uint32_t k[64] = {
                    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu,
                    0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
                    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u, 0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
                    0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
                    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u, 0xf4292244u, 0x432aff97u,
                    0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
                    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
                };
                static constexpr unsigned int shifts[64] = { 7,  12, 17, 22, 7,  12, 17, 22, 7,  12, 17, 22, 7,  12, 17, 22, 5,  9,  14, 20, 5,  9,
                                                             14, 20, 5,  9,  14, 20, 5,  9,  14, 20, 4,  11, 16, 23, 4,  11, 16, 23, 4,  11, 16, 23,
                                                             4,  11, 16, 23, 6,  10, 15, 21, 6,  10, 15, 21, 6,  10, 15, 21, 6,  10, 15, 21 };
                std::uint32_t m[16]{};
                for (int i = 0; i < 16; ++i)
                {
                    m[i] = read_le32(block + i * 4);
                }
                std::uint32_t a = state[0];
                std::uint32_t b = state[1];
                std::uint32_t c = state[2];
                std::uint32_t d = state[3];
                for (int i = 0; i < 64; ++i)
                {
                    std::uint32_t f = 0;
                    int g = 0;
                    if (i < 16)
                    {
                        f = (b & c) | (~b & d);
                        g = i;
                    }
                    else if (i < 32)
                    {
                        f = (d & b) | (~d & c);
                        g = (5 * i + 1) % 16;
                    }
                    else if (i < 48)
                    {
                        f = b ^ c ^ d;
                        g = (3 * i + 5) % 16;
                    }
                    else
                    {
                        f = c ^ (b | ~d);
                        g = (7 * i) % 16;
                    }
                    const std::uint32_t previous_d = d;
                    d = c;
                    c = b;
                    b = b + rotl32(a + f + k[i] + m[g], shifts[i]);
                    a = previous_d;
                }
                state[0] += a;
                state[1] += b;
                state[2] += c;
                state[3] += d;
            }
        };

        struct Sha1Context
        {
            std::uint32_t state[5]{};
            std::uint64_t total_bytes{};
            unsigned char buffer[64]{};
            std::size_t buffered{};

            void init()
            {
                state[0] = 0x67452301u;
                state[1] = 0xefcdab89u;
                state[2] = 0x98badcfeu;
                state[3] = 0x10325476u;
                state[4] = 0xc3d2e1f0u;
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

            std::array<unsigned char, 20> final()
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
                write_be32(buffer + 56, static_cast<std::uint32_t>((bit_length >> 32) & 0xFFFFFFFFu));
                write_be32(buffer + 60, static_cast<std::uint32_t>(bit_length & 0xFFFFFFFFu));
                process_block(buffer);
                std::array<unsigned char, 20> digest{};
                for (std::size_t i = 0; i < 5; ++i)
                {
                    write_be32(digest.data() + i * 4, state[i]);
                }
                return digest;
            }

            void process_block(const unsigned char* block)
            {
                std::uint32_t w[80]{};
                for (int i = 0; i < 16; ++i)
                {
                    w[i] = read_be32(block + i * 4);
                }
                for (int i = 16; i < 80; ++i)
                {
                    w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
                }
                std::uint32_t a = state[0];
                std::uint32_t b = state[1];
                std::uint32_t c = state[2];
                std::uint32_t d = state[3];
                std::uint32_t e = state[4];
                for (int i = 0; i < 80; ++i)
                {
                    std::uint32_t f = 0;
                    std::uint32_t k = 0;
                    if (i < 20)
                    {
                        f = (b & c) | ((~b) & d);
                        k = 0x5a827999u;
                    }
                    else if (i < 40)
                    {
                        f = b ^ c ^ d;
                        k = 0x6ed9eba1u;
                    }
                    else if (i < 60)
                    {
                        f = (b & c) | (b & d) | (c & d);
                        k = 0x8f1bbcdcu;
                    }
                    else
                    {
                        f = b ^ c ^ d;
                        k = 0xca62c1d6u;
                    }
                    const std::uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
                    e = d;
                    d = c;
                    c = rotl32(b, 30);
                    b = a;
                    a = temp;
                }
                state[0] += a;
                state[1] += b;
                state[2] += c;
                state[3] += d;
                state[4] += e;
            }
        };

        struct Sha256Context
        {
            std::uint32_t state[8]{};
            std::uint64_t total_bytes{};
            unsigned char buffer[64]{};
            std::size_t buffered{};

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
                write_be32(buffer + 56, static_cast<std::uint32_t>((bit_length >> 32) & 0xFFFFFFFFu));
                write_be32(buffer + 60, static_cast<std::uint32_t>(bit_length & 0xFFFFFFFFu));
                process_block(buffer);
                std::array<unsigned char, 32> digest{};
                for (std::size_t i = 0; i < 8; ++i)
                {
                    write_be32(digest.data() + i * 4, state[i]);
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
                    w[i] = read_be32(block + i * 4);
                }
                for (int i = 16; i < 64; ++i)
                {
                    const std::uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    const std::uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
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
                    const std::uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
                    const std::uint32_t ch = (e & f) ^ ((~e) & g);
                    const std::uint32_t temp1 = h + s1 + ch + k[i] + w[i];
                    const std::uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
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

        int base64_value(unsigned char value)
        {
            if (value >= 'A' && value <= 'Z')
            {
                return value - 'A';
            }
            if (value >= 'a' && value <= 'z')
            {
                return value - 'a' + 26;
            }
            if (value >= '0' && value <= '9')
            {
                return value - '0' + 52;
            }
            if (value == '+')
            {
                return 62;
            }
            if (value == '/')
            {
                return 63;
            }
            return -1;
        }
    } // namespace

    std::array<unsigned char, 16> md5(const unsigned char* data, std::size_t length)
    {
        Md5Context context;
        context.init();
        context.update(data, length);
        return context.final();
    }

    std::string md5_hex(const unsigned char* data, std::size_t length)
    {
        const auto digest = md5(data, length);
        return hex_encode_lower(digest.data(), digest.size());
    }

    std::array<unsigned char, 20> sha1(const unsigned char* data, std::size_t length)
    {
        Sha1Context context;
        context.init();
        context.update(data, length);
        return context.final();
    }

    std::array<unsigned char, 32> sha256(const unsigned char* data, std::size_t length)
    {
        Sha256Context context;
        context.init();
        context.update(data, length);
        return context.final();
    }

    std::array<unsigned char, 32> hmac_sha256(const unsigned char* key, std::size_t key_length, const unsigned char* data, std::size_t data_length)
    {
        std::array<unsigned char, 64> block_key{};
        if (key_length > block_key.size())
        {
            const auto digest = sha256(key, key_length);
            std::memcpy(block_key.data(), digest.data(), digest.size());
        }
        else if (key_length > 0)
        {
            std::memcpy(block_key.data(), key, key_length);
        }
        std::array<unsigned char, 64> inner_pad{};
        std::array<unsigned char, 64> outer_pad{};
        for (std::size_t i = 0; i < block_key.size(); ++i)
        {
            inner_pad[i] = static_cast<unsigned char>(block_key[i] ^ 0x36u);
            outer_pad[i] = static_cast<unsigned char>(block_key[i] ^ 0x5cu);
        }
        Sha256Context inner;
        inner.init();
        inner.update(inner_pad.data(), inner_pad.size());
        inner.update(data, data_length);
        const auto inner_digest = inner.final();
        Sha256Context outer;
        outer.init();
        outer.update(outer_pad.data(), outer_pad.size());
        outer.update(inner_digest.data(), inner_digest.size());
        const auto digest = outer.final();
        zero_memory(block_key.data(), block_key.size());
        zero_memory(inner_pad.data(), inner_pad.size());
        zero_memory(outer_pad.data(), outer_pad.size());
        return digest;
    }

    std::array<unsigned char, 32> pbkdf2_hmac_sha256(const std::string& password, const std::vector<unsigned char>& salt, std::uint32_t iterations)
    {
        if (iterations == 0)
        {
            return {};
        }
        std::array<unsigned char, 64> block_key{};
        if (password.size() > block_key.size())
        {
            const auto digest = sha256(reinterpret_cast<const unsigned char*>(password.data()), password.size());
            std::memcpy(block_key.data(), digest.data(), digest.size());
        }
        else if (!password.empty())
        {
            std::memcpy(block_key.data(), password.data(), password.size());
        }
        std::array<unsigned char, 64> inner_pad{};
        std::array<unsigned char, 64> outer_pad{};
        for (std::size_t i = 0; i < block_key.size(); ++i)
        {
            inner_pad[i] = static_cast<unsigned char>(block_key[i] ^ 0x36u);
            outer_pad[i] = static_cast<unsigned char>(block_key[i] ^ 0x5cu);
        }
        Sha256Context inner_base;
        inner_base.init();
        inner_base.update(inner_pad.data(), inner_pad.size());
        Sha256Context outer_base;
        outer_base.init();
        outer_base.update(outer_pad.data(), outer_pad.size());

        std::array<unsigned char, 32> current{};
        {
            Sha256Context inner = inner_base;
            inner.update(salt.data(), salt.size());
            const unsigned char counter[4] = { 0x00, 0x00, 0x00, 0x01 };
            inner.update(counter, sizeof(counter));
            const auto inner_digest = inner.final();
            Sha256Context outer = outer_base;
            outer.update(inner_digest.data(), inner_digest.size());
            current = outer.final();
        }
        std::array<unsigned char, 32> result = current;
        for (std::uint32_t iteration = 1; iteration < iterations; ++iteration)
        {
            Sha256Context inner = inner_base;
            inner.update(current.data(), current.size());
            const auto inner_digest = inner.final();
            Sha256Context outer = outer_base;
            outer.update(inner_digest.data(), inner_digest.size());
            current = outer.final();
            for (std::size_t i = 0; i < result.size(); ++i)
            {
                result[i] = static_cast<unsigned char>(result[i] ^ current[i]);
            }
        }
        zero_memory(block_key.data(), block_key.size());
        zero_memory(inner_pad.data(), inner_pad.size());
        zero_memory(outer_pad.data(), outer_pad.size());
        return result;
    }

    std::string base64_encode(const unsigned char* data, std::size_t length)
    {
        static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const std::size_t full_blocks = length / 3;
        const std::size_t remainder = length % 3;
        std::string out(full_blocks * 4 + (remainder == 0 ? 0 : 4), '\0');
        std::size_t source = 0;
        std::size_t dest = 0;
        for (std::size_t block_index = 0; block_index < full_blocks; ++block_index)
        {
            const std::uint32_t block = (static_cast<std::uint32_t>(data[source]) << 16) | (static_cast<std::uint32_t>(data[source + 1]) << 8)
                | static_cast<std::uint32_t>(data[source + 2]);
            source += 3;
            out[dest++] = kAlphabet[(block >> 18) & 0x3Fu];
            out[dest++] = kAlphabet[(block >> 12) & 0x3Fu];
            out[dest++] = kAlphabet[(block >> 6) & 0x3Fu];
            out[dest++] = kAlphabet[block & 0x3Fu];
        }
        if (remainder > 0)
        {
            std::uint32_t block = static_cast<std::uint32_t>(data[source]) << 16;
            if (remainder == 2)
            {
                block |= static_cast<std::uint32_t>(data[source + 1]) << 8;
            }
            out[dest++] = kAlphabet[(block >> 18) & 0x3Fu];
            out[dest++] = kAlphabet[(block >> 12) & 0x3Fu];
            out[dest++] = remainder == 2 ? kAlphabet[(block >> 6) & 0x3Fu] : '=';
            out[dest++] = '=';
        }
        return out;
    }

    bool base64_decode(const std::string& text, std::string& out)
    {
        out.clear();
        if (text.empty())
        {
            return true;
        }
        if ((text.size() % 4) != 0)
        {
            return false;
        }
        const std::size_t groups = text.size() / 4;
        std::string decoded;
        decoded.reserve(groups * 3);
        for (std::size_t group = 0; group < groups; ++group)
        {
            const std::size_t offset = group * 4;
            const bool last_group = (group + 1) == groups;
            const int v0 = base64_value(static_cast<unsigned char>(text[offset]));
            const int v1 = base64_value(static_cast<unsigned char>(text[offset + 1]));
            if (v0 < 0 || v1 < 0)
            {
                return false;
            }
            const unsigned char c2 = static_cast<unsigned char>(text[offset + 2]);
            const unsigned char c3 = static_cast<unsigned char>(text[offset + 3]);
            if (c2 == '=')
            {
                if (!last_group || c3 != '=')
                {
                    return false;
                }
                if ((v1 & 0x0F) != 0)
                {
                    return false;
                }
                const std::uint32_t block = (static_cast<std::uint32_t>(v0) << 18) | (static_cast<std::uint32_t>(v1) << 12);
                decoded.push_back(static_cast<char>((block >> 16) & 0xFFu));
                continue;
            }
            const int v2 = base64_value(c2);
            if (v2 < 0)
            {
                return false;
            }
            if (c3 == '=')
            {
                if (!last_group)
                {
                    return false;
                }
                if ((v2 & 0x03) != 0)
                {
                    return false;
                }
                const std::uint32_t block = (static_cast<std::uint32_t>(v0) << 18) | (static_cast<std::uint32_t>(v1) << 12)
                    | (static_cast<std::uint32_t>(v2) << 6);
                decoded.push_back(static_cast<char>((block >> 16) & 0xFFu));
                decoded.push_back(static_cast<char>((block >> 8) & 0xFFu));
                continue;
            }
            const int v3 = base64_value(c3);
            if (v3 < 0)
            {
                return false;
            }
            const std::uint32_t block = (static_cast<std::uint32_t>(v0) << 18) | (static_cast<std::uint32_t>(v1) << 12)
                | (static_cast<std::uint32_t>(v2) << 6) | static_cast<std::uint32_t>(v3);
            decoded.push_back(static_cast<char>((block >> 16) & 0xFFu));
            decoded.push_back(static_cast<char>((block >> 8) & 0xFFu));
            decoded.push_back(static_cast<char>(block & 0xFFu));
        }
        out = std::move(decoded);
        return true;
    }

    std::string hex_encode_lower(const unsigned char* data, std::size_t length)
    {
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string out(length * 2, '\0');
        for (std::size_t i = 0; i < length; ++i)
        {
            const unsigned char value = data[i];
            out[i * 2] = kDigits[value >> 4];
            out[i * 2 + 1] = kDigits[value & 0x0Fu];
        }
        return out;
    }

    bool constant_time_equals(const unsigned char* a, const unsigned char* b, std::size_t length)
    {
        if (length == 0)
        {
            return true;
        }
        if (a == nullptr || b == nullptr)
        {
            return false;
        }
        volatile unsigned char diff = 0;
        for (std::size_t i = 0; i < length; ++i)
        {
            diff = static_cast<unsigned char>(diff | static_cast<unsigned char>(a[i] ^ b[i]));
        }
        return diff == 0;
    }

    void secure_zero(void* data, std::size_t length)
    {
        zero_memory(data, length);
    }
} // namespace selenite::sql_crypto
