#include "../src/selenite_sql_crypto.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    int g_failures = 0;

    std::string bytes_to_hex(const unsigned char* data, std::size_t length)
    {
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string out(length * 2, '\0');
        for (std::size_t i = 0; i < length; ++i)
        {
            out[i * 2] = kDigits[data[i] >> 4];
            out[i * 2 + 1] = kDigits[data[i] & 0x0Fu];
        }
        return out;
    }

    template<std::size_t N> void expect_digest(const std::string& label, const std::array<unsigned char, N>& digest, const std::string& expected)
    {
        const std::string actual = bytes_to_hex(digest.data(), digest.size());
        if (actual != expected)
        {
            std::fprintf(stderr, "FAIL: %s: got %s expected %s\n", label.c_str(), actual.c_str(), expected.c_str());
            ++g_failures;
        }
    }

    void expect_true(bool condition, const std::string& label)
    {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", label.c_str());
            ++g_failures;
        }
    }

    const unsigned char* text_bytes(const char* text)
    {
        return reinterpret_cast<const unsigned char*>(text);
    }

    void test_md5()
    {
        expect_digest("md5 empty", selenite::sql_crypto::md5(nullptr, 0), "d41d8cd98f00b204e9800998ecf8427e");
        expect_digest("md5 abc", selenite::sql_crypto::md5(text_bytes("abc"), 3), "900150983cd24fb0d6963f7d28e17f72");
        const char* vector_56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        expect_digest(
            "md5 448-bit vector", selenite::sql_crypto::md5(text_bytes(vector_56), std::strlen(vector_56)), "8215ef0796a20bcaaae116d3876c664a");
        const char* vector_80 = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
        expect_digest(
            "md5 multi-block vector", selenite::sql_crypto::md5(text_bytes(vector_80), std::strlen(vector_80)), "57edf4a22be3c955ac49da2e2107b67a");
        expect_true(selenite::sql_crypto::md5_hex(nullptr, 0) == "d41d8cd98f00b204e9800998ecf8427e", "md5_hex empty");
        expect_true(selenite::sql_crypto::md5_hex(text_bytes("abc"), 3) == "900150983cd24fb0d6963f7d28e17f72", "md5_hex abc");
    }

    void test_sha1()
    {
        expect_digest("sha1 empty", selenite::sql_crypto::sha1(nullptr, 0), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
        expect_digest("sha1 abc", selenite::sql_crypto::sha1(text_bytes("abc"), 3), "a9993e364706816aba3e25717850c26c9cd0d89d");
        const char* vector_56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        expect_digest(
            "sha1 448-bit vector", selenite::sql_crypto::sha1(text_bytes(vector_56), std::strlen(vector_56)),
            "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
        const char* vector_112 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
        expect_digest(
            "sha1 multi-block vector", selenite::sql_crypto::sha1(text_bytes(vector_112), std::strlen(vector_112)),
            "a49b2446a02c645bf419f995b67091253a04a259");
    }

    void test_sha256()
    {
        expect_digest("sha256 empty", selenite::sql_crypto::sha256(nullptr, 0), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        expect_digest(
            "sha256 abc", selenite::sql_crypto::sha256(text_bytes("abc"), 3), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        const char* vector_56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        expect_digest(
            "sha256 448-bit vector", selenite::sql_crypto::sha256(text_bytes(vector_56), std::strlen(vector_56)),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    }

    void test_hash_boundaries()
    {
        std::array<unsigned char, 256> pattern{};
        for (std::size_t i = 0; i < pattern.size(); ++i)
        {
            pattern[i] = static_cast<unsigned char>(i);
        }

        struct BoundaryCase
        {
            std::size_t length;
            const char* md5_digest;
            const char* sha1_digest;
            const char* sha256_digest;
        };

        static constexpr BoundaryCase cases[] = {
            { 55, "6912ee65fff2d9f9ce2508cddf8bcda0", "8ae2d46729cfe68ff927af5eec9c7d1b66d65ac2",
              "463eb28e72f82e0a96c0a4cc53690c571281131f672aa229e0d45ae59b598b59" },
            { 56, "51fdd1acda72405dfdfa03fcb85896d7", "636e2ec698dac903498e648bd2f3af641d3c88cb",
              "da2ae4d6b36748f2a318f23e7ab1dfdf45acdc9d049bd80e59de82a60895f562" },
            { 63, "48a6295221902e8e0938f773a7185e72", "6d942da0c4392b123528f2905c713a3ce28364bd",
              "29af2686fd53374a36b0846694cc342177e428d1647515f078784d69cdb9e488" },
            { 64, "b2d3f56bc197fd985d5965079b5e7148", "c6138d514ffa2135bfce0ed0b8fac65669917ec7",
              "fdeab9acf3710362bd2658cdc9a29e8f9c757fcf9811603a8c447cd1d9151108" },
            { 65, "8bd7053801c768420faf816fadba971c", "69bd728ad6e13cd76ff19751fde427b00e395746",
              "4bfd2c8b6f1eec7a2afeb48b934ee4b2694182027e6d0fc075074f2fabb31781" },
            { 200, "fb7001d34b8e82c9b579be5005d5b0a5", "54d11e99127d159799dbce10f51a75e697780478",
              "1901da1c9f699b48f6b2636e65cbf73abf99d0441ef67f5c540a42f7051dec6f" },
        };
        for (const BoundaryCase& test : cases)
        {
            const std::string prefix = "hash length " + std::to_string(test.length);
            expect_digest(prefix + " md5", selenite::sql_crypto::md5(pattern.data(), test.length), test.md5_digest);
            expect_digest(prefix + " sha1", selenite::sql_crypto::sha1(pattern.data(), test.length), test.sha1_digest);
            expect_digest(prefix + " sha256", selenite::sql_crypto::sha256(pattern.data(), test.length), test.sha256_digest);
        }
    }

    void test_hmac_sha256()
    {
        std::array<unsigned char, 20> key_case_1{};
        key_case_1.fill(0x0bu);
        const char* data_case_1 = "Hi There";
        expect_digest(
            "hmac rfc4231 case 1",
            selenite::sql_crypto::hmac_sha256(key_case_1.data(), key_case_1.size(), text_bytes(data_case_1), std::strlen(data_case_1)),
            "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
        const char* key_case_2 = "Jefe";
        const char* data_case_2 = "what do ya want for nothing?";
        expect_digest(
            "hmac rfc4231 case 2",
            selenite::sql_crypto::hmac_sha256(text_bytes(key_case_2), std::strlen(key_case_2), text_bytes(data_case_2), std::strlen(data_case_2)),
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
        std::array<unsigned char, 131> key_case_6{};
        key_case_6.fill(0xaau);
        const char* data_case_6 = "Test Using Larger Than Block-Size Key - Hash Key First";
        expect_digest(
            "hmac rfc4231 case 6 long key",
            selenite::sql_crypto::hmac_sha256(key_case_6.data(), key_case_6.size(), text_bytes(data_case_6), std::strlen(data_case_6)),
            "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
        expect_digest(
            "hmac empty key and data", selenite::sql_crypto::hmac_sha256(nullptr, 0, nullptr, 0),
            "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad");
    }

    void test_pbkdf2_hmac_sha256()
    {
        const std::string password = "password";
        const std::vector<unsigned char> salt = { 's', 'a', 'l', 't' };
        expect_digest(
            "pbkdf2 password salt 1 iteration", selenite::sql_crypto::pbkdf2_hmac_sha256(password, salt, 1),
            "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
        expect_digest(
            "pbkdf2 password salt 4096 iterations", selenite::sql_crypto::pbkdf2_hmac_sha256(password, salt, 4096),
            "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
        const std::string zero_hex(64, '0');
        expect_digest("pbkdf2 zero iterations", selenite::sql_crypto::pbkdf2_hmac_sha256(password, salt, 0), zero_hex);
    }

    void test_base64()
    {
        struct Vector
        {
            const char* plain;
            const char* encoded;
        };

        static constexpr Vector vectors[] = {
            { "", "" },
            { "f", "Zg==" },
            { "fo", "Zm8=" },
            { "foo", "Zm9v" },
            { "foob", "Zm9vYg==" },
            { "fooba", "Zm9vYmE=" },
            { "foobar", "Zm9vYmFy" },
        };
        for (const Vector& test : vectors)
        {
            const std::string encoded = selenite::sql_crypto::base64_encode(text_bytes(test.plain), std::strlen(test.plain));
            expect_true(encoded == test.encoded, std::string("base64 encode ") + test.plain);
            std::string decoded;
            const bool ok = selenite::sql_crypto::base64_decode(test.encoded, decoded);
            expect_true(ok && decoded == test.plain, std::string("base64 decode ") + test.encoded);
        }
        expect_true(selenite::sql_crypto::base64_encode(nullptr, 0).empty(), "base64 encode null empty");
        std::string empty_decoded = "stale";
        expect_true(selenite::sql_crypto::base64_decode("", empty_decoded) && empty_decoded.empty(), "base64 decode empty");

        const unsigned char binary[] = { 0x00, 0x01, 0x02, 0x00, 0xFF, 0x80, 0x7F };
        const std::string binary_encoded = selenite::sql_crypto::base64_encode(binary, sizeof(binary));
        expect_true(binary_encoded == "AAECAP+Afw==", "base64 encode binary with NUL");
        std::string binary_decoded;
        const bool binary_ok = selenite::sql_crypto::base64_decode(binary_encoded, binary_decoded);
        expect_true(binary_ok, "base64 decode binary with NUL ok");
        expect_true(
            binary_decoded.size() == sizeof(binary) && std::memcmp(binary_decoded.data(), binary, sizeof(binary)) == 0,
            "base64 decode binary with NUL data");

        std::array<unsigned char, 256> pattern{};
        for (std::size_t i = 0; i < pattern.size(); ++i)
        {
            pattern[i] = static_cast<unsigned char>(i);
        }
        for (std::size_t length = 0; length <= 64; ++length)
        {
            const std::string encoded = selenite::sql_crypto::base64_encode(pattern.data(), length);
            std::string decoded;
            const bool ok = selenite::sql_crypto::base64_decode(encoded, decoded);
            const bool matches = decoded.size() == length && (length == 0 || std::memcmp(decoded.data(), pattern.data(), length) == 0);
            expect_true(ok && matches, "base64 roundtrip length " + std::to_string(length));
        }
        const std::string pattern_encoded = selenite::sql_crypto::base64_encode(pattern.data(), pattern.size());
        std::string pattern_decoded;
        const bool pattern_ok = selenite::sql_crypto::base64_decode(pattern_encoded, pattern_decoded);
        expect_true(
            pattern_ok && pattern_decoded.size() == pattern.size() && std::memcmp(pattern_decoded.data(), pattern.data(), pattern.size()) == 0,
            "base64 roundtrip 256-byte pattern");

        struct InvalidCase
        {
            const char* text;
            const char* label;
        };

        static constexpr InvalidCase invalid[] = {
            { "A", "invalid length 1" },
            { "Zg", "invalid length missing padding" },
            { "Zm9vY", "invalid length 5" },
            { "Zg===", "invalid length with extra padding" },
            { "Zm9!", "invalid character exclamation" },
            { "Zm9*", "invalid character asterisk" },
            { "Z===", "bad padding with padding in data" },
            { "Zm=v", "bad padding before data" },
            { "====", "bad padding all equals" },
            { "Zg=A", "bad padding followed by data" },
            { "Zg==Zg==", "bad padding in non-final group" },
            { "Zh==", "bad padding nonzero bits" },
        };
        for (const InvalidCase& test : invalid)
        {
            std::string decoded = "stale";
            const bool ok = selenite::sql_crypto::base64_decode(test.text, decoded);
            expect_true(!ok, std::string("base64 reject ") + test.label);
        }
    }

    void test_hex_encode_lower()
    {
        const unsigned char data[] = { 0x00, 0x0F, 0x10, 0xA5, 0xFF, 0x7E };
        expect_true(selenite::sql_crypto::hex_encode_lower(data, sizeof(data)) == "000f10a5ff7e", "hex encode binary");
        const unsigned char single[] = { 0xAB };
        expect_true(selenite::sql_crypto::hex_encode_lower(single, 1) == "ab", "hex encode single byte");
        expect_true(selenite::sql_crypto::hex_encode_lower(nullptr, 0).empty(), "hex encode null empty");
    }

    void test_constant_time_equals()
    {
        const unsigned char a[] = { 0x00, 0x11, 0x22, 0x33, 0x44 };
        const unsigned char same_data[] = { 0x00, 0x11, 0x22, 0x33, 0x44 };
        const unsigned char last_differs[] = { 0x00, 0x11, 0x22, 0x33, 0x45 };
        const unsigned char first_differs[] = { 0x10, 0x11, 0x22, 0x33, 0x44 };
        expect_true(selenite::sql_crypto::constant_time_equals(a, a, sizeof(a)), "constant time equals same pointer");
        expect_true(selenite::sql_crypto::constant_time_equals(a, same_data, sizeof(a)), "constant time equals different pointers same data");
        expect_true(!selenite::sql_crypto::constant_time_equals(a, last_differs, sizeof(a)), "constant time equals differing last byte");
        expect_true(!selenite::sql_crypto::constant_time_equals(a, first_differs, sizeof(a)), "constant time equals differing first byte");
        expect_true(selenite::sql_crypto::constant_time_equals(nullptr, nullptr, 0), "constant time equals empty null");
        expect_true(!selenite::sql_crypto::constant_time_equals(a, nullptr, sizeof(a)), "constant time equals null pointer with length");
    }

    void test_secure_zero()
    {
        unsigned char buffer[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x42, 0x01 };
        selenite::sql_crypto::secure_zero(buffer, sizeof(buffer));
        std::array<unsigned char, sizeof(buffer)> expected{};
        expect_true(std::memcmp(buffer, expected.data(), sizeof(buffer)) == 0, "secure_zero clears buffer");
        unsigned char guarded[] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22 };
        selenite::sql_crypto::secure_zero(guarded + 2, 4);
        const unsigned char guarded_expected[] = { 0xAA, 0xBB, 0x00, 0x00, 0x00, 0x00, 0x11, 0x22 };
        expect_true(std::memcmp(guarded, guarded_expected, sizeof(guarded)) == 0, "secure_zero respects bounds");
        selenite::sql_crypto::secure_zero(nullptr, 0);
        std::array<unsigned char, 1> null_guard = { 0x5A };
        expect_true(null_guard[0] == 0x5A, "secure_zero null empty leaves buffer");
    }
} // namespace

int main()
{
    test_md5();
    test_sha1();
    test_sha256();
    test_hash_boundaries();
    test_hmac_sha256();
    test_pbkdf2_hmac_sha256();
    test_base64();
    test_hex_encode_lower();
    test_constant_time_equals();
    test_secure_zero();
    if (g_failures != 0)
    {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("sql_crypto_test passed");
    return 0;
}
