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
    }

    void nats_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.nats.client") != 0)
        {
            lua_pushcclosure(L, &nats_client_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_client_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.subscription") != 0)
        {
            lua_pushcclosure(L, &nats_subscription_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_subscription_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.request") != 0)
        {
            lua_pushcclosure(L, &nats_request_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_request_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.flush") != 0)
        {
            lua_pushcclosure(L, &nats_flush_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_flush_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.jetstream") != 0)
        {
            lua_pushcclosure(L, &nats_js_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_js_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.kv") != 0)
        {
            lua_pushcclosure(L, &nats_kv_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_kv_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.pull") != 0)
        {
            lua_pushcclosure(L, &nats_pull_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_pull_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.jsmsg") != 0)
        {
            lua_pushcclosure(L, &nats_js_message_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_js_message_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.object_store") != 0)
        {
            lua_pushcclosure(L, &nats_object_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &nats_object_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.kvop") != 0)
        {
            lua_pushcclosure(L, &nats_kvop_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.consumeop") != 0)
        {
            lua_pushcclosure(L, &nats_consumeop_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.nats.objectop") != 0)
        {
            lua_pushcclosure(L, &nats_objectop_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int nats_connect(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url_value = luaL_checklstring(L, 1, &url_len);
        std::string url(url_value, url_len);

        NatsUrlParts parts;
        if (!parse_nats_url(url, parts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool tls = parts.scheme == "tls";
#if !SELENITE_ENABLE_TLS
        if (tls)
        {
            lua_pushnil(L);
            lua_pushstring(L, "tls_unavailable");
            return 2;
        }
#endif

        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }

        auto state = std::make_shared<NatsClientState>(rt->io_pool.choose_binding());
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = parts.host;
        state->port = parts.port;
        state->tls = tls;

        int options_index = lua_istable(L, 2) ? 2 : 0;
        std::string ca_pem;
        std::string cert_pem;
        std::string key_pem;
        std::string seed_text;
        std::string nkey_text;
        std::string jwt_text;
        std::string creds_text;
        std::string creds_jwt;
        std::string creds_seed;
        SecretWipe secret_wipe{ { &key_pem, &seed_text, &jwt_text, &creds_text, &creds_jwt, &creds_seed } };
        if (options_index > 0)
        {
            state->has_name = table_string(L, options_index, "name", state->name);
            state->has_user = table_string(L, options_index, "user", state->user);
            state->has_pass = table_string(L, options_index, "pass", state->pass);
            state->has_token = table_string(L, options_index, "token", state->token);
            table_string(L, options_index, "seed", seed_text);
            table_string(L, options_index, "nkey", nkey_text);
            table_string(L, options_index, "jwt", jwt_text);
            table_string(L, options_index, "creds", creds_text);
            table_string(L, options_index, "inbox_prefix", state->inbox_prefix);
            state->verify_tls = table_bool(L, options_index, "verify_tls", true);
            table_string(L, options_index, "server_name", state->server_name);
            table_string(L, options_index, "ca_pem", ca_pem);
            table_string(L, options_index, "cert_pem", cert_pem);
            table_string(L, options_index, "key_pem", key_pem);
            long max_incoming = table_integer(L, options_index, "max_incoming_bytes", static_cast<long>(k_nats_default_max_incoming_bytes));
            state->max_incoming_bytes = max_incoming > 0 ? static_cast<std::size_t>(max_incoming) : k_nats_default_max_incoming_bytes;
            state->connect_timeout_ms = table_integer(L, options_index, "connect_timeout_ms", k_nats_default_connect_timeout_ms);
            state->reconnect_enabled = table_bool(L, options_index, "reconnect", true);
            long reconnect_delay = table_integer(L, options_index, "reconnect_delay_ms", 250);
            state->reconnect_delay_ms = reconnect_delay > 0 ? reconnect_delay : 1;
            long max_reconnect = table_integer(L, options_index, "max_reconnect_attempts", 0);
            state->max_reconnect_attempts = max_reconnect > 0 ? max_reconnect : 0;
            long reconnect_jitter = table_integer(L, options_index, "reconnect_jitter_ms", 0);
            state->reconnect_jitter_ms = reconnect_jitter > 0 ? reconnect_jitter : 0;
        }
        if (state->inbox_prefix.empty())
        {
            state->inbox_prefix = "_INBOX";
        }
        if (state->server_name.empty())
        {
            state->server_name = state->host;
        }

        seed_text = trim_ascii(seed_text);
        nkey_text = trim_ascii(nkey_text);
        jwt_text = trim_ascii(jwt_text);
        if (!creds_text.empty())
        {
            if (!parse_nats_creds(creds_text, creds_jwt, creds_seed))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (jwt_text.empty())
            {
                jwt_text = creds_jwt;
            }
            if (seed_text.empty())
            {
                seed_text = creds_seed;
            }
        }
        if (!seed_text.empty() && !ed25519_available())
        {
            lua_pushnil(L);
            lua_pushstring(L, "crypto_unavailable");
            return 2;
        }
        if (!seed_text.empty())
        {
            std::array<unsigned char, 32> decoded_seed{};
            std::string derived_public;
            if (!nkeys_decode_seed(seed_text, decoded_seed, derived_public))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!nkey_text.empty() && nkey_text != derived_public)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            state->auth_seed = decoded_seed;
            state->has_auth_seed = true;
            state->auth_public_key = std::move(derived_public);
        }
        else if (!nkey_text.empty())
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (!jwt_text.empty())
        {
            state->auth_jwt = std::move(jwt_text);
            state->has_auth_jwt = true;
            if (!state->has_auth_seed)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
        }
        if (!nkey_text.empty() && !nkeys_validate_public(nkey_text))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        if (!ca_pem.empty() || !cert_pem.empty() || !key_pem.empty())
        {
            if (!tls || cert_pem.empty() != key_pem.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
        }

#if SELENITE_ENABLE_TLS
        if (tls)
        {
            std::string tls_error;
            state->tls_context = rt->tls_context_cache ? rt->tls_context_cache->get(state->verify_tls, ca_pem, cert_pem, key_pem, tls_error)
                                                       : make_client_tls_context(state->verify_tls, ca_pem, cert_pem, key_pem, tls_error);
            if (!state->tls_context || !tls_error.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
        }
#endif

        if (options_index > 0)
        {
            state->on_connect_ref = take_handler(L, options_index, "on_connect");
            state->on_disconnect_ref = take_handler(L, options_index, "on_disconnect");
            state->on_reconnect_ref = take_handler(L, options_index, "on_reconnect");
            state->on_error_ref = take_handler(L, options_index, "on_error");
        }

        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.nats.client");
        asio::post(state->binding.io(), [state]() { state->start_connect(); });
        return 1;
    }

    int nats_jetstream(lua_State* L)
    {
        return js_handle_new(L);
    }

    int nats_kv(lua_State* L)
    {
        return kv_handle_new(L);
    }

    int nats_object_store(lua_State* L)
    {
        return object_handle_new(L);
    }
} // namespace selenite
