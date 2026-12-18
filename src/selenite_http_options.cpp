#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        bool is_http_startup_option(const std::string& key)
        {
            static const char* const names[] = {
                "host", "port", "tls", "cert_pem", "key_pem", "http2", "http3", "alt_svc", "io_workers", "backlog", "on_request", "on_error",
            };
            for (const char* name : names)
            {
                if (key == name)
                {
                    return true;
                }
            }
            return false;
        }

        bool is_http_tunable_option(const std::string& key)
        {
            static const char* const names[] = {
                "max_body_bytes",         "max_response_bytes",     "max_header_bytes",      "max_headers",
                "max_header_name_bytes",  "max_header_value_bytes", "max_url_bytes",         "max_header_list_size",
                "max_concurrent_streams", "stream_buffer_bytes",    "max_connections",       "header_timeout_ms",
                "body_timeout_ms",        "idle_timeout_ms",        "keep_alive_timeout_ms", "handler_timeout_ms",
                "write_timeout_ms",       "shutdown_timeout_ms",    "compression",           "compression_min_bytes",
                "expose_errors",          "send_queue_capacity",
            };
            for (const char* name : names)
            {
                if (key == name)
                {
                    return true;
                }
            }
            return false;
        }

        bool read_http_option_integer(lua_State* L, int index, const char* name, bool& present, long long& value)
        {
            present = false;
            lua_getfield(L, index, name);
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            if (lua_type(L, -1) != LUA_TNUMBER)
            {
                lua_pop(L, 1);
                return false;
            }
            const double number = static_cast<double>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            if (!std::isfinite(number) || std::floor(number) != number || number < -9007199254740992.0 || number > 9007199254740992.0)
            {
                return false;
            }
            value = static_cast<long long>(number);
            present = true;
            return true;
        }

        bool read_http_option_bool(lua_State* L, int index, const char* name, bool& present, bool& value)
        {
            present = false;
            lua_getfield(L, index, name);
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            if (lua_type(L, -1) != LUA_TBOOLEAN)
            {
                lua_pop(L, 1);
                return false;
            }
            value = lua_toboolean(L, -1) != 0;
            present = true;
            lua_pop(L, 1);
            return true;
        }

        bool parse_http_tunables(
            lua_State* L, int index, HttpOptionMode mode, const HttpServerTunables& base, HttpServerTunablesPatch& patch, std::string& error)
        {
            error.clear();
            if (!lua_istable(L, index))
            {
                if (mode == HttpOptionMode::InitialServe)
                {
                    return true;
                }
                error = "invalid_argument";
                return false;
            }
            int table_index = index;
            if (table_index < 0)
            {
                table_index = lua_gettop(L) + table_index + 1;
            }
            bool has_startup = false;
            bool has_unknown = false;
            lua_pushnil(L);
            while (lua_next(L, table_index) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    if (mode != HttpOptionMode::InitialServe)
                    {
                        has_unknown = true;
                    }
                    lua_pop(L, 1);
                    continue;
                }
                std::size_t key_len = 0;
                const char* key_text = lua_tolstring(L, -2, &key_len);
                std::string key(key_text != nullptr ? key_text : "", key_text != nullptr ? key_len : 0);
                if (is_http_startup_option(key))
                {
                    if (mode == HttpOptionMode::Configure)
                    {
                        has_startup = true;
                    }
                }
                else if (!is_http_tunable_option(key))
                {
                    if (mode != HttpOptionMode::InitialServe)
                    {
                        has_unknown = true;
                    }
                }
                lua_pop(L, 1);
            }
            if (has_startup)
            {
                error = "immutable_option";
                return false;
            }
            if (has_unknown)
            {
                error = "invalid_argument";
                return false;
            }

            const HttpServerTunables defaults;
            bool present = false;
            long long value = 0;
            std::size_t effective_max_body = base.max_body_bytes;
            if (!read_http_option_integer(L, table_index, "max_body_bytes", present, value))
            {
                error = "invalid_argument";
                return false;
            }
            if (present)
            {
                if (value < 0)
                {
                    effective_max_body = defaults.max_body_bytes;
                }
                else
                {
                    if (static_cast<unsigned long long>(value) > std::numeric_limits<std::size_t>::max())
                    {
                        error = "invalid_argument";
                        return false;
                    }
                    effective_max_body = static_cast<std::size_t>(value);
                }
                patch.max_body_bytes = effective_max_body;
            }

            if (!read_http_option_integer(L, table_index, "max_response_bytes", present, value))
            {
                error = "invalid_argument";
                return false;
            }
            if (present)
            {
                if (value < 0)
                {
                    patch.max_response_bytes = effective_max_body;
                }
                else
                {
                    if (static_cast<unsigned long long>(value) > std::numeric_limits<std::size_t>::max())
                    {
                        error = "invalid_argument";
                        return false;
                    }
                    patch.max_response_bytes = static_cast<std::size_t>(value);
                }
            }
            else if (mode == HttpOptionMode::InitialServe)
            {
                patch.max_response_bytes = effective_max_body;
            }

            auto parse_size = [&](const char* name, std::size_t default_value, std::optional<std::size_t>& target) -> bool {
                if (!read_http_option_integer(L, table_index, name, present, value))
                {
                    return false;
                }
                if (!present)
                {
                    return true;
                }
                if (value < 0)
                {
                    target = default_value;
                }
                else
                {
                    if (static_cast<unsigned long long>(value) > std::numeric_limits<std::size_t>::max())
                    {
                        return false;
                    }
                    target = static_cast<std::size_t>(value);
                }
                return true;
            };
            auto parse_timeout = [&](const char* name, long default_value, std::optional<long>& target) -> bool {
                if (!read_http_option_integer(L, table_index, name, present, value))
                {
                    return false;
                }
                if (!present)
                {
                    return true;
                }
                if (value < 0)
                {
                    target = default_value;
                }
                else
                {
                    if (value > static_cast<long long>(std::numeric_limits<long>::max()))
                    {
                        return false;
                    }
                    target = static_cast<long>(value);
                }
                return true;
            };
            auto parse_bool = [&](const char* name, std::optional<bool>& target) -> bool {
                bool flag = false;
                if (!read_http_option_bool(L, table_index, name, present, flag))
                {
                    return false;
                }
                if (present)
                {
                    target = flag;
                }
                return true;
            };

            if (!parse_size("max_header_bytes", defaults.max_header_bytes, patch.max_header_bytes)
                || !parse_size("max_headers", defaults.max_headers, patch.max_headers)
                || !parse_size("max_header_name_bytes", defaults.max_header_name_bytes, patch.max_header_name_bytes)
                || !parse_size("max_header_value_bytes", defaults.max_header_value_bytes, patch.max_header_value_bytes)
                || !parse_size("max_url_bytes", defaults.max_url_bytes, patch.max_url_bytes)
                || !parse_size("max_header_list_size", defaults.max_header_list_size, patch.max_header_list_size)
                || !parse_size("max_concurrent_streams", defaults.max_concurrent_streams, patch.max_concurrent_streams)
                || !parse_size("stream_buffer_bytes", defaults.stream_buffer_bytes, patch.stream_buffer_bytes)
                || !parse_size("max_connections", defaults.max_connections, patch.max_connections)
                || !parse_size("compression_min_bytes", defaults.compression_min_bytes, patch.compression_min_bytes)
                || !parse_timeout("header_timeout_ms", defaults.header_timeout_ms, patch.header_timeout_ms)
                || !parse_timeout("body_timeout_ms", defaults.body_timeout_ms, patch.body_timeout_ms)
                || !parse_timeout("idle_timeout_ms", defaults.idle_timeout_ms, patch.idle_timeout_ms)
                || !parse_timeout("keep_alive_timeout_ms", defaults.keep_alive_timeout_ms, patch.keep_alive_timeout_ms)
                || !parse_timeout("handler_timeout_ms", defaults.handler_timeout_ms, patch.handler_timeout_ms)
                || !parse_timeout("write_timeout_ms", defaults.write_timeout_ms, patch.write_timeout_ms)
                || !parse_timeout("shutdown_timeout_ms", defaults.shutdown_timeout_ms, patch.shutdown_timeout_ms)
                || !parse_bool("compression", patch.compression) || !parse_bool("expose_errors", patch.expose_errors))
            {
                error = "invalid_argument";
                return false;
            }

            if (!read_http_option_integer(L, table_index, "send_queue_capacity", present, value))
            {
                error = "invalid_argument";
                return false;
            }
            if (present)
            {
                if (value < 1 || value > 65536)
                {
                    patch.send_queue_capacity = defaults.send_queue_capacity;
                }
                else
                {
                    patch.send_queue_capacity = static_cast<std::size_t>(value);
                }
            }
            return true;
        }

        bool read_io_workers_option(lua_State* L, int index, std::string& out)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            lua_getfield(L, index, "io_workers");
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            bool ok = false;
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                const double number = static_cast<double>(lua_tonumber(L, -1));
                if (std::isfinite(number) && number >= 1.0 && number <= static_cast<double>(k_max_io_workers) && number == std::floor(number))
                {
                    out = std::to_string(static_cast<unsigned long long>(number));
                    ok = true;
                }
            }
            else if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                std::string text(value != nullptr ? value : "", len);
                if (text == "auto")
                {
                    out = text;
                    ok = true;
                }
                else if (!text.empty())
                {
                    std::size_t parsed = 0;
                    bool digits = true;
                    for (char c : text)
                    {
                        if (c < '0' || c > '9')
                        {
                            digits = false;
                            break;
                        }
                        parsed = parsed * 10 + static_cast<std::size_t>(c - '0');
                        if (parsed > k_max_io_workers)
                        {
                            digits = false;
                            break;
                        }
                    }
                    if (digits && parsed >= 1)
                    {
                        out = std::to_string(parsed);
                        ok = true;
                    }
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        bool read_redirect_options(lua_State* L, int index, bool& follow, bool& safe, long& max_redirects)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            follow = table_bool(L, index, "follow_redirects", false);
            max_redirects = table_integer(L, index, "max_redirects", 10);
            if (max_redirects < 0)
            {
                max_redirects = 10;
            }
            if (max_redirects > 100)
            {
                max_redirects = 100;
            }

            lua_getfield(L, index, "redirect_policy");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    return false;
                }
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                std::string policy(value != nullptr ? value : "", value != nullptr ? length : 0);
                if (policy == "safe")
                {
                    safe = true;
                }
                else if (policy == "all")
                {
                    safe = false;
                }
                else
                {
                    lua_pop(L, 1);
                    return false;
                }
            }
            lua_pop(L, 1);
            return true;
        }
    } // namespace net_detail

    namespace net_detail
    {
        void read_string_list(lua_State* L, int index, const char* name, std::string& out)
        {
            if (!lua_istable(L, index))
            {
                return;
            }
            lua_getfield(L, index, name);
            if (lua_istable(L, -1))
            {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
                lua_Integer count = static_cast<lua_Integer>(lua_rawlen(L, -1));
#else
                lua_Integer count = static_cast<lua_Integer>(lua_objlen(L, -1));
#endif
                for (lua_Integer i = 1; i <= count; ++i)
                {
                    lua_rawgeti(L, -1, static_cast<int>(i));
                    if (lua_type(L, -1) == LUA_TSTRING)
                    {
                        std::size_t len = 0;
                        const char* value = lua_tolstring(L, -1, &len);
                        if (!out.empty())
                        {
                            out += ',';
                        }
                        out.append(value, len);
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }

    } // namespace net_detail

} // namespace selenite
