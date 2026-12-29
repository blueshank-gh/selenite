#include "selenite_runtime.hpp"
#include "selenite_archive.hpp"
#include "selenite_buffer.hpp"
#include "selenite_codecs.hpp"
#include "selenite_compression.hpp"
#include "selenite_hash.hpp"
#include "selenite_net.hpp"
#include "selenite_sessions.hpp"
#include "selenite_rpc.hpp"
#include "selenite_mq.hpp"
#include "selenite_nats.hpp"
#include "selenite_redis.hpp"
#include "selenite_sql.hpp"
#include "selenite_rtc.hpp"
#include "selenite_util.hpp"
#if SELENITE_ENABLE_SODIUM
    #include "selenite_sodium.hpp"
#endif

namespace selenite
{
    namespace
    {
        void set_function(lua_State* L, const char* name, lua_CFunction fn)
        {
            lua_pushcclosure(L, fn, 0);
            lua_setfield(L, -2, name);
        }

#if SELENITE_ENABLE_SODIUM
        void set_aead_function(lua_State* L, const char* name, lua_CFunction fn, int algorithm)
        {
            lua_pushinteger(L, algorithm);
            lua_pushcclosure(L, fn, 1);
            lua_setfield(L, -2, name);
        }

        void push_aead_namespace(lua_State* L, const char* primary, const char* alias, int algorithm)
        {
            lua_createtable(L, 0, 6);
            set_aead_function(L, "nonce", &sodium_aead_nonce, algorithm);
            set_aead_function(L, "key", &sodium_aead_key, algorithm);
            set_aead_function(L, "encrypt", &sodium_aead_encrypt, algorithm);
            set_aead_function(L, "decrypt", &sodium_aead_decrypt, algorithm);
            set_aead_function(L, "encode", &sodium_aead_encode, algorithm);
            set_aead_function(L, "decode", &sodium_aead_decode, algorithm);
            lua_pushvalue(L, -1);
            lua_setfield(L, -3, primary);
            lua_setfield(L, -2, alias);
        }
#endif
    } // namespace

