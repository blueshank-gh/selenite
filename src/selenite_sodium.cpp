#include "selenite_sodium.hpp"

#include <sodium.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <new>
#include <stdexcept>
#include <vector>

namespace selenite
{
    namespace
    {
        constexpr std::size_t k_max_randombytes = 16u * 1024u * 1024u;

        int fail(lua_State* L, const char* code, const char* message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, code);
            lua_setfield(L, -2, "code");
            lua_pushstring(L, message);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "sodium");
            lua_setfield(L, -2, "module");
            return 2;
        }

        int fail_bool(lua_State* L, const char* code, const char* message)
        {
            lua_pushboolean(L, 0);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, code);
            lua_setfield(L, -2, "code");
            lua_pushstring(L, message);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "sodium");
            lua_setfield(L, -2, "module");
            return 2;
        }

        bool ensure_sodium()
        {
            static std::once_flag flag;
            static std::atomic<int> state{ 0 };
            int current = state.load(std::memory_order_acquire);
            if (current != 0)
            {
                return current > 0;
            }
            std::call_once(flag, []() { state.store(sodium_init() >= 0 ? 1 : -1, std::memory_order_release); });
            return state.load(std::memory_order_acquire) > 0;
        }

        template<typename Fn> int guarded(lua_State* L, Fn&& fn)
        {
            try
            {
                return fn();
            }
            catch (const std::bad_alloc&)
            {
                return fail(L, "internal", "out of memory");
            }
            catch (const std::exception& error)
            {
                return fail(L, "internal", error.what());
            }
            catch (...)
            {
                return fail(L, "internal", "unexpected error");
            }
        }

        template<typename Fn> int guarded_bool(lua_State* L, Fn&& fn)
        {
            try
            {
                return fn();
            }
            catch (const std::bad_alloc&)
            {
                return fail_bool(L, "internal", "out of memory");
            }
            catch (const std::exception& error)
            {
                return fail_bool(L, "internal", error.what());
            }
            catch (...)
            {
                return fail_bool(L, "internal", "unexpected error");
            }
        }

        bool get_bytes(lua_State* L, int index, const unsigned char*& data, std::size_t& length)
        {
            if (lua_type(L, index) != LUA_TSTRING)
            {
                return false;
            }
            std::size_t size = 0;
            const char* value = lua_tolstring(L, index, &size);
            data = reinterpret_cast<const unsigned char*>(value != nullptr ? value : "");
            length = size;
            return true;
        }

        bool get_fixed(lua_State* L, int index, std::size_t expected, const unsigned char*& data)
        {
            std::size_t length = 0;
            if (!get_bytes(L, index, data, length) || length != expected)
            {
                return false;
            }
            return true;
        }

        bool get_size(lua_State* L, int index, std::size_t minimum, std::size_t maximum, std::size_t& out)
        {
            if (lua_type(L, index) != LUA_TNUMBER)
            {
                return false;
            }
            const double value = static_cast<double>(lua_tonumber(L, index));
            if (!std::isfinite(value) || value != std::floor(value))
            {
                return false;
            }
            if (value < static_cast<double>(minimum) || value > static_cast<double>(maximum))
            {
                return false;
            }
            out = static_cast<std::size_t>(value);
            return true;
        }

        int push_bytes(lua_State* L, const unsigned char* data, std::size_t length)
        {
            lua_pushlstring(L, reinterpret_cast<const char*>(data), length);
            return 1;
        }

        template<typename Fn> int with_output_buffer(std::size_t length, Fn&& fn)
        {
            constexpr std::size_t kStackBuffer = 2048;
            const std::size_t buffer_size = length == 0 ? 1 : length;
            if (buffer_size <= kStackBuffer)
            {
                std::array<unsigned char, kStackBuffer> buffer;
                return fn(buffer.data(), buffer_size);
            }
            std::vector<unsigned char> buffer(buffer_size);
            return fn(buffer.data(), buffer.size());
        }

        int push_random(lua_State* L, std::size_t length)
        {
            if (length <= 256)
            {
                unsigned char buffer[256];
                randombytes_buf(buffer, length);
                return push_bytes(L, buffer, length);
            }
            std::vector<unsigned char> buffer(length);
            randombytes_buf(buffer.data(), buffer.size());
            return push_bytes(L, buffer.data(), buffer.size());
        }

        template<
            std::size_t TagBytes, std::size_t KeyBytes, int (*Fn)(unsigned char*, const unsigned char*, unsigned long long, const unsigned char*)>
        int hmac_compute(lua_State* L)
        {
            const unsigned char* data = nullptr;
            std::size_t data_length = 0;
            const unsigned char* key = nullptr;
            if (!get_bytes(L, 1, data, data_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, KeyBytes, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            std::array<unsigned char, TagBytes> tag;
            if (Fn(tag.data(), data, static_cast<unsigned long long>(data_length), key) != 0)
            {
                return fail(L, "internal", "hmac failed");
            }
            return push_bytes(L, tag.data(), TagBytes);
        }

        enum class aead_algorithm
        {
            chacha20poly1305 = 0,
            xchacha20poly1305 = 1,
            aes256gcm = 2,
            aegis256 = 3
        };

        struct aead_chacha20poly1305
        {
            static constexpr std::size_t nonce_bytes = crypto_aead_chacha20poly1305_IETF_NPUBBYTES;
            static constexpr std::size_t key_bytes = crypto_aead_chacha20poly1305_IETF_KEYBYTES;
            static constexpr std::size_t abytes = crypto_aead_chacha20poly1305_IETF_ABYTES;

            static bool available()
            {
                return true;
            }

            static int encrypt(
                unsigned char* ciphertext, unsigned long long* ciphertext_length, const unsigned char* message, unsigned long long message_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_chacha20poly1305_ietf_encrypt(
                    ciphertext, ciphertext_length, message, message_length, nullptr, 0, nullptr, nonce, key);
            }

            static int decrypt(
                unsigned char* message, unsigned long long* message_length, const unsigned char* ciphertext, unsigned long long ciphertext_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_chacha20poly1305_ietf_decrypt(
                    message, message_length, nullptr, ciphertext, ciphertext_length, nullptr, 0, nonce, key);
            }
        };

        struct aead_xchacha20poly1305
        {
            static constexpr std::size_t nonce_bytes = crypto_aead_xchacha20poly1305_IETF_NPUBBYTES;
            static constexpr std::size_t key_bytes = crypto_aead_xchacha20poly1305_IETF_KEYBYTES;
            static constexpr std::size_t abytes = crypto_aead_xchacha20poly1305_IETF_ABYTES;

            static bool available()
            {
                return true;
            }

            static int encrypt(
                unsigned char* ciphertext, unsigned long long* ciphertext_length, const unsigned char* message, unsigned long long message_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_xchacha20poly1305_ietf_encrypt(
                    ciphertext, ciphertext_length, message, message_length, nullptr, 0, nullptr, nonce, key);
            }

            static int decrypt(
                unsigned char* message, unsigned long long* message_length, const unsigned char* ciphertext, unsigned long long ciphertext_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_xchacha20poly1305_ietf_decrypt(
                    message, message_length, nullptr, ciphertext, ciphertext_length, nullptr, 0, nonce, key);
            }
        };

        struct aead_aes256gcm
        {
            static constexpr std::size_t nonce_bytes = crypto_aead_aes256gcm_NPUBBYTES;
            static constexpr std::size_t key_bytes = crypto_aead_aes256gcm_KEYBYTES;
            static constexpr std::size_t abytes = crypto_aead_aes256gcm_ABYTES;

            static bool available()
            {
                static const bool ready = crypto_aead_aes256gcm_is_available() != 0;
                return ready;
            }

            static int encrypt(
                unsigned char* ciphertext, unsigned long long* ciphertext_length, const unsigned char* message, unsigned long long message_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_aes256gcm_encrypt(ciphertext, ciphertext_length, message, message_length, nullptr, 0, nullptr, nonce, key);
            }

            static int decrypt(
                unsigned char* message, unsigned long long* message_length, const unsigned char* ciphertext, unsigned long long ciphertext_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_aes256gcm_decrypt(message, message_length, nullptr, ciphertext, ciphertext_length, nullptr, 0, nonce, key);
            }
        };

#if defined(crypto_aead_aegis256_KEYBYTES)
        struct aead_aegis256
        {
            static constexpr std::size_t nonce_bytes = crypto_aead_aegis256_NPUBBYTES;
            static constexpr std::size_t key_bytes = crypto_aead_aegis256_KEYBYTES;
            static constexpr std::size_t abytes = crypto_aead_aegis256_ABYTES;

            static bool available()
            {
                return true;
            }

            static int encrypt(
                unsigned char* ciphertext, unsigned long long* ciphertext_length, const unsigned char* message, unsigned long long message_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_aegis256_encrypt(ciphertext, ciphertext_length, message, message_length, nullptr, 0, nullptr, nonce, key);
            }

            static int decrypt(
                unsigned char* message, unsigned long long* message_length, const unsigned char* ciphertext, unsigned long long ciphertext_length,
                const unsigned char* nonce, const unsigned char* key)
            {
                return crypto_aead_aegis256_decrypt(message, message_length, nullptr, ciphertext, ciphertext_length, nullptr, 0, nonce, key);
            }
        };
#else
        struct aead_aegis256
        {
            static constexpr std::size_t nonce_bytes = 32;
            static constexpr std::size_t key_bytes = 32;
            static constexpr std::size_t abytes = 32;

            static bool available()
            {
                return false;
            }

            static int encrypt(
                unsigned char*, unsigned long long*, const unsigned char*, unsigned long long, const unsigned char*, const unsigned char*)
            {
                return -1;
            }

            static int decrypt(
                unsigned char*, unsigned long long*, const unsigned char*, unsigned long long, const unsigned char*, const unsigned char*)
            {
                return -1;
            }
        };
#endif

        template<typename Traits> int aead_nonce_run(lua_State* L)
        {
            return push_random(L, Traits::nonce_bytes);
        }

        template<typename Traits> int aead_key_run(lua_State* L)
        {
            const bool has_base = lua_gettop(L) >= 1 && lua_type(L, 1) != LUA_TNIL;
            const bool has_salt = lua_gettop(L) >= 2 && lua_type(L, 2) != LUA_TNIL;

            const unsigned char* base = nullptr;
            std::size_t base_length = 0;
            const unsigned char* salt = nullptr;
            std::size_t salt_length = 0;

            if (has_base && !get_bytes(L, 1, base, base_length))
            {
                return fail(L, "invalid_argument", "base must be a string");
            }
            if (has_salt && !get_bytes(L, 2, salt, salt_length))
            {
                return fail(L, "invalid_argument", "salt must be a string");
            }

            std::array<unsigned char, Traits::key_bytes> key;
            if (!has_base && !has_salt)
            {
                randombytes_buf(key.data(), key.size());
            }
            else
            {
                crypto_generichash_state hash_state;
                if (crypto_generichash_init(&hash_state, nullptr, 0, key.size()) != 0)
                {
                    return fail(L, "internal", "key derivation failed");
                }
                if (has_salt && salt_length > 0 && crypto_generichash_update(&hash_state, salt, salt_length) != 0)
                {
                    return fail(L, "internal", "key derivation failed");
                }
                if (has_base && base_length > 0 && crypto_generichash_update(&hash_state, base, base_length) != 0)
                {
                    return fail(L, "internal", "key derivation failed");
                }
                if (crypto_generichash_final(&hash_state, key.data(), key.size()) != 0)
                {
                    return fail(L, "internal", "key derivation failed");
                }
            }

            lua_pushlstring(L, reinterpret_cast<const char*>(key.data()), key.size());
            sodium_memzero(key.data(), key.size());
            return 1;
        }

        template<typename Traits> int aead_encrypt_run(lua_State* L)
        {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* key = nullptr;
            const unsigned char* nonce = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, Traits::key_bytes, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (!get_fixed(L, 3, Traits::nonce_bytes, nonce))
            {
                return fail(L, "invalid_argument", "nonce has an invalid length");
            }
            if (!Traits::available())
            {
                return fail(L, "unsupported", "aead algorithm is not available");
            }

            return with_output_buffer(message_length + Traits::abytes, [&](unsigned char* ciphertext, std::size_t capacity) {
                (void)capacity;
                unsigned long long ciphertext_length = 0;
                if (Traits::encrypt(ciphertext, &ciphertext_length, message, static_cast<unsigned long long>(message_length), nonce, key) != 0)
                {
                    return fail(L, "internal", "aead encryption failed");
                }
                return push_bytes(L, ciphertext, static_cast<std::size_t>(ciphertext_length));
            });
        }

        template<typename Traits> int aead_decrypt_run(lua_State* L)
        {
            const unsigned char* ciphertext = nullptr;
            std::size_t ciphertext_length = 0;
            const unsigned char* key = nullptr;
            const unsigned char* nonce = nullptr;

            if (!get_bytes(L, 1, ciphertext, ciphertext_length))
            {
                return fail(L, "invalid_argument", "ciphertext must be a string");
            }
            if (!get_fixed(L, 2, Traits::key_bytes, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (!get_fixed(L, 3, Traits::nonce_bytes, nonce))
            {
                return fail(L, "invalid_argument", "nonce has an invalid length");
            }
            if (ciphertext_length < Traits::abytes)
            {
                return fail(L, "invalid_argument", "ciphertext is too short");
            }
            if (!Traits::available())
            {
                return fail(L, "unsupported", "aead algorithm is not available");
            }

            const std::size_t plain_length = ciphertext_length - Traits::abytes;
            return with_output_buffer(plain_length, [&](unsigned char* plaintext, std::size_t capacity) {
                unsigned long long plain_length_out = 0;
                if (Traits::decrypt(plaintext, &plain_length_out, ciphertext, static_cast<unsigned long long>(ciphertext_length), nonce, key) != 0)
                {
                    return fail(L, "crypto_error", "authentication failed");
                }
                lua_pushlstring(L, reinterpret_cast<const char*>(plaintext), static_cast<std::size_t>(plain_length_out));
                sodium_memzero(plaintext, capacity);
                return 1;
            });
        }

        template<typename Traits> int aead_encode_run(lua_State* L)
        {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* key = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, Traits::key_bytes, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (!Traits::available())
            {
                return fail(L, "unsupported", "aead algorithm is not available");
            }

            return with_output_buffer(Traits::nonce_bytes + message_length + Traits::abytes, [&](unsigned char* output, std::size_t capacity) {
                (void)capacity;
                randombytes_buf(output, Traits::nonce_bytes);
                unsigned long long ciphertext_length = 0;
                if (Traits::encrypt(
                        output + Traits::nonce_bytes, &ciphertext_length, message, static_cast<unsigned long long>(message_length), output, key)
                    != 0)
                {
                    return fail(L, "internal", "aead encryption failed");
                }
                return push_bytes(L, output, Traits::nonce_bytes + static_cast<std::size_t>(ciphertext_length));
            });
        }

        template<typename Traits> int aead_decode_run(lua_State* L)
        {
            const unsigned char* ciphertext = nullptr;
            std::size_t ciphertext_length = 0;
            const unsigned char* key = nullptr;

            if (!get_bytes(L, 1, ciphertext, ciphertext_length))
            {
                return fail(L, "invalid_argument", "ciphertext must be a string");
            }
            if (!get_fixed(L, 2, Traits::key_bytes, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (ciphertext_length < Traits::nonce_bytes + Traits::abytes)
            {
                return fail(L, "invalid_argument", "ciphertext is too short");
            }
            if (!Traits::available())
            {
                return fail(L, "unsupported", "aead algorithm is not available");
            }

            const std::size_t body_length = ciphertext_length - Traits::nonce_bytes;
            const std::size_t plain_length = body_length - Traits::abytes;
            return with_output_buffer(plain_length, [&](unsigned char* plaintext, std::size_t capacity) {
                unsigned long long plain_length_out = 0;
                if (Traits::decrypt(
                        plaintext, &plain_length_out, ciphertext + Traits::nonce_bytes, static_cast<unsigned long long>(body_length), ciphertext, key)
                    != 0)
                {
                    return fail(L, "crypto_error", "authentication failed");
                }
                lua_pushlstring(L, reinterpret_cast<const char*>(plaintext), static_cast<std::size_t>(plain_length_out));
                sodium_memzero(plaintext, capacity);
                return 1;
            });
        }

        aead_algorithm current_aead(lua_State* L)
        {
            return static_cast<aead_algorithm>(lua_tointeger(L, lua_upvalueindex(1)));
        }
    } // namespace

    int sodium_randombytes(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            std::size_t size = 0;
            if (!get_size(L, 1, 1, k_max_randombytes, size))
            {
                return fail(L, "invalid_argument", "size must be a positive integer within range");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, size);
        });
    }

    int sodium_hash_blake2b(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }

            std::size_t out_length = crypto_generichash_BYTES;
            if (lua_gettop(L) >= 2 && lua_type(L, 2) != LUA_TNIL)
            {
                if (!get_size(L, 2, crypto_generichash_BYTES_MIN, crypto_generichash_BYTES_MAX, out_length))
                {
                    return fail(L, "invalid_argument", "outlen must be an integer between 16 and 64");
                }
            }

            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            std::array<unsigned char, crypto_generichash_BYTES_MAX> digest;
            if (crypto_generichash(digest.data(), out_length, message, message_length, nullptr, 0) != 0)
            {
                return fail(L, "internal", "generichash failed");
            }
            return push_bytes(L, digest.data(), out_length);
        });
    }

    int sodium_hash_sha256(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            std::array<unsigned char, crypto_hash_sha256_BYTES> digest;
            if (crypto_hash_sha256(digest.data(), message, static_cast<unsigned long long>(message_length)) != 0)
            {
                return fail(L, "internal", "sha256 failed");
            }
            return push_bytes(L, digest.data(), digest.size());
        });
    }

    int sodium_hash_sha512(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            std::array<unsigned char, crypto_hash_sha512_BYTES> digest;
            if (crypto_hash_sha512(digest.data(), message, static_cast<unsigned long long>(message_length)) != 0)
            {
                return fail(L, "internal", "sha512 failed");
            }
            return push_bytes(L, digest.data(), digest.size());
        });
    }

    int sodium_hmac_key256(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, crypto_auth_hmacsha256_KEYBYTES);
        });
    }

    int sodium_hmac_sha256(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return hmac_compute<crypto_auth_hmacsha256_BYTES, crypto_auth_hmacsha256_KEYBYTES, &crypto_auth_hmacsha256>(L);
        });
    }

    int sodium_hmac_key512(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, crypto_auth_hmacsha512_KEYBYTES);
        });
    }

    int sodium_hmac_sha512(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return hmac_compute<crypto_auth_hmacsha512_BYTES, crypto_auth_hmacsha512_KEYBYTES, &crypto_auth_hmacsha512>(L);
        });
    }

    int sodium_hmac_key512256(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, crypto_auth_hmacsha512256_KEYBYTES);
        });
    }

    int sodium_hmac_sha512256(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return hmac_compute<crypto_auth_hmacsha512256_BYTES, crypto_auth_hmacsha512256_KEYBYTES, &crypto_auth_hmacsha512256>(L);
        });
    }

    int sodium_sign_keypair(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> public_key;
            std::array<unsigned char, crypto_sign_SECRETKEYBYTES> secret_key;
            if (crypto_sign_keypair(public_key.data(), secret_key.data()) != 0)
            {
                return fail(L, "internal", "sign keypair generation failed");
            }
            lua_pushlstring(L, reinterpret_cast<const char*>(public_key.data()), public_key.size());
            lua_pushlstring(L, reinterpret_cast<const char*>(secret_key.data()), secret_key.size());
            sodium_memzero(secret_key.data(), secret_key.size());
            return 2;
        });
    }

    int sodium_sign(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* secret = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, crypto_sign_SECRETKEYBYTES, secret))
            {
                return fail(L, "invalid_argument", "secret key has an invalid length");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            std::array<unsigned char, crypto_sign_BYTES> signature;
            unsigned long long signature_length = 0;
            if (crypto_sign_detached(signature.data(), &signature_length, message, message_length, secret) != 0)
            {
                return fail(L, "internal", "signing failed");
            }
            return push_bytes(L, signature.data(), static_cast<std::size_t>(signature_length));
        });
    }

    int sodium_sign_verify(lua_State* L)
    {
        return guarded_bool(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* signature = nullptr;
            const unsigned char* public_key = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail_bool(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, crypto_sign_BYTES, signature))
            {
                return fail_bool(L, "invalid_argument", "signature has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_sign_PUBLICKEYBYTES, public_key))
            {
                return fail_bool(L, "invalid_argument", "public key has an invalid length");
            }
            if (!ensure_sodium())
            {
                return fail_bool(L, "internal", "libsodium initialization failed");
            }

            if (crypto_sign_verify_detached(signature, message, message_length, public_key) != 0)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            lua_pushboolean(L, 1);
            return 1;
        });
    }

    int sodium_secretbox_keygen(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, crypto_secretbox_KEYBYTES);
        });
    }

    int sodium_secretbox_nonce(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, crypto_secretbox_NONCEBYTES);
        });
    }

    int sodium_secretbox_encrypt(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* key = nullptr;
            const unsigned char* nonce = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, crypto_secretbox_KEYBYTES, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_secretbox_NONCEBYTES, nonce))
            {
                return fail(L, "invalid_argument", "nonce has an invalid length");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            return with_output_buffer(message_length + crypto_secretbox_MACBYTES, [&](unsigned char* ciphertext, std::size_t capacity) {
                if (crypto_secretbox_easy(ciphertext, message, message_length, nonce, key) != 0)
                {
                    return fail(L, "internal", "secretbox encryption failed");
                }
                return push_bytes(L, ciphertext, capacity);
            });
        });
    }

    int sodium_secretbox_decrypt(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* ciphertext = nullptr;
            std::size_t ciphertext_length = 0;
            const unsigned char* key = nullptr;
            const unsigned char* nonce = nullptr;

            if (!get_bytes(L, 1, ciphertext, ciphertext_length))
            {
                return fail(L, "invalid_argument", "ciphertext must be a string");
            }
            if (!get_fixed(L, 2, crypto_secretbox_KEYBYTES, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_secretbox_NONCEBYTES, nonce))
            {
                return fail(L, "invalid_argument", "nonce has an invalid length");
            }
            if (ciphertext_length < crypto_secretbox_MACBYTES)
            {
                return fail(L, "invalid_argument", "ciphertext is too short");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            const std::size_t plain_length = ciphertext_length - crypto_secretbox_MACBYTES;
            return with_output_buffer(plain_length, [&](unsigned char* plaintext, std::size_t capacity) {
                if (crypto_secretbox_open_easy(plaintext, ciphertext, ciphertext_length, nonce, key) != 0)
                {
                    return fail(L, "crypto_error", "authentication failed");
                }
                lua_pushlstring(L, reinterpret_cast<const char*>(plaintext), plain_length);
                sodium_memzero(plaintext, plain_length == 0 ? 0 : capacity);
                return 1;
            });
        });
    }

    int sodium_secretbox_encode(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* key = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, crypto_secretbox_KEYBYTES, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            return with_output_buffer(
                crypto_secretbox_NONCEBYTES + message_length + crypto_secretbox_MACBYTES, [&](unsigned char* output, std::size_t capacity) {
                    randombytes_buf(output, crypto_secretbox_NONCEBYTES);
                    if (crypto_secretbox_easy(output + crypto_secretbox_NONCEBYTES, message, message_length, output, key) != 0)
                    {
                        return fail(L, "internal", "secretbox encryption failed");
                    }
                    return push_bytes(L, output, capacity);
                });
        });
    }

    int sodium_secretbox_decode(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* ciphertext = nullptr;
            std::size_t ciphertext_length = 0;
            const unsigned char* key = nullptr;

            if (!get_bytes(L, 1, ciphertext, ciphertext_length))
            {
                return fail(L, "invalid_argument", "ciphertext must be a string");
            }
            if (!get_fixed(L, 2, crypto_secretbox_KEYBYTES, key))
            {
                return fail(L, "invalid_argument", "key has an invalid length");
            }
            if (ciphertext_length < crypto_secretbox_NONCEBYTES + crypto_secretbox_MACBYTES)
            {
                return fail(L, "invalid_argument", "ciphertext is too short");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            const std::size_t body_length = ciphertext_length - crypto_secretbox_NONCEBYTES;
            const std::size_t plain_length = body_length - crypto_secretbox_MACBYTES;
            return with_output_buffer(plain_length, [&](unsigned char* plaintext, std::size_t capacity) {
                if (crypto_secretbox_open_easy(plaintext, ciphertext + crypto_secretbox_NONCEBYTES, body_length, ciphertext, key) != 0)
                {
                    return fail(L, "crypto_error", "authentication failed");
                }
                lua_pushlstring(L, reinterpret_cast<const char*>(plaintext), plain_length);
                sodium_memzero(plaintext, plain_length == 0 ? 0 : capacity);
                return 1;
            });
        });
    }

    int sodium_box_keypair(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            std::array<unsigned char, crypto_box_PUBLICKEYBYTES> public_key;
            std::array<unsigned char, crypto_box_SECRETKEYBYTES> secret_key;
            if (crypto_box_keypair(public_key.data(), secret_key.data()) != 0)
            {
                return fail(L, "internal", "box keypair generation failed");
            }
            lua_pushlstring(L, reinterpret_cast<const char*>(public_key.data()), public_key.size());
            lua_pushlstring(L, reinterpret_cast<const char*>(secret_key.data()), secret_key.size());
            sodium_memzero(secret_key.data(), secret_key.size());
            return 2;
        });
    }

    int sodium_box_nonce(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            return push_random(L, crypto_box_NONCEBYTES);
        });
    }

    int sodium_box_encrypt(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* nonce = nullptr;
            const unsigned char* peer_public = nullptr;
            const unsigned char* secret = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, crypto_box_NONCEBYTES, nonce))
            {
                return fail(L, "invalid_argument", "nonce has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_box_PUBLICKEYBYTES, peer_public))
            {
                return fail(L, "invalid_argument", "peer public key has an invalid length");
            }
            if (!get_fixed(L, 4, crypto_box_SECRETKEYBYTES, secret))
            {
                return fail(L, "invalid_argument", "secret key has an invalid length");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            return with_output_buffer(message_length + crypto_box_MACBYTES, [&](unsigned char* ciphertext, std::size_t capacity) {
                if (crypto_box_easy(ciphertext, message, message_length, nonce, peer_public, secret) != 0)
                {
                    return fail(L, "internal", "box encryption failed");
                }
                return push_bytes(L, ciphertext, capacity);
            });
        });
    }

    int sodium_box_decrypt(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* ciphertext = nullptr;
            std::size_t ciphertext_length = 0;
            const unsigned char* nonce = nullptr;
            const unsigned char* peer_public = nullptr;
            const unsigned char* secret = nullptr;

            if (!get_bytes(L, 1, ciphertext, ciphertext_length))
            {
                return fail(L, "invalid_argument", "ciphertext must be a string");
            }
            if (!get_fixed(L, 2, crypto_box_NONCEBYTES, nonce))
            {
                return fail(L, "invalid_argument", "nonce has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_box_PUBLICKEYBYTES, peer_public))
            {
                return fail(L, "invalid_argument", "peer public key has an invalid length");
            }
            if (!get_fixed(L, 4, crypto_box_SECRETKEYBYTES, secret))
            {
                return fail(L, "invalid_argument", "secret key has an invalid length");
            }
            if (ciphertext_length < crypto_box_MACBYTES)
            {
                return fail(L, "invalid_argument", "ciphertext is too short");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            const std::size_t plain_length = ciphertext_length - crypto_box_MACBYTES;
            return with_output_buffer(plain_length, [&](unsigned char* plaintext, std::size_t capacity) {
                if (crypto_box_open_easy(plaintext, ciphertext, ciphertext_length, nonce, peer_public, secret) != 0)
                {
                    return fail(L, "crypto_error", "authentication failed");
                }
                lua_pushlstring(L, reinterpret_cast<const char*>(plaintext), plain_length);
                sodium_memzero(plaintext, capacity);
                return 1;
            });
        });
    }

    int sodium_box_encode(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* message = nullptr;
            std::size_t message_length = 0;
            const unsigned char* peer_public = nullptr;
            const unsigned char* secret = nullptr;

            if (!get_bytes(L, 1, message, message_length))
            {
                return fail(L, "invalid_argument", "message must be a string");
            }
            if (!get_fixed(L, 2, crypto_box_PUBLICKEYBYTES, peer_public))
            {
                return fail(L, "invalid_argument", "peer public key has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_box_SECRETKEYBYTES, secret))
            {
                return fail(L, "invalid_argument", "secret key has an invalid length");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            return with_output_buffer(crypto_box_NONCEBYTES + message_length + crypto_box_MACBYTES, [&](unsigned char* output, std::size_t capacity) {
                randombytes_buf(output, crypto_box_NONCEBYTES);
                if (crypto_box_easy(output + crypto_box_NONCEBYTES, message, message_length, output, peer_public, secret) != 0)
                {
                    return fail(L, "internal", "box encryption failed");
                }
                return push_bytes(L, output, capacity);
            });
        });
    }

    int sodium_box_decode(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            const unsigned char* ciphertext = nullptr;
            std::size_t ciphertext_length = 0;
            const unsigned char* peer_public = nullptr;
            const unsigned char* secret = nullptr;

            if (!get_bytes(L, 1, ciphertext, ciphertext_length))
            {
                return fail(L, "invalid_argument", "ciphertext must be a string");
            }
            if (!get_fixed(L, 2, crypto_box_PUBLICKEYBYTES, peer_public))
            {
                return fail(L, "invalid_argument", "peer public key has an invalid length");
            }
            if (!get_fixed(L, 3, crypto_box_SECRETKEYBYTES, secret))
            {
                return fail(L, "invalid_argument", "secret key has an invalid length");
            }
            if (ciphertext_length < crypto_box_NONCEBYTES + crypto_box_MACBYTES)
            {
                return fail(L, "invalid_argument", "ciphertext is too short");
            }
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }

            const std::size_t body_length = ciphertext_length - crypto_box_NONCEBYTES;
            const std::size_t plain_length = body_length - crypto_box_MACBYTES;
            return with_output_buffer(plain_length, [&](unsigned char* plaintext, std::size_t capacity) {
                if (crypto_box_open_easy(plaintext, ciphertext + crypto_box_NONCEBYTES, body_length, ciphertext, peer_public, secret) != 0)
                {
                    return fail(L, "crypto_error", "authentication failed");
                }
                lua_pushlstring(L, reinterpret_cast<const char*>(plaintext), plain_length);
                sodium_memzero(plaintext, capacity);
                return 1;
            });
        });
    }

    int sodium_aead_nonce(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            switch (current_aead(L))
            {
                case aead_algorithm::chacha20poly1305:
                    return aead_nonce_run<aead_chacha20poly1305>(L);
                case aead_algorithm::xchacha20poly1305:
                    return aead_nonce_run<aead_xchacha20poly1305>(L);
                case aead_algorithm::aes256gcm:
                    return aead_nonce_run<aead_aes256gcm>(L);
                case aead_algorithm::aegis256:
                    return aead_nonce_run<aead_aegis256>(L);
            }
            return fail(L, "internal", "unknown aead algorithm");
        });
    }

    int sodium_aead_key(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            switch (current_aead(L))
            {
                case aead_algorithm::chacha20poly1305:
                    return aead_key_run<aead_chacha20poly1305>(L);
                case aead_algorithm::xchacha20poly1305:
                    return aead_key_run<aead_xchacha20poly1305>(L);
                case aead_algorithm::aes256gcm:
                    return aead_key_run<aead_aes256gcm>(L);
                case aead_algorithm::aegis256:
                    return aead_key_run<aead_aegis256>(L);
            }
            return fail(L, "internal", "unknown aead algorithm");
        });
    }

    int sodium_aead_encrypt(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            switch (current_aead(L))
            {
                case aead_algorithm::chacha20poly1305:
                    return aead_encrypt_run<aead_chacha20poly1305>(L);
                case aead_algorithm::xchacha20poly1305:
                    return aead_encrypt_run<aead_xchacha20poly1305>(L);
                case aead_algorithm::aes256gcm:
                    return aead_encrypt_run<aead_aes256gcm>(L);
                case aead_algorithm::aegis256:
                    return aead_encrypt_run<aead_aegis256>(L);
            }
            return fail(L, "internal", "unknown aead algorithm");
        });
    }

    int sodium_aead_decrypt(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            switch (current_aead(L))
            {
                case aead_algorithm::chacha20poly1305:
                    return aead_decrypt_run<aead_chacha20poly1305>(L);
                case aead_algorithm::xchacha20poly1305:
                    return aead_decrypt_run<aead_xchacha20poly1305>(L);
                case aead_algorithm::aes256gcm:
                    return aead_decrypt_run<aead_aes256gcm>(L);
                case aead_algorithm::aegis256:
                    return aead_decrypt_run<aead_aegis256>(L);
            }
            return fail(L, "internal", "unknown aead algorithm");
        });
    }

    int sodium_aead_encode(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            switch (current_aead(L))
            {
                case aead_algorithm::chacha20poly1305:
                    return aead_encode_run<aead_chacha20poly1305>(L);
                case aead_algorithm::xchacha20poly1305:
                    return aead_encode_run<aead_xchacha20poly1305>(L);
                case aead_algorithm::aes256gcm:
                    return aead_encode_run<aead_aes256gcm>(L);
                case aead_algorithm::aegis256:
                    return aead_encode_run<aead_aegis256>(L);
            }
            return fail(L, "internal", "unknown aead algorithm");
        });
    }

    int sodium_aead_decode(lua_State* L)
    {
        return guarded(L, [&]() -> int {
            if (!ensure_sodium())
            {
                return fail(L, "internal", "libsodium initialization failed");
            }
            switch (current_aead(L))
            {
                case aead_algorithm::chacha20poly1305:
                    return aead_decode_run<aead_chacha20poly1305>(L);
                case aead_algorithm::xchacha20poly1305:
                    return aead_decode_run<aead_xchacha20poly1305>(L);
                case aead_algorithm::aes256gcm:
                    return aead_decode_run<aead_aes256gcm>(L);
                case aead_algorithm::aegis256:
                    return aead_decode_run<aead_aegis256>(L);
            }
            return fail(L, "internal", "unknown aead algorithm");
        });
    }
} // namespace selenite