    int module_open(lua_State* L)
    {
        ensure_runtime(L);
        raw_setup_metatable(L);
        buffer_setup_metatable(L);
        net_setup_metatables(L);
        rpc_setup_metatables(L);
        mq_setup_metatables(L);
        nats_setup_metatables(L);
        redis_setup_metatables(L);
#if SELENITE_ENABLE_POSTGRES || SELENITE_ENABLE_MYSQL
        sql_setup_metatables(L);
    #if SELENITE_ENABLE_POSTGRES
        sql_postgres_setup_metatables(L);
    #endif
    #if SELENITE_ENABLE_MYSQL
        sql_mysql_setup_metatables(L);
    #endif
#endif
        rtc_setup_metatables(L);

        lua_createtable(L, 0, 11);
        lua_pushstring(L, SELENITE_VERSION);
        lua_setfield(L, -2, "version");
        lua_createtable(L, 0, 6);
        set_function(L, "poll", &selenite_runtime_poll);
        set_function(L, "errors", &selenite_runtime_errors);
        set_function(L, "configure", &selenite_runtime_configure);
        set_function(L, "stats", &selenite_runtime_stats);
        set_function(L, "wait", &selenite_runtime_wait);
        set_function(L, "on_error", &selenite_runtime_on_error);
        lua_createtable(L, 0, 1);
        lua_pushcclosure(L, &selenite_runtime_call, 0);
        lua_setfield(L, -2, "__call");
        lua_setmetatable(L, -2);
        lua_setfield(L, -2, "runtime");

        lua_createtable(L, 0, 6);
        set_function(L, "now", &util_now);
        set_function(L, "sleep", &util_sleep);
        set_function(L, "await", &util_await);
        set_function(L, "promise", &util_promise);
        set_function(L, "uuid", &util_uuid);
        lua_createtable(L, 0, 3);
        set_function(L, "parse", &util_url_parse);
        set_function(L, "encode", &util_url_encode);
        set_function(L, "decode", &util_url_decode);
        lua_setfield(L, -2, "url");
        lua_createtable(L, 0, 1);
        set_function(L, "resolve", &util_address_resolve);
        lua_setfield(L, -2, "address");
        lua_setfield(L, -2, "util");

        hash_push_module(L);
        lua_setfield(L, -2, "hash");

        compression_push_module(L);
        lua_setfield(L, -2, "compression");

        archive_push_module(L);
        lua_setfield(L, -2, "archive");

        lua_createtable(L, 0, 5);
        set_function(L, "tcp_connect", &raw_tcp_connect);
        set_function(L, "tcp_listen", &raw_tcp_listen);
        set_function(L, "udp_bind", &raw_udp_bind);
        set_function(L, "unix_connect", &raw_unix_connect);
        set_function(L, "unix_listen", &raw_unix_listen);
        lua_setfield(L, -2, "raw");

        lua_createtable(L, 0, 11);
        set_function(L, "stream", &http_stream);
        set_function(L, "get", &http_get);
        set_function(L, "post", &http_post);
        set_function(L, "put", &http_put);
        set_function(L, "patch", &http_patch);
        set_function(L, "delete", &http_delete);
        set_function(L, "head", &http_head);
        set_function(L, "options", &http_options);
        set_function(L, "serve", &http_serve);
        set_function(L, "router", &http_router);
        set_function(L, "sessions", &http_sessions);
        lua_createtable(L, 0, 1);
        lua_pushcclosure(L, &http_call, 0);
        lua_setfield(L, -2, "__call");
        lua_setmetatable(L, -2);
        lua_setfield(L, -2, "http");

        lua_createtable(L, 0, 2);
        set_function(L, "connect", &ws_connect);
        set_function(L, "listen", &ws_listen);
        lua_setfield(L, -2, "ws");

        lua_createtable(L, 0, 2);
        set_function(L, "serve", &rpc_serve);
        set_function(L, "client", &rpc_client);
        lua_setfield(L, -2, "rpc");

        lua_createtable(L, 0, 1);
        set_function(L, "connect", &mq_connect);
        lua_setfield(L, -2, "mq");

        lua_createtable(L, 0, 3);
        set_function(L, "connect", &nats_connect);
        set_function(L, "jetstream", &nats_jetstream);
        set_function(L, "kv", &nats_kv);
        set_function(L, "object_store", &nats_object_store);
        lua_setfield(L, -2, "nats");

        lua_createtable(L, 0, 1);
        set_function(L, "connect", &redis_connect);
        lua_setfield(L, -2, "redis");

#if SELENITE_ENABLE_POSTGRES || SELENITE_ENABLE_MYSQL
        lua_createtable(L, 0, 4);
        sql_push_null(L);
        lua_setfield(L, -2, "null");
        set_function(L, "bytes", &sql_bytes);
    #if SELENITE_ENABLE_POSTGRES
        lua_createtable(L, 0, 1);
        set_function(L, "connect", &sql_postgres_connect);
        lua_setfield(L, -2, "postgres");
    #endif
    #if SELENITE_ENABLE_MYSQL
        lua_createtable(L, 0, 1);
        set_function(L, "connect", &sql_mysql_connect);
        lua_setfield(L, -2, "mysql");
    #endif
        lua_setfield(L, -2, "sql");
#endif

        lua_createtable(L, 0, 1);
        set_function(L, "peer", &rtc_peer);
        lua_setfield(L, -2, "rtc");

        lua_createtable(L, 0, 1);
        set_function(L, "new", &buffer_new);
        lua_setfield(L, -2, "buffer");

#if SELENITE_ENABLE_SODIUM
        lua_createtable(L, 0, 7);
        set_function(L, "randombytes", &sodium_randombytes);

        lua_createtable(L, 0, 3);
        set_function(L, "blake2b", &sodium_hash_blake2b);
        set_function(L, "sha256", &sodium_hash_sha256);
        set_function(L, "sha512", &sodium_hash_sha512);
        lua_setfield(L, -2, "hash");

        lua_createtable(L, 0, 6);
        set_function(L, "key256", &sodium_hmac_key256);
        set_function(L, "sha256", &sodium_hmac_sha256);
        set_function(L, "key512", &sodium_hmac_key512);
        set_function(L, "sha512", &sodium_hmac_sha512);
        set_function(L, "key512256", &sodium_hmac_key512256);
        set_function(L, "sha512256", &sodium_hmac_sha512256);
        lua_setfield(L, -2, "hmac");

        lua_createtable(L, 0, 3);
        set_function(L, "keypair", &sodium_sign_keypair);
        set_function(L, "sign", &sodium_sign);
        set_function(L, "verify", &sodium_sign_verify);
        lua_setfield(L, -2, "sign");

        lua_createtable(L, 0, 6);
        set_function(L, "keygen", &sodium_secretbox_keygen);
        set_function(L, "nonce", &sodium_secretbox_nonce);
        set_function(L, "encrypt", &sodium_secretbox_encrypt);
        set_function(L, "decrypt", &sodium_secretbox_decrypt);
        set_function(L, "encode", &sodium_secretbox_encode);
        set_function(L, "decode", &sodium_secretbox_decode);
        lua_setfield(L, -2, "secretbox");

        lua_createtable(L, 0, 6);
        set_function(L, "keypair", &sodium_box_keypair);
        set_function(L, "nonce", &sodium_box_nonce);
        set_function(L, "encrypt", &sodium_box_encrypt);
        set_function(L, "decrypt", &sodium_box_decrypt);
        set_function(L, "encode", &sodium_box_encode);
        set_function(L, "decode", &sodium_box_decode);
        lua_setfield(L, -2, "box");

        lua_createtable(L, 0, 4);
        push_aead_namespace(L, "chacha20poly1305", "chachapoly", 0);
        push_aead_namespace(L, "xchacha20poly1305", "xchachapoly", 1);
        push_aead_namespace(L, "aes256gcm", "gcm", 2);
        push_aead_namespace(L, "aegis256", "aegis", 3);
        lua_setfield(L, -2, "aead");

        lua_setfield(L, -2, "sodium");
#endif

        lua_createtable(L, 0, 9);
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &json_encode);
        set_function(L, "decode", &json_decode);
        lua_setfield(L, -2, "json");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &toml_encode);
        set_function(L, "decode", &toml_decode);
        lua_setfield(L, -2, "toml");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &yaml_encode);
        set_function(L, "decode", &yaml_decode);
        lua_setfield(L, -2, "yaml");
        lua_createtable(L, 0, 2);
        set_function(L, "parse", &xml_parse);
        set_function(L, "encode", &xml_encode);
        lua_setfield(L, -2, "xml");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &csv_encode);
        set_function(L, "decode", &csv_decode);
        lua_setfield(L, -2, "csv");
        lua_createtable(L, 0, 1);
        set_function(L, "escape", &html_escape);
        lua_setfield(L, -2, "html");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &form_encode);
        set_function(L, "decode", &form_decode);
        lua_setfield(L, -2, "form");
        lua_createtable(L, 0, 2);
        set_function(L, "encode", &hex_encode);
        set_function(L, "decode", &hex_decode);
        lua_setfield(L, -2, "hex");
        lua_createtable(L, 0, 4);
        set_function(L, "encode", &base64_encode);
        set_function(L, "decode", &base64_decode);
        set_function(L, "xencode", &base64_xencode);
        set_function(L, "xdecode", &base64_xdecode);
        lua_setfield(L, -2, "base64");
        lua_setfield(L, -2, "codecs");

        lua_pushvalue(L, -1);
#if defined(LUA_GLOBALSINDEX)
        lua_setfield(L, LUA_GLOBALSINDEX, "selenite");
#else
        lua_setglobal(L, "selenite");
#endif
        return 1;
    }
} // namespace selenite
