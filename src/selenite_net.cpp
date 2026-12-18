#include "selenite_net.hpp"
#include "selenite_codecs.hpp"
#include "selenite_http.hpp"

#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"
#include "selenite_ws.hpp"
#include <asio.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace selenite
{
    namespace
    {
        constexpr long k_default_timeout_ms = 30000;
        constexpr long k_handler_wait_ms = 30000;
        constexpr long k_default_ws_handshake_ms = 5000;
        constexpr long k_default_body_bytes = 8 * 1024 * 1024;
        constexpr long k_default_compression_min_bytes = 256;
        constexpr long k_default_response_bytes = 8 * 1024 * 1024;
        constexpr std::size_t k_default_ws_send_queue = 256;
        constexpr const char* k_loopback_host = "127.0.0.1";

        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        struct HttpResponse;
        struct HttpServerState;

        struct HttpDrainWaiter : EventTargetBase
        {
            std::weak_ptr<Runtime> runtime;
            std::weak_ptr<HttpResponse> response;
            int resume_ref = LUA_NOREF;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct HttpResponseBox
        {
            std::shared_ptr<HttpResponse> response;
        };

        struct HttpResponse
        {
            bool finished = false;
            bool started = false;
            bool defer_send = false;
            bool deferred = false;
            bool expose_errors = false;
            std::size_t max_response_bytes = 0;
            int status = 200;
            std::string body;
            std::string request_method;
            std::vector<std::pair<std::string, std::string>> headers;
            std::shared_ptr<HttpExchange> exchange;
            std::weak_ptr<HttpServerState> server_state;
            std::shared_ptr<HttpDrainWaiter> drain_waiter;
        };

        void finish_http_drain_waiter(lua_State* L, const std::shared_ptr<HttpDrainWaiter>& waiter, bool invoke)
        {
            if (!waiter)
            {
                return;
            }
            if (auto response = waiter->response.lock())
            {
                if (response->drain_waiter == waiter)
                {
                    response->drain_waiter.reset();
                }
            }
            int resume_ref = waiter->resume_ref;
            waiter->resume_ref = LUA_NOREF;
            if (auto rt = waiter->runtime.lock())
            {
                rt->retire_event_target(waiter);
            }
            else
            {
                waiter->closed.store(true);
            }
            if (resume_ref == LUA_NOREF || resume_ref == LUA_REFNIL || L == nullptr)
            {
                return;
            }
            if (!invoke)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, resume_ref);
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, resume_ref);
            luaL_unref(L, LUA_REGISTRYINDEX, resume_ref);
            lua_pushboolean(L, 1);
            pcall_callback(L, 1, 0, "http drain");
            lua_settop(L, top);
        }

        bool HttpDrainWaiter::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            if (std::holds_alternative<StreamDrainEvent>(payload))
            {
                finish_http_drain_waiter(L, std::static_pointer_cast<HttpDrainWaiter>(self), true);
                return true;
            }
            return false;
        }

        std::string ascii_upper(std::string value)
        {
            for (char& c : value)
            {
                if (c >= 'a' && c <= 'z')
                {
                    c = static_cast<char>(c - 'a' + 'A');
                }
            }
            return value;
        }

        std::string ascii_lower(std::string value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return value;
        }

        int lua_arity_from_debug(lua_State* L, int func_index)
        {
            int top = lua_gettop(L);
            lua_getglobal(L, "debug");
            if (lua_istable(L, -1))
            {
                lua_getfield(L, -1, "getinfo");
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, func_index);
                    lua_pushliteral(L, "u");
                    if (lua_pcall(L, 2, 1, 0) == 0 && lua_istable(L, -1))
                    {
                        lua_getfield(L, -1, "nparams");
                        int nparams = -1;
                        if (lua_type(L, -1) == LUA_TNUMBER)
                        {
                            nparams = static_cast<int>(lua_tointeger(L, -1));
                        }
                        lua_settop(L, top);
                        return nparams;
                    }
                }
            }
            lua_settop(L, top);
            return -1;
        }

#if defined(DYN_SOL_USE_LUA51)
        int lua_arity_from_dump(lua_State* L, int func_index)
        {
            if (lua_iscfunction(L, func_index))
            {
                return -1;
            }
            int top = lua_gettop(L);
            lua_getglobal(L, "string");
            if (!lua_istable(L, -1))
            {
                lua_settop(L, top);
                return -1;
            }
            lua_getfield(L, -1, "dump");
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, top);
                return -1;
            }
            lua_pushvalue(L, func_index);
            if (lua_pcall(L, 1, 1, 0) != 0)
            {
                lua_settop(L, top);
                return -1;
            }
            std::size_t dumped_len = 0;
            const char* dumped_text = lua_tolstring(L, -1, &dumped_len);
            if (dumped_text == nullptr)
            {
                lua_settop(L, top);
                return -1;
            }
            std::string data(dumped_text, dumped_len);
            lua_settop(L, top);
            if (data.size() < 12)
            {
                return -1;
            }
            if (static_cast<unsigned char>(data[0]) != 0x1b || data[1] != 'L' || data[2] != 'u' || data[3] != 'a')
            {
                return -1;
            }
            if (static_cast<unsigned char>(data[4]) != 0x51)
            {
                return -1;
            }
            bool little_endian = static_cast<unsigned char>(data[6]) != 0;
            int int_size = static_cast<unsigned char>(data[7]);
            int size_t_size = static_cast<unsigned char>(data[8]);
            if (int_size <= 0 || int_size > 8 || size_t_size <= 0 || size_t_size > 8)
            {
                return -1;
            }
            auto read_unsigned = [&](std::size_t offset, int bytes, bool& ok) -> std::uint64_t {
                if (offset + static_cast<std::size_t>(bytes) > data.size())
                {
                    ok = false;
                    return 0;
                }
                std::uint64_t value = 0;
                if (little_endian)
                {
                    for (int i = bytes - 1; i >= 0; --i)
                    {
                        value = (value << 8) | static_cast<unsigned char>(data[offset + static_cast<std::size_t>(i)]);
                    }
                }
                else
                {
                    for (int i = 0; i < bytes; ++i)
                    {
                        value = (value << 8) | static_cast<unsigned char>(data[offset + static_cast<std::size_t>(i)]);
                    }
                }
                return value;
            };
            bool ok = true;
            std::size_t offset = 12;
            std::uint64_t source_size = read_unsigned(offset, size_t_size, ok);
            if (!ok)
            {
                return -1;
            }
            offset += static_cast<std::size_t>(size_t_size);
            if (source_size > data.size() - offset)
            {
                return -1;
            }
            offset += static_cast<std::size_t>(source_size);
            offset += static_cast<std::size_t>(int_size) * 2;
            if (offset + 2 > data.size())
            {
                return -1;
            }
            return static_cast<int>(static_cast<unsigned char>(data[offset + 1]));
        }
#endif

        int lua_function_arity(lua_State* L, int func_index)
        {
            int nparams = lua_arity_from_debug(L, func_index);
            if (nparams >= 0)
            {
                return nparams;
            }
#if defined(DYN_SOL_USE_LUA51)
            return lua_arity_from_dump(L, func_index);
#else
            return -1;
#endif
        }

        int take_handler(lua_State* L, int index, const char* name)
        {
            if (!lua_istable(L, index))
            {
                return LUA_NOREF;
            }
            lua_getfield(L, index, name);
            if (lua_isfunction(L, -1))
            {
                return luaL_ref(L, LUA_REGISTRYINDEX);
            }
            lua_pop(L, 1);
            return LUA_NOREF;
        }

        bool table_bool(lua_State* L, int index, const char* name, bool fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            bool value = fallback;
            if (lua_type(L, -1) == LUA_TBOOLEAN)
            {
                value = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);
            return value;
        }

        bool table_string(lua_State* L, int index, const char* name, std::string& out)
        {
            if (!lua_istable(L, index))
            {
                return false;
            }
            lua_getfield(L, index, name);
            bool ok = false;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                out.assign(value, len);
                ok = true;
            }
            lua_pop(L, 1);
            return ok;
        }

        long table_integer(lua_State* L, int index, const char* name, long fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            long value = fallback;
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                value = static_cast<long>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);
            return value;
        }

        enum class HttpOptionMode
        {
            InitialServe,
            Configure,
            RepeatedServe
        };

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

        void read_header_table(lua_State* L, int index, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (!lua_istable(L, index))
            {
                return;
            }
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t key_len = 0;
                    std::size_t value_len = 0;
                    const char* key = lua_tolstring(L, -2, &key_len);
                    const char* value = lua_tolstring(L, -1, &value_len);
                    if (key != nullptr)
                    {
                        out.emplace_back(std::string(key, key_len), std::string(value != nullptr ? value : "", value != nullptr ? value_len : 0));
                    }
                }
                lua_pop(L, 1);
            }
        }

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

        void read_nested_headers(lua_State* L, int index, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (!lua_istable(L, index))
            {
                return;
            }
            lua_getfield(L, index, "headers");
            if (lua_istable(L, -1))
            {
                read_header_table(L, lua_gettop(L), out);
            }
            lua_pop(L, 1);
        }

        bool token_char(unsigned char c)
        {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            {
                return true;
            }
            switch (c)
            {
                case '!':
                case '#':
                case '$':
                case '%':
                case '&':
                case '\'':
                case '*':
                case '+':
                case '-':
                case '.':
                case '^':
                case '_':
                case '`':
                case '|':
                case '~':
                    return true;
                default:
                    return false;
            }
        }

        bool valid_host_name(const std::string& name)
        {
            if (name.empty())
            {
                return false;
            }
            for (unsigned char c : name)
            {
                if (!token_char(c))
                {
                    return false;
                }
            }
            return true;
        }

        bool valid_field_value(const std::string& value)
        {
            for (unsigned char c : value)
            {
                if (c == 0 || c == '\r' || c == '\n' || c == 0x7F)
                {
                    return false;
                }
                if (c < 0x20 && c != '\t')
                {
                    return false;
                }
            }
            return true;
        }

        bool valid_cookie_value(const std::string& value)
        {
            for (unsigned char c : value)
            {
                if (c == 0 || c == '\r' || c == '\n' || c == ';' || c == 0x7F)
                {
                    return false;
                }
                if (c < 0x20 && c != '\t')
                {
                    return false;
                }
            }
            return true;
        }

        std::string trim_ows(const std::string& value)
        {
            std::size_t first = 0;
            std::size_t last = value.size();
            while (first < last && (value[first] == ' ' || value[first] == '\t'))
            {
                ++first;
            }
            while (last > first && (value[last - 1] == ' ' || value[last - 1] == '\t'))
            {
                --last;
            }
            return value.substr(first, last - first);
        }

        bool has_header_named(const std::vector<std::pair<std::string, std::string>>& headers, const char* name)
        {
            for (const auto& entry : headers)
            {
                if (ascii_lower(entry.first) == name)
                {
                    return true;
                }
            }
            return false;
        }

        void set_or_replace_header(std::vector<std::pair<std::string, std::string>>& headers, const std::string& name, const std::string& value)
        {
            const std::string key = ascii_lower(name);
            for (auto it = headers.begin(); it != headers.end();)
            {
                if (ascii_lower(it->first) == key)
                {
                    it = headers.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            headers.emplace_back(name, value);
        }

        void parse_cookie_header(const std::string& header, std::vector<std::pair<std::string, std::string>>& out)
        {
            std::size_t start = 0;
            while (start <= header.size())
            {
                std::size_t semicolon = header.find(';', start);
                std::string piece = trim_ows(header.substr(start, semicolon == std::string::npos ? std::string::npos : semicolon - start));
                if (!piece.empty())
                {
                    std::size_t equal = piece.find('=');
                    if (equal != std::string::npos)
                    {
                        std::string name = trim_ows(piece.substr(0, equal));
                        std::string value = trim_ows(piece.substr(equal + 1));
                        if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                        {
                            value = value.substr(1, value.size() - 2);
                        }
                        if (!name.empty())
                        {
                            out.emplace_back(std::move(name), std::move(value));
                        }
                    }
                }
                if (semicolon == std::string::npos)
                {
                    break;
                }
                start = semicolon + 1;
            }
        }

        bool read_cookie_table(lua_State* L, int index, std::string& out)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            lua_getfield(L, index, "cookies");
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return false;
            }

            int table = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, table) != 0)
            {
                std::string name;
                std::string value;
                bool ok = lua_type(L, -2) == LUA_TSTRING;
                if (ok)
                {
                    std::size_t len = 0;
                    const char* key = lua_tolstring(L, -2, &len);
                    name.assign(key != nullptr ? key : "", key != nullptr ? len : 0);
                }
                if (ok && (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER))
                {
                    std::size_t len = 0;
                    const char* text = lua_tolstring(L, -1, &len);
                    value.assign(text != nullptr ? text : "", text != nullptr ? len : 0);
                }
                else
                {
                    ok = false;
                }
                lua_pop(L, 1);

                if (!ok || !valid_host_name(name) || !valid_cookie_value(value))
                {
                    lua_pop(L, 2);
                    return false;
                }
                if (!out.empty())
                {
                    out += "; ";
                }
                out += name;
                out += '=';
                out += value;
            }
            lua_pop(L, 1);
            return true;
        }

        std::string http_date_string(long long epoch_seconds)
        {
            static const char* const weekdays[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
            static const char* const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
            std::time_t value = static_cast<std::time_t>(epoch_seconds);
            std::tm parts{};
#if defined(_WIN32)
            if (gmtime_s(&parts, &value) != 0)
            {
                return std::string();
            }
#else
            if (gmtime_r(&value, &parts) == nullptr)
            {
                return std::string();
            }
#endif
            if (parts.tm_wday < 0 || parts.tm_wday > 6 || parts.tm_mon < 0 || parts.tm_mon > 11)
            {
                return std::string();
            }
            char buffer[64];
            std::snprintf(
                buffer, sizeof(buffer), "%s, %02d %s %04d %02d:%02d:%02d GMT", weekdays[parts.tm_wday], parts.tm_mday, months[parts.tm_mon],
                parts.tm_year + 1900, parts.tm_hour, parts.tm_min, parts.tm_sec);
            return std::string(buffer);
        }

        std::string url_encode(const std::string& value)
        {
            static const char* hex = "0123456789ABCDEF";
            std::string out;
            out.reserve(value.size() * 3);
            for (unsigned char c : value)
            {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
                {
                    out.push_back(static_cast<char>(c));
                }
                else
                {
                    out.push_back('%');
                    out.push_back(hex[c >> 4]);
                    out.push_back(hex[c & 0x0F]);
                }
            }
            return out;
        }

        std::string url_decode(const std::string& value)
        {
            std::string out;
            out.reserve(value.size());
            for (std::size_t i = 0; i < value.size(); ++i)
            {
                char c = value[i];
                if (c == '%' && i + 2 < value.size())
                {
                    auto hex_value = [](char h) -> int {
                        if (h >= '0' && h <= '9')
                            return h - '0';
                        if (h >= 'a' && h <= 'f')
                            return h - 'a' + 10;
                        if (h >= 'A' && h <= 'F')
                            return h - 'A' + 10;
                        return -1;
                    };
                    int hi = hex_value(value[i + 1]);
                    int lo = hex_value(value[i + 2]);
                    if (hi >= 0 && lo >= 0)
                    {
                        out.push_back(static_cast<char>((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                out.push_back(c == '+' ? ' ' : c);
            }
            return out;
        }

        void read_parameters(lua_State* L, int index, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (!lua_istable(L, index))
            {
                return;
            }
            lua_getfield(L, index, "parameters");
            if (lua_istable(L, -1))
            {
                int table = lua_gettop(L);
                lua_pushnil(L);
                while (lua_next(L, table) != 0)
                {
                    if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING)
                    {
                        std::size_t key_len = 0;
                        std::size_t value_len = 0;
                        const char* key = lua_tolstring(L, -2, &key_len);
                        const char* value = lua_tolstring(L, -1, &value_len);
                        out.emplace_back(std::string(key, key_len), std::string(value, value_len));
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }

        std::string apply_parameters(std::string url, const std::vector<std::pair<std::string, std::string>>& parameters)
        {
            if (parameters.empty())
            {
                return url;
            }

            std::string fragment;
            auto hash = url.find('#');
            if (hash != std::string::npos)
            {
                fragment = url.substr(hash);
                url.erase(hash);
            }

            std::string query;
            auto question = url.find('?');
            if (question != std::string::npos)
            {
                query = url.substr(question + 1);
                url.erase(question);
            }

            struct Entry
            {
                std::string raw;
                std::string key;
            };

            std::vector<Entry> entries;
            std::size_t start = 0;
            while (start <= query.size())
            {
                auto amp = query.find('&', start);
                std::string piece = query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
                if (!piece.empty())
                {
                    auto equal = piece.find('=');
                    std::string key = equal == std::string::npos ? piece : piece.substr(0, equal);
                    entries.push_back({ piece, url_decode(key) });
                }
                if (amp == std::string::npos)
                {
                    break;
                }
                start = amp + 1;
            }

            for (const auto& parameter : parameters)
            {
                std::string key = url_decode(parameter.first);
                for (auto it = entries.begin(); it != entries.end();)
                {
                    if (it->key == key)
                    {
                        it = entries.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
                entries.push_back({ url_encode(parameter.first) + "=" + url_encode(parameter.second), key });
            }

            std::string merged;
            for (const auto& entry : entries)
            {
                if (!merged.empty())
                {
                    merged.push_back('&');
                }
                merged += entry.raw;
            }

            if (!merged.empty())
            {
                url.push_back('?');
                url += merged;
            }

            url += fragment;
            return url;
        }

        void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        void push_headers(lua_State* L, const std::vector<std::pair<std::string, std::string>>& headers)
        {
            lua_createtable(L, 0, static_cast<int>(headers.size()));
            for (const auto& entry : headers)
            {
                push_string(L, entry.second);
                lua_setfield(L, -2, entry.first.c_str());
            }
        }

        void call_ref(lua_State* L, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (ref == LUA_NOREF || ref == LUA_REFNIL)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            int nargs = push_args ? push_args(L) : 0;
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        void invoke_aux_self(lua_State* L, const std::shared_ptr<AuxHandle>& h, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (h->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || h->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!push_self_reference(L, h->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            int nargs = 1 + (push_args ? push_args(L) : 0);
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        template<typename T> void push_state_userdata(lua_State* L, const std::shared_ptr<T>& state, const char* metatable, bool weak = true)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(StateBox<T>), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(StateBox<T>));
#endif
            new (memory) StateBox<T>{ state };
            lua_getfield(L, LUA_REGISTRYINDEX, metatable);
            lua_setmetatable(L, -2);
            state->self_ref = register_self_reference(L, -1, weak);
        }

        template<typename T> int state_gc(lua_State* L)
        {
            StateBox<T>* box = static_cast<StateBox<T>*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<T> state = box->state;
                if (state && !state->closed.exchange(true))
                {
                    state->stop_transport();
                    state->release_refs(L);
                    if (auto rt = state->runtime.lock())
                    {
                        rt->remove_aux_handle(state->id, L);
                    }
                }
                box->~StateBox<T>();
            }
            return 0;
        }

        using UrlParts = ParsedHttpUrl;

        bool parse_url_parts(const std::string& url, UrlParts& out)
        {
            return parse_http_url(url, out);
        }

        void timeout_parts(long ms, time_t& sec, time_t& usec)
        {
            if (ms < 0)
            {
                ms = 0;
            }
            sec = static_cast<time_t>(ms / 1000);
            usec = static_cast<time_t>((ms % 1000) * 1000);
        }

        // ------------------------------------------------------------------
        // HTTP client
        // ------------------------------------------------------------------

        struct HttpCompletion
        {
            enum class kind
            {
                none,
                response,
                error
            };

            kind type = kind::none;
            bool resumed = false;
            int status = 0;
            std::string reason;
            std::string body;
            std::string url;
            std::vector<std::pair<std::string, std::string>> headers;
            std::string http_version;
            std::string error_code;
            std::string error_message;
        };

        struct HttpRequestState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;

            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::string method;
            std::string url;
            std::string body;
            std::vector<std::pair<std::string, std::string>> headers;
            long timeout_ms = k_default_timeout_ms;
            bool follow_redirects = false;
            bool safe_redirects = true;
            long max_redirects = 10;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;

            std::mutex completion_mutex;
            HttpCompletion completion;

            void stop_transport() override
            {
                if (http_client)
                {
                    http_client->cancel(id);
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, on_response_ref);
                unref_ref(L, on_error_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        void push_completion_response(lua_State* L, const HttpResponseEvent& completion)
        {
            lua_createtable(L, 0, 5);
            lua_pushinteger(L, static_cast<lua_Integer>(completion.status));
            lua_setfield(L, -2, "status");
            push_string(L, completion.reason);
            lua_setfield(L, -2, "reason");
            push_string(L, completion.url);
            lua_setfield(L, -2, "url");
            push_string(L, completion.body);
            lua_setfield(L, -2, "body");
            push_string(L, completion.http_version);
            lua_setfield(L, -2, "http_version");
            push_headers(L, completion.headers);
            lua_setfield(L, -2, "headers");
        }

        void push_completion_response(lua_State* L, const HttpCompletion& completion)
        {
            lua_createtable(L, 0, 5);
            lua_pushinteger(L, static_cast<lua_Integer>(completion.status));
            lua_setfield(L, -2, "status");
            push_string(L, completion.reason);
            lua_setfield(L, -2, "reason");
            push_string(L, completion.url);
            lua_setfield(L, -2, "url");
            push_string(L, completion.body);
            lua_setfield(L, -2, "body");
            push_string(L, completion.http_version);
            lua_setfield(L, -2, "http_version");
            push_headers(L, completion.headers);
            lua_setfield(L, -2, "headers");
        }

        void push_completion_error(lua_State* L, const HttpResponseEvent& completion)
        {
            push_error_table(L, completion.error_code.c_str(), completion.error_message);
        }

        void push_completion_error(lua_State* L, const HttpCompletion& completion)
        {
            push_error_table(L, completion.error_code.c_str(), completion.error_message);
        }

        bool finish_http_request(lua_State* L, const std::shared_ptr<HttpRequestState>& state)
        {
            if (state->closed.exchange(true))
            {
                return false;
            }
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            return true;
        }

        void dispatch_http_completion(lua_State* L, const std::shared_ptr<HttpRequestState>& state, const HttpResponseEvent& completion)
        {
            if (state->closed.load())
            {
                return;
            }

            if (completion.ok)
            {
                if (state->on_response_ref != LUA_NOREF && state->on_response_ref != LUA_REFNIL)
                {
                    call_ref(L, state->on_response_ref, [&](lua_State* L) {
                        push_completion_response(L, completion);
                        return 1;
                    });
                }
            }
            else if (state->on_error_ref != LUA_NOREF && state->on_error_ref != LUA_REFNIL)
            {
                call_ref(L, state->on_error_ref, [&](lua_State* L) {
                    push_completion_error(L, completion);
                    return 1;
                });
            }
            else
            {
                call_ref(L, state->on_response_ref, [&](lua_State* L) {
                    lua_pushnil(L);
                    push_completion_error(L, completion);
                    return 2;
                });
            }

            finish_http_request(L, state);
        }

        bool HttpRequestState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            if (auto completion = std::get_if<HttpResponseEvent>(&payload))
            {
                dispatch_http_completion(L, std::static_pointer_cast<HttpRequestState>(self), *completion);
                return true;
            }
            return false;
        }

        bool submit_http_request(const std::shared_ptr<HttpRequestState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }

            auto post_error = [&](const char* code, const char* message) {
                {
                    std::lock_guard<std::mutex> lock(state->completion_mutex);
                    state->completion.type = HttpCompletion::kind::error;
                    state->completion.error_code = code;
                    state->completion.error_message = message;
                }
                HttpResponseEvent event;
                event.target = make_event_target(*state);
                event.ok = false;
                event.error_code = code;
                event.error_message = message;
                rt->post_completion_event(make_stabilized_event(std::move(event)));
                return true;
            };

            UrlParts parts;
            if (!parse_url_parts(state->url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                return post_error("invalid_argument", "invalid url");
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                return post_error("tls_unavailable", "https requires a build with TLS support");
            }
#endif

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = state->method;
            transfer->options.url = state->url;
            transfer->options.body = state->body;
            transfer->options.headers = state->headers;
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = state->follow_redirects;
            transfer->options.safe_redirects = state->safe_redirects;
            transfer->options.max_redirects = state->max_redirects;
            transfer->options.verify_tls = state->verify_tls;
            transfer->options.max_response_bytes = state->max_response_bytes;
            transfer->options.http_version = state->http_version;
            transfer->options.proxy = state->proxy;
            transfer->options.ca_pem = state->ca_pem;
            transfer->on_complete = [state, rt](HttpResult result) {
                HttpCompletion completion;
                if (result.ok)
                {
                    completion.type = HttpCompletion::kind::response;
                    completion.status = result.status;
                    completion.reason = std::move(result.reason);
                    completion.body = std::move(result.body);
                    completion.url = state->url;
                    completion.headers = std::move(result.headers);
                    completion.http_version = std::move(result.http_version);
                }
                else
                {
                    completion.type = HttpCompletion::kind::error;
                    completion.error_code = std::move(result.error_code);
                    completion.error_message = std::move(result.error_message);
                }
                {
                    std::lock_guard<std::mutex> lock(state->completion_mutex);
                    state->completion = std::move(completion);
                }
                HttpResponseEvent event;
                event.target = make_event_target(*state);
                {
                    const HttpCompletion& stored = state->completion;
                    event.ok = stored.type == HttpCompletion::kind::response;
                    event.status = stored.status;
                    event.reason = stored.reason;
                    event.body = stored.body;
                    event.url = stored.url;
                    event.http_version = stored.http_version;
                    event.headers = stored.headers;
                    event.error_code = stored.error_code;
                    event.error_message = stored.error_message;
                }
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            };
            return state->http_client->submit(transfer);
        }

        int http_request_set_handler(lua_State* L, int HttpRequestState::* slot)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int ref = lua_capture_optional_handler(L, 2);
            unref_ref(L, state.get()->*slot);
            state.get()->*slot = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.http.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.resumed)
                {
                    return 0;
                }
                state->completion.resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            lua_call(L, 1, 0);
            return 0;
        }

        int http_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.http.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.resumed)
                {
                    return 0;
                }
                state->completion.resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushnil(L);
            lua_pushvalue(L, 1);
            lua_call(L, 2, 0);
            return 0;
        }

        int http_request_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.http.request"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &http_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &http_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            HttpCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.type != HttpCompletion::kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.type == HttpCompletion::kind::response;
                    completion = state->completion;
                }
            }

            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    push_completion_response(L, completion);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_completion_error(L, completion);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int http_request_await(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
            bool completed = false;
            bool is_response = false;
            bool closed = false;
            HttpCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.type != HttpCompletion::kind::none)
                {
                    state->completion.resumed = true;
                    completed = true;
                    is_response = state->completion.type == HttpCompletion::kind::response;
                    completion = state->completion;
                }
                else if (state->closed.load())
                {
                    closed = true;
                }
            }

            if (closed)
            {
                lua_pushnil(L);
                push_error_table(L, "closed", "request is closed");
                return 2;
            }
            if (completed)
            {
                finish_http_request(L, state);
                if (is_response)
                {
                    push_completion_response(L, completion);
                    return 1;
                }
                lua_pushnil(L);
                push_completion_error(L, completion);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &http_request_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int http_request_close(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
            bool closed = finish_http_request(L, state);
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int http_request_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return http_request_set_handler(L, &HttpRequestState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return http_request_set_handler(L, &HttpRequestState::on_error_ref); };
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "cancel") == 0)
                {
                    fn = &http_request_close;
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &http_request_await;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        struct HttpStreamState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;

            int callback_ref = LUA_NOREF;

            std::string method;
            std::string url;
            std::string body;
            std::vector<std::pair<std::string, std::string>> headers;
            long timeout_ms = k_default_timeout_ms;
            bool follow_redirects = false;
            bool safe_redirects = true;
            long max_redirects = 10;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;

            void stop_transport() override
            {
                if (http_client)
                {
                    http_client->cancel(id);
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, callback_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        bool finish_http_stream(lua_State* L, const std::shared_ptr<HttpStreamState>& state)
        {
            if (state->closed.exchange(true))
            {
                return false;
            }
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            return true;
        }

        void push_stream_update(
            lua_State* L, int status, const std::string& reason, const std::string& body, bool done,
            const std::vector<std::pair<std::string, std::string>>* headers, const std::string& url, const std::string& http_version)
        {
            lua_createtable(L, 0, 7);
            lua_pushinteger(L, static_cast<lua_Integer>(status));
            lua_setfield(L, -2, "status");
            push_string(L, reason);
            lua_setfield(L, -2, "reason");
            push_string(L, body);
            lua_setfield(L, -2, "body");
            lua_pushboolean(L, done ? 1 : 0);
            lua_setfield(L, -2, "done");
            push_string(L, url);
            lua_setfield(L, -2, "url");
            push_string(L, http_version);
            lua_setfield(L, -2, "http_version");
            if (headers != nullptr)
            {
                push_headers(L, *headers);
            }
            else
            {
                lua_createtable(L, 0, 0);
            }
            lua_setfield(L, -2, "headers");
        }

        bool invoke_stream_chunk(lua_State* L, const std::shared_ptr<HttpStreamState>& state, const std::string& chunk)
        {
            if (state->closed.load() || state->callback_ref == LUA_NOREF || state->callback_ref == LUA_REFNIL)
            {
                return false;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, state->callback_ref);
            push_stream_update(L, 100, std::string(), chunk, false, nullptr, state->url, std::string());
            bool cancel = false;
            if (lua_pcall(L, 1, 1, 0) != 0)
            {
                std::string message = lua_error_message(L, -1);
                lua_pop(L, 1);
                report_callback_error(L, "stream", message);
            }
            else if (lua_isboolean(L, -1) && lua_toboolean(L, -1) == 0)
            {
                cancel = true;
            }
            lua_settop(L, top);
            return cancel;
        }

        void invoke_stream_final(
            lua_State* L, const std::shared_ptr<HttpStreamState>& state, int status, const std::string& reason,
            const std::vector<std::pair<std::string, std::string>>& headers, const std::string& http_version)
        {
            if (!state->closed.load() && state->callback_ref != LUA_NOREF && state->callback_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, state->callback_ref);
                push_stream_update(L, status, reason, std::string(), true, &headers, state->url, http_version);
                pcall_callback(L, 1, 0, "stream");
                lua_settop(L, top);
            }
            finish_http_stream(L, state);
        }

        bool HttpStreamState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            auto* event = std::get_if<StreamChunkEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<HttpStreamState> stream = std::static_pointer_cast<HttpStreamState>(self);
            if (!event->done)
            {
                bool cancel = invoke_stream_chunk(L, stream, event->chunk);
                if (stream->closed.load())
                {
                    return true;
                }
                if (cancel)
                {
                    finish_http_stream(L, stream);
                }
                else if (stream->http_client)
                {
                    stream->http_client->resume(stream->id);
                }
                return true;
            }
            invoke_stream_final(L, stream, event->status, event->reason, event->headers, event->http_version);
            return true;
        }

        bool submit_http_stream(const std::shared_ptr<HttpStreamState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = state->method;
            transfer->options.url = state->url;
            transfer->options.body = state->body;
            transfer->options.headers = state->headers;
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = state->follow_redirects;
            transfer->options.safe_redirects = state->safe_redirects;
            transfer->options.max_redirects = state->max_redirects;
            transfer->options.verify_tls = state->verify_tls;
            transfer->options.max_response_bytes = state->max_response_bytes;
            transfer->options.http_version = state->http_version;
            transfer->options.proxy = state->proxy;
            transfer->options.ca_pem = state->ca_pem;
            transfer->on_body = [state, rt](const char* data, std::size_t length) -> HttpBodyAction {
                if (state->closed.load())
                {
                    return HttpBodyAction::abort;
                }
                if (length == 0)
                {
                    return HttpBodyAction::proceed;
                }
                StreamChunkEvent event;
                event.target = make_event_target(*state);
                event.chunk.assign(data, length);
                bool posted = rt->post_event(make_stabilized_event(std::move(event)));
                if (!posted)
                {
                    return HttpBodyAction::abort;
                }
                return HttpBodyAction::pause;
            };
            transfer->on_complete = [state, rt](HttpResult result) {
                if (state->closed.load())
                {
                    return;
                }
                StreamChunkEvent event;
                event.target = make_event_target(*state);
                event.done = true;
                if (result.ok)
                {
                    event.status = result.status;
                    event.reason = std::move(result.reason);
                    event.headers = std::move(result.headers);
                    event.http_version = std::move(result.http_version);
                }
                else
                {
                    event.status = 0;
                    event.reason = result.error_message.empty() ? result.error_code : result.error_message;
                    event.http_version = std::move(result.http_version);
                }
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            return state->http_client->submit(transfer);
        }

        int http_stream_close(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpStreamState>*>(luaL_checkudata(L, 1, "selenite.http.stream"))->state;
            bool closed = finish_http_stream(L, state);
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int http_stream_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "close") == 0 || std::strcmp(key, "cancel") == 0)
                {
                    fn = &http_stream_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpStreamState>*>(luaL_checkudata(L, 1, "selenite.http.stream"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        // ------------------------------------------------------------------
        // HTTP server
        // ------------------------------------------------------------------

        struct RouterEntry
        {
            std::string method;
            std::string path;
            std::vector<int> specificity;
            std::vector<int> middleware_refs;
            std::vector<int> error_middleware_refs;
            int ref = LUA_NOREF;
        };

        struct MiddlewareEntry
        {
            std::string prefix;
            int ref = LUA_NOREF;
        };

        struct HttpRouterRouteEntry
        {
            std::string method;
            std::string path;
            std::vector<int> middleware_refs;
            int ref = LUA_NOREF;
        };

        struct HttpRouterState
        {
            std::vector<HttpRouterRouteEntry> routes;
            std::vector<MiddlewareEntry> middlewares;
            std::vector<MiddlewareEntry> error_middlewares;
        };

        struct HttpRouterBox
        {
            HttpRouterState state;
        };

        struct WsRouteEntry
        {
            std::string path;
            std::vector<int> specificity;
            int on_handshake_ref = LUA_NOREF;
            long handshake_timeout_ms = k_default_ws_handshake_ms;
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
        };

        struct WsHandlerRefs
        {
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
        };

        struct WsSocketState;

        struct WsChildList
        {
            std::mutex mutex;
            std::vector<std::weak_ptr<WsSocketState>> items;

            void add(const std::shared_ptr<WsSocketState>& socket);
            void close_transports();
            void close_all(lua_State* L, const std::shared_ptr<Runtime>& rt);
        };

        struct HttpServerState : AuxHandle
        {
            std::shared_ptr<HttpServer> server;
            std::atomic<bool> closing{ false };
            std::vector<RouterEntry> routes;
            std::vector<MiddlewareEntry> middlewares;
            std::vector<MiddlewareEntry> error_middlewares;
            std::mutex ws_routes_mutex;
            std::vector<WsRouteEntry> ws_routes;
            int on_request_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int bound_port = 0;
            std::size_t io_workers = 1;
            std::string host;
            HttpServerTunables tunables;
            std::shared_ptr<WsChildList> children;

            void stop_transport() override
            {
                closing.store(true);
                if (children)
                {
                    children->close_transports();
                }
                if (server)
                {
                    server->stop();
                    server.reset();
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, on_request_ref);
                unref_ref(L, on_error_ref);
                for (auto& entry : routes)
                {
                    for (auto& middleware_ref : entry.middleware_refs)
                    {
                        unref_ref(L, middleware_ref);
                    }
                    for (auto& middleware_ref : entry.error_middleware_refs)
                    {
                        unref_ref(L, middleware_ref);
                    }
                    unref_ref(L, entry.ref);
                }
                routes.clear();
                for (auto& entry : middlewares)
                {
                    unref_ref(L, entry.ref);
                }
                middlewares.clear();
                for (auto& entry : error_middlewares)
                {
                    unref_ref(L, entry.ref);
                }
                error_middlewares.clear();
                {
                    std::lock_guard<std::mutex> lock(ws_routes_mutex);
                    for (auto& entry : ws_routes)
                    {
                        unref_ref(L, entry.on_handshake_ref);
                        unref_ref(L, entry.on_open_ref);
                        unref_ref(L, entry.on_message_ref);
                        unref_ref(L, entry.on_close_ref);
                        unref_ref(L, entry.on_error_ref);
                    }
                    ws_routes.clear();
                }
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        std::size_t http_response_max_response_bytes(const std::shared_ptr<HttpResponse>& response)
        {
            if (!response)
            {
                return 0;
            }
            if (auto state = response->server_state.lock())
            {
                return state->tunables.max_response_bytes;
            }
            return response->max_response_bytes;
        }

        bool http_response_expose_errors(const std::shared_ptr<HttpResponse>& response)
        {
            if (!response)
            {
                return false;
            }
            if (auto state = response->server_state.lock())
            {
                return state->tunables.expose_errors;
            }
            return response->expose_errors;
        }

        bool apply_http_server_config(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, int options_index, HttpOptionMode mode, std::string& error)
        {
            if (!state || !state->server || state->closed.load() || state->closing.load())
            {
                error = "closed";
                return false;
            }
            HttpServerTunablesPatch patch;
            const HttpServerTunables current = state->server->config();
            if (!parse_http_tunables(L, options_index, mode, current, patch, error))
            {
                return false;
            }
            if (!state->server->configure(patch, error))
            {
                if (error.empty())
                {
                    error = "closed";
                }
                return false;
            }
            state->tunables = state->server->config();
            return true;
        }

        void push_http_server_config_table(lua_State* L, const HttpServerTunables& tunables)
        {
            lua_createtable(L, 0, 24);
            auto set_integer = [](lua_State* state, const char* name, std::size_t value) {
                lua_pushinteger(state, static_cast<lua_Integer>(value));
                lua_setfield(state, -2, name);
            };
            auto set_long = [](lua_State* state, const char* name, long value) {
                lua_pushinteger(state, static_cast<lua_Integer>(value));
                lua_setfield(state, -2, name);
            };
            auto set_bool = [](lua_State* state, const char* name, bool value) {
                lua_pushboolean(state, value ? 1 : 0);
                lua_setfield(state, -2, name);
            };
            set_integer(L, "max_body_bytes", tunables.max_body_bytes);
            set_integer(L, "max_response_bytes", tunables.max_response_bytes);
            set_integer(L, "max_header_bytes", tunables.max_header_bytes);
            set_integer(L, "max_headers", tunables.max_headers);
            set_integer(L, "max_header_name_bytes", tunables.max_header_name_bytes);
            set_integer(L, "max_header_value_bytes", tunables.max_header_value_bytes);
            set_integer(L, "max_url_bytes", tunables.max_url_bytes);
            set_integer(L, "max_header_list_size", tunables.max_header_list_size);
            set_integer(L, "max_concurrent_streams", tunables.max_concurrent_streams);
            set_integer(L, "stream_buffer_bytes", tunables.stream_buffer_bytes);
            set_integer(L, "max_connections", tunables.max_connections);
            set_long(L, "header_timeout_ms", tunables.header_timeout_ms);
            set_long(L, "body_timeout_ms", tunables.body_timeout_ms);
            set_long(L, "idle_timeout_ms", tunables.idle_timeout_ms);
            set_long(L, "keep_alive_timeout_ms", tunables.keep_alive_timeout_ms);
            set_long(L, "handler_timeout_ms", tunables.handler_timeout_ms);
            set_long(L, "write_timeout_ms", tunables.write_timeout_ms);
            set_long(L, "shutdown_timeout_ms", tunables.shutdown_timeout_ms);
            set_bool(L, "compression", tunables.compression);
            set_integer(L, "compression_min_bytes", tunables.compression_min_bytes);
            set_bool(L, "expose_errors", tunables.expose_errors);
            set_integer(L, "send_queue_capacity", tunables.send_queue_capacity);
        }

        struct WsServerState : AuxHandle
        {
            std::shared_ptr<HttpServer> server;
            std::atomic<bool> closing{ false };
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int bound_port = 0;
            std::size_t io_workers = 1;
            std::string host;
            std::string subprotocols;
            long max_body_bytes = k_default_body_bytes;
            std::size_t send_queue_capacity = k_default_ws_send_queue;
            std::shared_ptr<WsChildList> children;

            void stop_transport() override
            {
                closing.store(true);
                if (children)
                {
                    children->close_transports();
                }
                if (server)
                {
                    server->stop();
                    server.reset();
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, on_open_ref);
                unref_ref(L, on_message_ref);
                unref_ref(L, on_close_ref);
                unref_ref(L, on_error_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        void parse_query_string(const std::string& query, std::vector<std::pair<std::string, std::string>>& out)
        {
            std::size_t start = 0;
            while (start <= query.size())
            {
                std::size_t amp = query.find('&', start);
                std::string piece = query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
                if (!piece.empty())
                {
                    std::size_t equal = piece.find('=');
                    std::string key = equal == std::string::npos ? piece : piece.substr(0, equal);
                    std::string value = equal == std::string::npos ? std::string() : piece.substr(equal + 1);
                    key = url_decode(key);
                    value = url_decode(value);
                    if (!key.empty())
                    {
                        out.emplace_back(std::move(key), std::move(value));
                    }
                }
                if (amp == std::string::npos)
                {
                    break;
                }
                start = amp + 1;
            }
        }

        int push_body_helper_error(lua_State* L, const char* code, const std::string& message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 2);
            lua_pushstring(L, code);
            lua_setfield(L, -2, "code");
            push_string(L, message);
            lua_setfield(L, -2, "message");
            return 2;
        }

        bool read_http_request_body(lua_State* L, std::string& out)
        {
            if (!lua_istable(L, 1))
            {
                return false;
            }
            lua_getfield(L, 1, "body");
            bool ok = false;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                out.assign(value != nullptr ? value : "", value != nullptr ? length : 0);
                ok = true;
            }
            lua_pop(L, 1);
            return ok;
        }

        std::string read_http_request_header(lua_State* L, const char* lower_name)
        {
            std::string result;
            if (!lua_istable(L, 1))
            {
                return result;
            }
            lua_getfield(L, 1, "headers");
            if (lua_istable(L, -1))
            {
                int headers = lua_gettop(L);
                lua_pushnil(L);
                while (lua_next(L, headers) != 0)
                {
                    if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING)
                    {
                        std::size_t key_length = 0;
                        std::size_t value_length = 0;
                        const char* key = lua_tolstring(L, -2, &key_length);
                        const char* value = lua_tolstring(L, -1, &value_length);
                        if (ascii_lower(std::string(key != nullptr ? key : "", key != nullptr ? key_length : 0)) == lower_name)
                        {
                            result.assign(value != nullptr ? value : "", value != nullptr ? value_length : 0);
                        }
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
            return result;
        }

        bool read_body_helper_limit(lua_State* L, int options_index, long long server_cap, std::size_t& limit, std::string& error)
        {
            long long value = server_cap > 0 ? server_cap : static_cast<long long>(k_default_body_bytes);
            if (options_index > 0 && !lua_isnoneornil(L, options_index))
            {
                if (!lua_istable(L, options_index))
                {
                    error = "options must be a table";
                    return false;
                }
                lua_getfield(L, options_index, "limit");
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TNUMBER)
                    {
                        lua_pop(L, 1);
                        error = "limit must be a number";
                        return false;
                    }
                    double number = static_cast<double>(lua_tonumber(L, -1));
                    if (!std::isfinite(number) || number < 0.0 || number != std::floor(number) || number > 9007199254740992.0)
                    {
                        lua_pop(L, 1);
                        error = "limit must be a non-negative integer";
                        return false;
                    }
                    value = static_cast<long long>(number);
                    if (server_cap > 0 && value > server_cap)
                    {
                        lua_pop(L, 1);
                        error = "limit exceeds server max_body_bytes";
                        return false;
                    }
                }
                lua_pop(L, 1);
            }
            limit = static_cast<std::size_t>(value);
            return true;
        }

        bool read_strict_content_type(lua_State* L, int options_index, bool& strict, std::string& error)
        {
            strict = true;
            if (options_index > 0 && lua_istable(L, options_index))
            {
                lua_getfield(L, options_index, "strict_content_type");
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TBOOLEAN)
                    {
                        lua_pop(L, 1);
                        error = "strict_content_type must be a boolean";
                        return false;
                    }
                    strict = lua_toboolean(L, -1) != 0;
                }
                lua_pop(L, 1);
            }
            return true;
        }

        bool read_json_max_input(lua_State* L, int options_index, bool& present, std::size_t& value, std::string& error)
        {
            present = false;
            if (options_index <= 0 || !lua_istable(L, options_index))
            {
                return true;
            }
            lua_getfield(L, options_index, "max_input_bytes");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TNUMBER)
                {
                    lua_pop(L, 1);
                    error = "max_input_bytes must be a number";
                    return false;
                }
                double number = static_cast<double>(lua_tonumber(L, -1));
                if (!std::isfinite(number) || number < 1.0 || number != std::floor(number) || number > 9007199254740992.0)
                {
                    lua_pop(L, 1);
                    error = "max_input_bytes must be positive";
                    return false;
                }
                present = true;
                value = static_cast<std::size_t>(number);
            }
            lua_pop(L, 1);
            return true;
        }

        bool content_type_is_json(const std::string& value)
        {
            const std::size_t semicolon = value.find(';');
            std::string media = value.substr(0, semicolon == std::string::npos ? std::string::npos : semicolon);
            std::size_t begin = 0;
            std::size_t end = media.size();
            while (begin < end && (media[begin] == ' ' || media[begin] == '\t'))
            {
                ++begin;
            }
            while (end > begin && (media[end - 1] == ' ' || media[end - 1] == '\t'))
            {
                --end;
            }
            return ascii_lower(media.substr(begin, end - begin)) == "application/json";
        }

        void push_json_decoder_options(lua_State* L, int options_index)
        {
            lua_createtable(L, 0, 4);
            if (options_index <= 0 || !lua_istable(L, options_index))
            {
                return;
            }
            const int target = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, options_index) != 0)
            {
                bool skip = false;
                if (lua_type(L, -2) == LUA_TSTRING)
                {
                    std::size_t key_length = 0;
                    const char* key_data = lua_tolstring(L, -2, &key_length);
                    std::string key(key_data != nullptr ? key_data : "", key_data != nullptr ? key_length : 0);
                    if (key == "limit" || key == "strict_content_type")
                    {
                        skip = true;
                    }
                }
                if (!skip)
                {
                    lua_pushvalue(L, -2);
                    lua_pushvalue(L, -2);
                    lua_settable(L, target);
                }
                lua_pop(L, 1);
            }
        }

        long long http_request_server_cap(lua_State* L)
        {
            return static_cast<long long>(lua_tointeger(L, lua_upvalueindex(1)));
        }

        int http_request_json(lua_State* L)
        {
            std::string body;
            if (!read_http_request_body(L, body))
            {
                return push_body_helper_error(L, "invalid_argument", "request body must be a string");
            }
            const long long server_cap = http_request_server_cap(L);
            const bool has_options = lua_gettop(L) >= 2 && !lua_isnoneornil(L, 2);
            const int options_index = has_options ? 2 : 0;
            std::size_t limit = 0;
            std::string option_error;
            if (!read_body_helper_limit(L, options_index, server_cap, limit, option_error))
            {
                return push_body_helper_error(L, "invalid_argument", option_error);
            }
            bool strict = true;
            if (!read_strict_content_type(L, options_index, strict, option_error))
            {
                return push_body_helper_error(L, "invalid_argument", option_error);
            }
            bool has_max_input = false;
            std::size_t max_input = 0;
            if (!read_json_max_input(L, options_index, has_max_input, max_input, option_error))
            {
                return push_body_helper_error(L, "invalid_argument", option_error);
            }
            std::size_t effective_limit = limit;
            if (has_max_input && max_input < effective_limit)
            {
                effective_limit = max_input;
            }
            if (body.size() > effective_limit)
            {
                return push_body_helper_error(L, "too_large", "request body exceeds limit (" + std::to_string(effective_limit) + " bytes)");
            }
            if (strict)
            {
                const std::string content_type = read_http_request_header(L, "content-type");
                if (content_type.empty() || !content_type_is_json(content_type))
                {
                    return push_body_helper_error(L, "invalid_content_type", "request content type must be application/json");
                }
            }
            if (body.empty())
            {
                return push_body_helper_error(L, "invalid_json", "request body is empty");
            }
            push_json_decoder_options(L, options_index);
            const int options_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_settop(L, 0);
            push_string(L, body);
            lua_rawgeti(L, LUA_REGISTRYINDEX, options_ref);
            const int results = json_decode(L);
            luaL_unref(L, LUA_REGISTRYINDEX, options_ref);
            if (results == 1)
            {
                return 1;
            }
            std::string code;
            std::string message;
            const int top = lua_gettop(L);
            if (lua_istable(L, top))
            {
                lua_getfield(L, top, "code");
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, -1, &length);
                    code.assign(value != nullptr ? value : "", value != nullptr ? length : 0);
                }
                lua_pop(L, 1);
                lua_getfield(L, top, "message");
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, -1, &length);
                    message.assign(value != nullptr ? value : "", value != nullptr ? length : 0);
                }
                lua_pop(L, 1);
            }
            lua_settop(L, 0);
            if (code == "invalid_argument")
            {
                return push_body_helper_error(L, "invalid_argument", message.empty() ? "invalid json options" : message);
            }
            return push_body_helper_error(L, "invalid_json", message.empty() ? "invalid json" : message);
        }

        int form_hex_value(unsigned char value)
        {
            if (value >= '0' && value <= '9')
            {
                return value - '0';
            }
            if (value >= 'a' && value <= 'f')
            {
                return value - 'a' + 10;
            }
            if (value >= 'A' && value <= 'F')
            {
                return value - 'A' + 10;
            }
            return -1;
        }

        bool form_url_decode(const std::string& input, std::string& out, std::string& error)
        {
            out.clear();
            out.reserve(input.size());
            for (std::size_t i = 0; i < input.size(); ++i)
            {
                const unsigned char value = static_cast<unsigned char>(input[i]);
                if (value == '+')
                {
                    out.push_back(' ');
                    continue;
                }
                if (value == '%')
                {
                    if (i + 2 >= input.size())
                    {
                        error = "malformed percent escape in form body";
                        return false;
                    }
                    const int high = form_hex_value(static_cast<unsigned char>(input[i + 1]));
                    const int low = form_hex_value(static_cast<unsigned char>(input[i + 2]));
                    if (high < 0 || low < 0)
                    {
                        error = "malformed percent escape in form body";
                        return false;
                    }
                    out.push_back(static_cast<char>((high << 4) | low));
                    i += 2;
                    continue;
                }
                out.push_back(static_cast<char>(value));
            }
            return true;
        }

        int http_request_form(lua_State* L)
        {
            std::string body;
            if (!read_http_request_body(L, body))
            {
                return push_body_helper_error(L, "invalid_argument", "request body must be a string");
            }
            const long long server_cap = http_request_server_cap(L);
            const bool has_options = lua_gettop(L) >= 2 && !lua_isnoneornil(L, 2);
            const int options_index = has_options ? 2 : 0;
            std::size_t limit = 0;
            std::string option_error;
            if (!read_body_helper_limit(L, options_index, server_cap, limit, option_error))
            {
                return push_body_helper_error(L, "invalid_argument", option_error);
            }
            if (body.size() > limit)
            {
                return push_body_helper_error(L, "too_large", "request body exceeds limit (" + std::to_string(limit) + " bytes)");
            }
            lua_settop(L, 0);
            lua_createtable(L, 0, 0);
            const int table = lua_gettop(L);
            std::size_t start = 0;
            while (start <= body.size())
            {
                const std::size_t amp = body.find('&', start);
                const std::size_t end = amp == std::string::npos ? body.size() : amp;
                if (end > start)
                {
                    std::size_t equal = body.find('=', start);
                    if (equal == std::string::npos || equal > end)
                    {
                        equal = end;
                    }
                    const std::string raw_key = body.substr(start, equal - start);
                    const std::string raw_value = equal < end ? body.substr(equal + 1, end - equal - 1) : std::string();
                    std::string key;
                    std::string value;
                    std::string decode_error;
                    if (!form_url_decode(raw_key, key, decode_error) || !form_url_decode(raw_value, value, decode_error))
                    {
                        lua_settop(L, 0);
                        return push_body_helper_error(L, "invalid_form", decode_error);
                    }
                    push_string(L, key);
                    push_string(L, value);
                    lua_settable(L, table);
                }
                if (amp == std::string::npos)
                {
                    break;
                }
                start = amp + 1;
            }
            return 1;
        }

        void push_http_request_table(lua_State* L, const HttpRequestData& data, long max_body_bytes)
        {
            lua_createtable(L, 0, 13);
            push_string(L, data.method);
            lua_setfield(L, -2, "method");
            push_string(L, data.path);
            lua_setfield(L, -2, "path");
            push_string(L, data.body);
            lua_setfield(L, -2, "body");
            if (!data.content_encoding.empty())
            {
                push_string(L, data.content_encoding);
                lua_setfield(L, -2, "content_encoding");
            }
            push_string(L, data.version);
            lua_setfield(L, -2, "http_version");
            push_headers(L, data.headers);
            lua_setfield(L, -2, "headers");

            lua_createtable(L, 0, static_cast<int>(data.query.size()));
            for (const auto& entry : data.query)
            {
                push_string(L, entry.second);
                lua_setfield(L, -2, entry.first.c_str());
            }
            lua_setfield(L, -2, "query");

            lua_createtable(L, 0, static_cast<int>(data.path_params.size()));
            for (const auto& entry : data.path_params)
            {
                push_string(L, entry.second);
                lua_setfield(L, -2, entry.first.c_str());
            }
            lua_setfield(L, -2, "params");

            lua_createtable(L, 0, static_cast<int>(data.cookies.size()));
            for (const auto& entry : data.cookies)
            {
                push_string(L, entry.second);
                lua_setfield(L, -2, entry.first.c_str());
            }
            lua_setfield(L, -2, "cookies");

            lua_createtable(L, 0, 2);
            push_string(L, data.remote_addr);
            lua_setfield(L, -2, "host");
            lua_pushinteger(L, static_cast<lua_Integer>(data.remote_port));
            lua_setfield(L, -2, "port");
            lua_setfield(L, -2, "peer");

            lua_createtable(L, 0, 0);
            lua_setfield(L, -2, "state");

            lua_pushboolean(L, data.secure ? 1 : 0);
            lua_setfield(L, -2, "secure");

            lua_pushinteger(L, static_cast<lua_Integer>(max_body_bytes));
            lua_pushcclosure(L, &http_request_json, 1);
            lua_setfield(L, -2, "json");
            lua_pushinteger(L, static_cast<lua_Integer>(max_body_bytes));
            lua_pushcclosure(L, &http_request_form, 1);
            lua_setfield(L, -2, "form");
        }

        void fill_http_request_data(const HttpRequest& request, HttpRequestData& data)
        {
            data.method = request.method;
            data.path = request.path;
            data.body = request.body;
            data.content_encoding = request.content_encoding;
            data.version = request.http_version;
            data.remote_addr = request.remote_addr;
            data.remote_port = request.remote_port;
            data.secure = request.secure;
            for (const auto& entry : request.headers)
            {
                data.headers.emplace_back(entry.first, entry.second);
                if (ascii_lower(entry.first) == "cookie")
                {
                    parse_cookie_header(entry.second, data.cookies);
                }
            }
            parse_query_string(request.query, data.query);
        }

        std::vector<std::string> split_header_list(const std::string& value)
        {
            std::vector<std::string> items;
            std::size_t start = 0;
            while (start <= value.size())
            {
                std::size_t comma = value.find(',', start);
                items.push_back(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            return items;
        }

        std::string select_subprotocol(const std::string& supported, const std::string& offered_header)
        {
            return ws_select_subprotocol(supported, offered_header);
        }

        struct PathParamMatch
        {
            bool matched = false;
            std::vector<std::pair<std::string, std::string>> params;
        };

        std::vector<std::string> split_path_segments(const std::string& path)
        {
            std::vector<std::string> segments;
            std::size_t start = (!path.empty() && path.front() == '/') ? 1 : 0;
            while (true)
            {
                std::size_t slash = path.find('/', start);
                if (slash == std::string::npos)
                {
                    segments.push_back(path.substr(start));
                    break;
                }
                segments.push_back(path.substr(start, slash - start));
                start = slash + 1;
            }
            return segments;
        }

        PathParamMatch match_route_path(const std::string& pattern, const std::string& path)
        {
            PathParamMatch result;
            std::vector<std::string> pattern_segments = split_path_segments(pattern);
            std::vector<std::string> path_segments = split_path_segments(path);

            std::size_t index = 0;
            for (; index < pattern_segments.size(); ++index)
            {
                const std::string& segment = pattern_segments[index];
                if (segment == "*" && index + 1 == pattern_segments.size())
                {
                    std::string rest;
                    for (std::size_t tail = index; tail < path_segments.size(); ++tail)
                    {
                        if (tail > index)
                        {
                            rest.push_back('/');
                        }
                        rest += path_segments[tail];
                    }
                    result.params.emplace_back("rest", std::move(rest));
                    result.matched = true;
                    return result;
                }
                if (index >= path_segments.size())
                {
                    return result;
                }
                if (segment.size() > 1 && segment.front() == ':')
                {
                    result.params.emplace_back(segment.substr(1), path_segments[index]);
                    continue;
                }
                if (segment != path_segments[index])
                {
                    return result;
                }
            }

            if (index != path_segments.size())
            {
                return result;
            }
            result.matched = true;
            return result;
        }

        bool route_method_match(const std::string& route, const std::string& method)
        {
            return route == "*" || route == method;
        }

        std::vector<int> route_specificity(const std::string& pattern)
        {
            std::vector<int> specificity;
            for (const std::string& segment : split_path_segments(pattern))
            {
                if (segment == "*")
                {
                    specificity.push_back(1);
                }
                else if (segment.size() > 1 && segment.front() == ':')
                {
                    specificity.push_back(2);
                }
                else
                {
                    specificity.push_back(3);
                }
            }
            return specificity;
        }

        bool route_more_specific(const std::vector<int>& candidate, const std::vector<int>& current)
        {
            const std::size_t count = std::max(candidate.size(), current.size());
            for (std::size_t index = 0; index < count; ++index)
            {
                const int candidate_rank = index < candidate.size() ? candidate[index] : 2;
                const int current_rank = index < current.size() ? current[index] : 2;
                if (candidate_rank != current_rank)
                {
                    return candidate_rank > current_rank;
                }
            }
            return false;
        }

        std::string normalize_http_path_prefix(const std::string& prefix)
        {
            if (prefix.empty())
            {
                return std::string();
            }
            std::string normalized;
            normalized.reserve(prefix.size() + 1);
            bool last_slash = false;
            for (char c : prefix)
            {
                if (c == '/')
                {
                    if (!last_slash)
                    {
                        normalized.push_back(c);
                    }
                    last_slash = true;
                }
                else
                {
                    normalized.push_back(c);
                    last_slash = false;
                }
            }
            if (normalized.empty())
            {
                return std::string();
            }
            if (normalized.front() != '/')
            {
                normalized.insert(normalized.begin(), '/');
            }
            while (normalized.size() > 1 && normalized.back() == '/')
            {
                normalized.pop_back();
            }
            return normalized;
        }

        std::string join_http_path(const std::string& prefix, const std::string& path)
        {
            std::string left = normalize_http_path_prefix(prefix);
            if (left == "/")
            {
                left.clear();
            }
            std::string right = normalize_http_path_prefix(path);
            if (left.empty())
            {
                return right.empty() ? std::string("/") : right;
            }
            if (right.empty())
            {
                return left;
            }
            if (right == "/")
            {
                return left + "/";
            }
            return left + right;
        }

        bool path_matches_prefix(const std::string& path, const std::string& prefix)
        {
            if (prefix.empty() || prefix == "/")
            {
                return true;
            }
            if (path.size() < prefix.size())
            {
                return false;
            }
            if (path.compare(0, prefix.size(), prefix) != 0)
            {
                return false;
            }
            return path.size() == prefix.size() || path[prefix.size()] == '/';
        }

        struct WsSocketState : AuxHandle
        {
            std::mutex mutex;
            std::shared_ptr<WsConnection> connection;
            std::shared_ptr<WsClient> connector;
            bool is_server = false;
            std::string protocol;
            std::size_t outbound_capacity = k_default_ws_send_queue;
            std::size_t max_message = 0;
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            std::atomic<bool> refs_released{ false };

            void stop_transport() override
            {
                std::shared_ptr<WsConnection> conn;
                std::shared_ptr<WsClient> client;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    conn = connection;
                    connection.reset();
                    client = connector;
                    connector.reset();
                }
                if (client)
                {
                    client->cancel();
                }
                if (conn)
                {
                    conn->close();
                }
            }

            void release_refs(lua_State* L) override
            {
                if (refs_released.exchange(true))
                {
                    return;
                }
                unref_self_reference(L, self_ref);
                unref_ref(L, on_open_ref);
                unref_ref(L, on_message_ref);
                unref_ref(L, on_close_ref);
                unref_ref(L, on_error_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        void WsChildList::add(const std::shared_ptr<WsSocketState>& socket)
        {
            std::lock_guard<std::mutex> lock(mutex);
            items.erase(
                std::remove_if(items.begin(), items.end(), [](const std::weak_ptr<WsSocketState>& item) { return item.expired(); }), items.end());
            items.push_back(socket);
        }

        void WsChildList::close_transports()
        {
            std::vector<std::shared_ptr<WsSocketState>> live;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& item : items)
                {
                    if (auto socket = item.lock())
                    {
                        live.push_back(std::move(socket));
                    }
                }
            }
            for (auto& socket : live)
            {
                socket->closed.store(true);
                socket->stop_transport();
                if (auto rt = socket->runtime.lock())
                {
                    rt->remove_aux_handle(socket->id);
                }
            }
        }

        void WsChildList::close_all(lua_State* L, const std::shared_ptr<Runtime>& rt)
        {
            std::vector<std::shared_ptr<WsSocketState>> live;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& item : items)
                {
                    if (auto socket = item.lock())
                    {
                        live.push_back(std::move(socket));
                    }
                }
                items.clear();
            }
            for (auto& socket : live)
            {
                socket->closed.store(true);
                socket->stop_transport();
                socket->release_refs(L);
                if (rt)
                {
                    rt->remove_aux_handle(socket->id, L);
                }
            }
        }

        int copy_lua_handler(lua_State* L, int source)
        {
            if (source == LUA_NOREF || source == LUA_REFNIL)
            {
                return LUA_NOREF;
            }
            lua_rawgeti(L, LUA_REGISTRYINDEX, source);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return LUA_NOREF;
            }
            return luaL_ref(L, LUA_REGISTRYINDEX);
        }

        bool WsSocketState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<WsSocketState> socket = std::static_pointer_cast<WsSocketState>(self);
            if (std::holds_alternative<WebSocketOpenEvent>(payload))
            {
                if (socket->is_server && socket->self_ref == LUA_NOREF)
                {
                    push_state_userdata(L, socket, "selenite.ws.socket", false);
                }
                invoke_aux_self(L, socket, socket->on_open_ref, nullptr);
                return true;
            }
            if (auto* message = std::get_if<WebSocketMessageEvent>(&payload))
            {
                invoke_aux_self(L, socket, socket->on_message_ref, [&](lua_State* L) {
                    push_string(L, message->payload);
                    lua_pushboolean(L, message->binary ? 1 : 0);
                    return 2;
                });
                return true;
            }
            if (auto* error = std::get_if<WebSocketErrorEvent>(&payload))
            {
                invoke_aux_self(L, socket, socket->on_error_ref, [&](lua_State* L) {
                    push_error_table(L, error->code.c_str(), error->message);
                    return 1;
                });
                return true;
            }
            if (std::holds_alternative<WebSocketCloseEvent>(payload))
            {
                {
                    std::lock_guard<std::mutex> lock(socket->mutex);
                    socket->connection.reset();
                }
                invoke_aux_self(L, socket, socket->on_close_ref, nullptr);
                socket->closed.store(true);
                socket->release_refs(L);
                if (auto locked = socket->runtime.lock())
                {
                    locked->remove_aux_handle(socket->id, L);
                }
                return true;
            }
            return false;
        }

        WsCallbacks make_ws_callbacks(const std::shared_ptr<WsSocketState>& socket)
        {
            WsCallbacks callbacks;
            std::weak_ptr<WsSocketState> weak_socket = socket;
            callbacks.on_open = [weak_socket]() {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load())
                {
                    return;
                }
                WebSocketOpenEvent event;
                event.target = make_event_target(*socket);
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_message = [weak_socket](std::string payload, bool binary) {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load())
                {
                    return;
                }
                WebSocketMessageEvent event;
                event.target = make_event_target(*socket);
                event.payload = std::move(payload);
                event.binary = binary;
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_error = [weak_socket](const std::string& code, const std::string& message) {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load())
                {
                    return;
                }
                WebSocketErrorEvent event;
                event.target = make_event_target(*socket);
                event.code = code;
                event.message = message;
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_close = [weak_socket]() {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load())
                {
                    return;
                }
                WebSocketCloseEvent event;
                event.target = make_event_target(*socket);
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            return callbacks;
        }

        std::shared_ptr<WsSocketState> make_server_ws_socket(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const WsHandlerRefs& refs, std::size_t send_queue_capacity, std::size_t max_message,
            const std::string& protocol, const std::shared_ptr<WsChildList>& children)
        {
            auto socket = std::make_shared<WsSocketState>();
            socket->id = rt->next_id.fetch_add(1);
            socket->runtime = rt;
            socket->is_server = true;
            socket->outbound_capacity = send_queue_capacity;
            socket->max_message = max_message;
            socket->protocol = protocol;
            socket->on_open_ref = copy_lua_handler(L, refs.on_open_ref);
            socket->on_message_ref = copy_lua_handler(L, refs.on_message_ref);
            socket->on_close_ref = copy_lua_handler(L, refs.on_close_ref);
            socket->on_error_ref = copy_lua_handler(L, refs.on_error_ref);
            rt->add_aux_handle(socket);
            if (children)
            {
                children->add(socket);
            }
            return socket;
        }

        void start_server_ws_connection(
            const std::shared_ptr<Runtime>& rt, const std::shared_ptr<WsSocketState>& socket, const std::shared_ptr<SocketStream>& stream,
            const std::string& protocol, std::string initial_data)
        {
            WsCallbacks callbacks = make_ws_callbacks(socket);
            auto connection = std::make_shared<WsConnection>(stream, false, socket->max_message, socket->outbound_capacity, std::move(callbacks));
            {
                std::lock_guard<std::mutex> lock(socket->mutex);
                socket->protocol = protocol;
                socket->connection = connection;
            }
            connection->start(protocol, std::move(initial_data));
        }

        bool validate_ws_upgrade_request(const HttpRequest& request, int& reject_status, std::string& reject_body)
        {
            if (request.method != "GET")
            {
                reject_status = 405;
                reject_body = "method not allowed";
                return false;
            }
            if (request.http_version != "1.1")
            {
                reject_status = 400;
                reject_body = "websocket requires http/1.1";
                return false;
            }
            if (!ws_header_has_token(request.header("connection"), "upgrade"))
            {
                reject_status = 400;
                reject_body = "missing connection upgrade";
                return false;
            }
            auto upgrade_tokens = split_header_list(request.header("upgrade"));
            bool valid_upgrade = false;
            for (const auto& token : upgrade_tokens)
            {
                if (ascii_lower(trim_ows(token)) == "websocket")
                {
                    valid_upgrade = true;
                    break;
                }
            }
            if (!valid_upgrade || upgrade_tokens.size() != 1)
            {
                reject_status = 400;
                reject_body = "invalid upgrade header";
                return false;
            }
            std::size_t version_count = 0;
            std::size_t key_count = 0;
            for (const auto& entry : request.headers)
            {
                if (ascii_lower(entry.first) == "sec-websocket-version")
                {
                    ++version_count;
                }
                else if (ascii_lower(entry.first) == "sec-websocket-key")
                {
                    ++key_count;
                }
            }
            if (version_count != 1)
            {
                reject_status = 426;
                reject_body = "invalid websocket version header count";
                return false;
            }
            if (key_count != 1)
            {
                reject_status = 400;
                reject_body = "invalid websocket key header count";
                return false;
            }
            std::string version = trim_ows(request.header("sec-websocket-version"));
            if (version != "13")
            {
                reject_status = 426;
                reject_body = "unsupported websocket version";
                return false;
            }
            std::string key = trim_ows(request.header("sec-websocket-key"));
            if (key.empty() || key.size() != 24 || key.back() != '=')
            {
                reject_status = 400;
                reject_body = "invalid websocket key";
                return false;
            }
            return true;
        }

        bool upgrade_exchange_to_ws(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<HttpExchange>& exchange,
            const std::shared_ptr<WsSocketState>& socket, const std::string& protocol)
        {
            std::string accept = ws_accept_key(trim_ows(exchange->request().header("sec-websocket-key")));
            HttpHeaderList headers;
            headers.emplace_back("Sec-WebSocket-Accept", accept);
            bool started = exchange->upgrade_websocket(
                protocol, headers, [rt, socket, protocol](std::shared_ptr<SocketStream> stream, std::string initial_data) {
                    start_server_ws_connection(rt, socket, stream, protocol, std::move(initial_data));
                });
            if (!started)
            {
                socket->closed.store(true);
                socket->release_refs(L);
                rt->remove_aux_handle(socket->id, L);
                return false;
            }
            return true;
        }

        bool ws_accept_and_upgrade(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<HttpExchange>& exchange, const WsHandlerRefs& refs,
            std::size_t send_queue_capacity, std::size_t max_message, const std::string& supported_subprotocols,
            const std::shared_ptr<WsChildList>& children)
        {
            int reject_status = 400;
            std::string reject_body;
            if (!validate_ws_upgrade_request(exchange->request(), reject_status, reject_body))
            {
                exchange->send(reject_status, {}, reject_body);
                return true;
            }
            std::string selected = select_subprotocol(supported_subprotocols, exchange->request().header("sec-websocket-protocol"));
            auto socket = make_server_ws_socket(L, rt, refs, send_queue_capacity, max_message, selected, children);
            return upgrade_exchange_to_ws(L, rt, exchange, socket, selected);
        }

        struct HandshakeFlow : std::enable_shared_from_this<HandshakeFlow>, EventTargetBase
        {
            std::weak_ptr<Runtime> rt;
            std::shared_ptr<HttpExchange> exchange;
            HttpRequestData request;
            WsHandlerRefs handlers;
            std::size_t send_queue_capacity = k_default_ws_send_queue;
            std::size_t max_message = 0;
            std::shared_ptr<WsChildList> children;
            std::mutex mutex;
            bool done = false;
            bool accepted = false;
            int status = 401;
            std::string body;
            std::shared_ptr<asio::steady_timer> timer;

            void cancel_timer_async()
            {
                std::shared_ptr<Runtime> locked_rt = rt.lock();
                auto self = weak_from_this().lock();
                if (!locked_rt || !self)
                {
                    if (timer)
                    {
                        timer->cancel();
                        timer.reset();
                    }
                    return;
                }
                asio::post(locked_rt->io, [self]() {
                    if (self->timer)
                    {
                        self->timer->cancel();
                        self->timer.reset();
                    }
                });
            }

            void cancel_from_transport()
            {
                closed.store(true);
                if (auto locked_rt = rt.lock())
                {
                    if (auto self = weak_from_this().lock())
                    {
                        locked_rt->retire_event_target(self);
                    }
                }
                cancel_timer_async();
            }

            bool settle(bool allow, int code, std::string text)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (done)
                    {
                        return false;
                    }
                    done = true;
                    accepted = allow;
                    status = code;
                    body = std::move(text);
                }
                if (auto locked_rt = rt.lock())
                {
                    if (auto self = weak_from_this().lock())
                    {
                        locked_rt->retire_event_target(self);
                    }
                }
                cancel_timer_async();
                return true;
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override
            {
                if (closed.load())
                {
                    return true;
                }
                if (std::holds_alternative<WsHandshakeTimeoutEvent>(payload))
                {
                    timeout();
                    return true;
                }
                return false;
            }

            bool is_settled()
            {
                std::lock_guard<std::mutex> lock(mutex);
                return done;
            }

            void accept(lua_State* L)
            {
                if (!settle(true, 101, std::string()))
                {
                    return;
                }
                if (auto locked = rt.lock())
                {
                    ws_accept_and_upgrade(L, locked, exchange, handlers, send_queue_capacity, max_message, std::string(), children);
                }
            }

            void reject(int code, std::string text)
            {
                if (!settle(false, code, std::move(text)))
                {
                    return;
                }
                exchange->send(status, {}, body);
            }

            void timeout()
            {
                reject(408, "handshake timeout");
            }
        };

        struct HandshakeBox
        {
            std::shared_ptr<HandshakeFlow> flow;
        };

        int ws_handshake_accept(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(luaL_checkudata(L, 1, "selenite.ws.handshake"));
            if (box->flow)
            {
                box->flow->accept(L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_handshake_reject(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(luaL_checkudata(L, 1, "selenite.ws.handshake"));
            int status = 401;
            if (lua_type(L, 2) == LUA_TNUMBER)
            {
                status = static_cast<int>(lua_tointeger(L, 2));
                if (status < 100 || status > 599)
                {
                    status = 401;
                }
            }
            std::string body;
            if (lua_type(L, 3) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* text = lua_tolstring(L, 3, &len);
                body.assign(text, len);
            }
            if (box->flow)
            {
                box->flow->reject(status, std::move(body));
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_handshake_index(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(luaL_checkudata(L, 1, "selenite.ws.handshake"));
            const char* key = lua_tolstring(L, 2, nullptr);
            if (key != nullptr && box->flow)
            {
                if (std::strcmp(key, "request") == 0)
                {
                    push_http_request_table(L, box->flow->request, k_default_body_bytes);
                    return 1;
                }
                if (std::strcmp(key, "accept") == 0)
                {
                    lua_pushcclosure(L, &ws_handshake_accept, 0);
                    return 1;
                }
                if (std::strcmp(key, "reject") == 0)
                {
                    lua_pushcclosure(L, &ws_handshake_reject, 0);
                    return 1;
                }
                if (std::strcmp(key, "settled") == 0)
                {
                    lua_pushboolean(L, box->flow->is_settled() ? 1 : 0);
                    return 1;
                }
            }
            lua_pushnil(L);
            return 1;
        }

        int ws_handshake_gc(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HandshakeBox();
            }
            return 0;
        }

        void push_ws_handshake_userdata(lua_State* L, const std::shared_ptr<HandshakeFlow>& flow)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(HandshakeBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(HandshakeBox));
#endif
            new (memory) HandshakeBox{ flow };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.ws.handshake");
            lua_setmetatable(L, -2);
        }

        int http_response_index(lua_State* L);

        void push_http_response_userdata(lua_State* L, const std::shared_ptr<HttpResponse>& response)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(HttpResponseBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(HttpResponseBox));
#endif
            new (memory) HttpResponseBox{ response };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.response");
            lua_setmetatable(L, -2);
        }

        int http_response_gc(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->response)
                {
                    finish_http_drain_waiter(L, box->response->drain_waiter, false);
                }
                box->~HttpResponseBox();
            }
            return 0;
        }

        int http_response_status(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            lua_Integer status = luaL_checkinteger(L, 2);
            if (status < 100 || status > 599)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            box->response->status = static_cast<int>(status);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_header(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t name_len = 0;
            std::size_t value_len = 0;
            const char* name = luaL_checklstring(L, 2, &name_len);
            const char* value = luaL_checklstring(L, 3, &value_len);
            std::string header_name(name, name_len);
            std::string header_value(value, value_len);
            if (!valid_host_name(header_name) || !valid_field_value(header_value))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            box->response->headers.emplace_back(std::move(header_name), std::move(header_value));
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_headers(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TTABLE);
            lua_pushnil(L);
            while (lua_next(L, 2) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t name_len = 0;
                std::size_t value_len = 0;
                const char* name = lua_tolstring(L, -2, &name_len);
                const char* value = lua_tolstring(L, -1, &value_len);
                std::string header_name(name != nullptr ? name : "", name != nullptr ? name_len : 0);
                std::string header_value(value != nullptr ? value : "", value != nullptr ? value_len : 0);
                lua_pop(L, 1);
                if (!valid_host_name(header_name) || !valid_field_value(header_value))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                set_or_replace_header(box->response->headers, header_name, header_value);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        bool finalize_http_response(lua_State* L, const std::shared_ptr<HttpResponse>& response)
        {
            if (!response)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return false;
            }
            if (!response->exchange || response->exchange->is_closed() || response->exchange->is_finished())
            {
                response->finished = true;
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return false;
            }
            response->finished = true;
            response->started = true;
            if (response->defer_send)
            {
                response->deferred = true;
                return true;
            }
            int status = response->status;
            if (status < 100 || status > 599)
            {
                status = 200;
            }
            if (!response->exchange->send(status, response->headers, response->body))
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return false;
            }
            return true;
        }

        int http_response_send(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t len = 0;
            const char* body = luaL_checklstring(L, 2, &len);
            const std::size_t max_response_bytes = http_response_max_response_bytes(box->response);
            if (max_response_bytes > 0 && len > max_response_bytes)
            {
                box->response->status = 500;
                box->response->body = http_response_expose_errors(box->response) ? "response exceeds max_response_bytes" : "internal server error";
                set_or_replace_header(box->response->headers, "content-type", "text/plain");
                if (!finalize_http_response(L, box->response))
                {
                    return 2;
                }
                lua_pushnil(L);
                lua_pushstring(L, "response_too_large");
                return 2;
            }
            box->response->body.assign(body, len);
            if (!finalize_http_response(L, box->response))
            {
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_json(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::string text;
            std::string error;
            if (!json_encode_value(L, 2, false, true, text, error))
            {
                box->response->status = 500;
                box->response->body = http_response_expose_errors(box->response) ? "json encode error: " + error : "internal server error";
                set_or_replace_header(box->response->headers, "content-type", "text/plain");
                if (!finalize_http_response(L, box->response))
                {
                    return 2;
                }
                lua_pushnil(L);
                lua_pushstring(L, "json_error");
                return 2;
            }
            const std::size_t max_response_bytes = http_response_max_response_bytes(box->response);
            if (max_response_bytes > 0 && text.size() > max_response_bytes)
            {
                box->response->status = 500;
                box->response->body = http_response_expose_errors(box->response) ? "json response exceeds max_response_bytes"
                                                                                 : "internal server error";
                set_or_replace_header(box->response->headers, "content-type", "text/plain");
                if (!finalize_http_response(L, box->response))
                {
                    return 2;
                }
                lua_pushnil(L);
                lua_pushstring(L, "json_too_large");
                return 2;
            }
            set_or_replace_header(box->response->headers, "content-type", "application/json");
            box->response->body = std::move(text);
            if (!finalize_http_response(L, box->response))
            {
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_redirect(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t url_len = 0;
            const char* url = luaL_checklstring(L, 2, &url_len);
            std::string location(url, url_len);
            if (!valid_field_value(location))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            int status = box->response->request_method == "POST" ? 303 : 302;
            if (!lua_isnoneornil(L, 3))
            {
                status = static_cast<int>(luaL_checkinteger(L, 3));
                if (status < 300 || status > 399)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            set_or_replace_header(box->response->headers, "location", location);
            box->response->status = status;
            if (!finalize_http_response(L, box->response))
            {
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        bool build_cookie_header(
            lua_State* L, const std::string& cookie_name, const std::string& cookie_value, int options_index, std::string& header)
        {
            header = cookie_name;
            header += '=';
            header += cookie_value;
            if (lua_isnoneornil(L, options_index))
            {
                return true;
            }
            if (!lua_istable(L, options_index))
            {
                return false;
            }
            std::string path;
            std::string domain;
            if (table_string(L, options_index, "path", path))
            {
                if (!valid_field_value(path) || path.find(';') != std::string::npos)
                {
                    return false;
                }
                header += "; Path=";
                header += path;
            }
            if (table_string(L, options_index, "domain", domain))
            {
                if (!valid_field_value(domain) || domain.find(';') != std::string::npos)
                {
                    return false;
                }
                header += "; Domain=";
                header += domain;
            }
            lua_getfield(L, options_index, "max_age");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TNUMBER)
                {
                    lua_pop(L, 1);
                    return false;
                }
                header += "; Max-Age=";
                header += std::to_string(static_cast<long long>(lua_tointeger(L, -1)));
            }
            lua_pop(L, 1);
            lua_getfield(L, options_index, "expires");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) == LUA_TNUMBER)
                {
                    std::string formatted = http_date_string(static_cast<long long>(lua_tointeger(L, -1)));
                    if (formatted.empty())
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    header += "; Expires=";
                    header += formatted;
                }
                else if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t len = 0;
                    const char* text = lua_tolstring(L, -1, &len);
                    std::string formatted(text != nullptr ? text : "", text != nullptr ? len : 0);
                    if (!valid_field_value(formatted) || formatted.find(';') != std::string::npos)
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    header += "; Expires=";
                    header += formatted;
                }
                else
                {
                    lua_pop(L, 1);
                    return false;
                }
            }
            lua_pop(L, 1);
            auto append_flag = [&](const char* field, const char* suffix) -> bool {
                lua_getfield(L, options_index, field);
                bool ok = true;
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TBOOLEAN)
                    {
                        ok = false;
                    }
                    else if (lua_toboolean(L, -1))
                    {
                        header += suffix;
                    }
                }
                lua_pop(L, 1);
                return ok;
            };
            if (!append_flag("secure", "; Secure") || !append_flag("http_only", "; HttpOnly"))
            {
                return false;
            }
            lua_getfield(L, options_index, "same_site");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    return false;
                }
                std::size_t len = 0;
                const char* text = lua_tolstring(L, -1, &len);
                std::string same_site = ascii_lower(std::string(text != nullptr ? text : "", text != nullptr ? len : 0));
                if (same_site == "strict")
                {
                    header += "; SameSite=Strict";
                }
                else if (same_site == "lax")
                {
                    header += "; SameSite=Lax";
                }
                else if (same_site == "none")
                {
                    header += "; SameSite=None";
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

        int http_response_cookie(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t name_len = 0;
            std::size_t value_len = 0;
            const char* name = luaL_checklstring(L, 2, &name_len);
            const char* value = luaL_checklstring(L, 3, &value_len);
            std::string cookie_name(name, name_len);
            std::string cookie_value(value, value_len);
            if (!valid_host_name(cookie_name) || !valid_cookie_value(cookie_value))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string header;
            if (!build_cookie_header(L, cookie_name, cookie_value, 4, header))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            box->response->headers.emplace_back("set-cookie", std::move(header));
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_write(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            if (!box->response->exchange || box->response->exchange->is_closed())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!box->response->started)
            {
                int status = box->response->status;
                if (status < 100 || status > 599)
                {
                    status = 200;
                }
                if (!box->response->exchange->start_stream(status, box->response->headers))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                box->response->started = true;
            }
            if (!box->response->exchange->write_chunk(std::string(data, len)))
            {
                lua_pushnil(L);
                lua_pushstring(L, box->response->exchange->is_closed() ? "closed" : "queue_full");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int http_response_finish(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::string final_chunk;
            if (!lua_isnoneornil(L, 2))
            {
                std::size_t len = 0;
                const char* data = luaL_checklstring(L, 2, &len);
                final_chunk.assign(data, len);
            }
            if (!box->response->exchange || box->response->exchange->is_closed())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!box->response->started)
            {
                int status = box->response->status;
                if (status < 100 || status > 599)
                {
                    status = 200;
                }
                if (!box->response->exchange->start_stream(status, box->response->headers))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                box->response->started = true;
            }
            box->response->finished = true;
            if (!box->response->exchange->finish_stream(final_chunk))
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int http_response_drain_thunk(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.http.response"));
            if (!box->response || !box->response->exchange)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            if (!lua_isfunction(L, 1))
            {
                return 0;
            }
            lua_pushvalue(L, 1);
            int resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_pop(L, 1);
            finish_http_drain_waiter(L, box->response->drain_waiter, false);
            auto waiter = std::make_shared<HttpDrainWaiter>();
            waiter->runtime = get_runtime(L);
            waiter->resume_ref = resume_ref;
            waiter->response = box->response;
            if (!waiter->runtime.lock() || !waiter->runtime.lock()->add_event_target(waiter))
            {
                luaL_unref(L, LUA_REGISTRYINDEX, resume_ref);
                return 0;
            }
            box->response->drain_waiter = waiter;
            auto exchange = box->response->exchange;
            std::weak_ptr<HttpDrainWaiter> weak_waiter = waiter;
            exchange->set_drain_callback([weak_waiter]() {
                auto locked = weak_waiter.lock();
                if (!locked || locked->closed.load())
                {
                    return;
                }
                auto rt = locked->runtime.lock();
                if (!rt || rt->closed.load())
                {
                    return;
                }
                StreamDrainEvent event;
                event.target = make_event_target(*locked);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            });
            return 0;
        }

        int http_response_drain(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            if (!box->response->exchange || box->response->exchange->is_closed())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (box->response->exchange->is_drain_ready())
            {
                lua_pushboolean(L, 1);
                return 1;
            }
            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &http_response_drain_thunk, 1);
            return lua_yield(L, 1);
        }

        int http_response_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "status") == 0)
                {
                    fn = &http_response_status;
                }
                else if (std::strcmp(key, "header") == 0)
                {
                    fn = &http_response_header;
                }
                else if (std::strcmp(key, "headers") == 0)
                {
                    fn = &http_response_headers;
                }
                else if (std::strcmp(key, "send") == 0)
                {
                    fn = &http_response_send;
                }
                else if (std::strcmp(key, "json") == 0)
                {
                    fn = &http_response_json;
                }
                else if (std::strcmp(key, "redirect") == 0)
                {
                    fn = &http_response_redirect;
                }
                else if (std::strcmp(key, "cookie") == 0)
                {
                    fn = &http_response_cookie;
                }
                else if (std::strcmp(key, "write") == 0)
                {
                    fn = &http_response_write;
                }
                else if (std::strcmp(key, "finish") == 0)
                {
                    fn = &http_response_finish;
                }
                else if (std::strcmp(key, "drain") == 0)
                {
                    fn = &http_response_drain;
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        enum class HttpStageKind
        {
            ServerMiddleware,
            RouteMiddleware,
            Handler,
            ErrorMiddleware
        };

        struct HttpChainState;
        struct HttpStageControl;

        struct HttpStageControl
        {
            std::weak_ptr<HttpChainState> chain;
            HttpStageKind kind = HttpStageKind::Handler;
            bool active = true;
            bool next_called = false;
            bool next_has_error = false;
            int next_error_ref = LUA_NOREF;
        };

        struct HttpChainState : EventTargetBase
        {
            std::shared_ptr<HttpServerState> server;
            std::shared_ptr<Runtime> rt;
            std::shared_ptr<HttpExchange> exchange;
            std::shared_ptr<HttpRequestData> data;
            std::shared_ptr<HttpResponse> response;
            int req_ref = LUA_NOREF;
            int res_ref = LUA_NOREF;
            int error_ref = LUA_NOREF;
            std::string error_text;
            std::string error_source = "http middleware";
            bool error_reported = false;
            bool error_stages_ready = false;
            bool cancelled = false;
            bool refs_released = false;
            std::vector<int> server_stages;
            std::size_t server_stage_index = 0;
            std::vector<int> route_stages;
            std::size_t route_stage_index = 0;
            std::vector<int> route_error_stages;
            std::vector<int> error_stages;
            std::size_t error_stage_index = 0;
            std::vector<int> completion_hooks;
            std::size_t completion_hook_index = 0;
            bool completion_started = false;
            std::weak_ptr<TaskState> active_task;
            std::shared_ptr<HttpStageControl> active_stage;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct HttpChainLinkBox
        {
            std::weak_ptr<HttpChainState> chain;
        };

        int http_chain_link_gc(lua_State* L)
        {
            HttpChainLinkBox* box = static_cast<HttpChainLinkBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HttpChainLinkBox();
            }
            return 0;
        }

        void push_http_chain_link(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(HttpChainLinkBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(HttpChainLinkBox));
#endif
            new (memory) HttpChainLinkBox{ chain };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlink");
            lua_setmetatable(L, -2);
        }

        std::shared_ptr<HttpChainState> read_http_chain_link(lua_State* L, int index)
        {
            if (!lua_istable(L, index))
            {
                return nullptr;
            }
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlinks");
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return nullptr;
            }
            lua_pushvalue(L, index);
            lua_rawget(L, -2);
            HttpChainLinkBox* box = static_cast<HttpChainLinkBox*>(lua_touserdata(L, -1));
            if (box == nullptr)
            {
                lua_pop(L, 2);
                return nullptr;
            }
            std::shared_ptr<HttpChainState> chain = box->chain.lock();
            lua_pop(L, 2);
            return chain;
        }

        struct HttpNextBox
        {
            std::shared_ptr<HttpStageControl> stage;
        };

        int http_next_gc(lua_State* L)
        {
            HttpNextBox* box = static_cast<HttpNextBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->stage)
                {
                    unref_ref(L, box->stage->next_error_ref);
                    box->stage->active = false;
                }
                box->~HttpNextBox();
            }
            return 0;
        }

        int http_stage_next(lua_State* L);

        void push_http_next(lua_State* L, const std::shared_ptr<HttpStageControl>& stage)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(HttpNextBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(HttpNextBox));
#endif
            new (memory) HttpNextBox{ stage };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.next");
            lua_setmetatable(L, -2);
            lua_pushcclosure(L, &http_stage_next, 1);
        }

        int http_stage_next(lua_State* L)
        {
            HttpNextBox* box = static_cast<HttpNextBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            if (box == nullptr || !box->stage || !box->stage->active || box->stage->next_called)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            box->stage->next_called = true;
            if (lua_gettop(L) >= 1 && !lua_isnil(L, 1))
            {
                box->stage->next_has_error = true;
                lua_pushvalue(L, 1);
                box->stage->next_error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        const char* http_stage_source(HttpStageKind kind)
        {
            return kind == HttpStageKind::Handler ? "http handler" : "http middleware";
        }

        void release_http_chain_refs(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->refs_released)
            {
                return;
            }
            chain->refs_released = true;
            if (chain->rt)
            {
                chain->rt->retire_event_target(chain);
            }
            if (chain->response)
            {
                finish_http_drain_waiter(L, chain->response->drain_waiter, false);
            }
            if (chain->req_ref != LUA_NOREF && chain->req_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlinks");
                if (lua_istable(L, -1))
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                    if (lua_istable(L, -1))
                    {
                        lua_pushvalue(L, -1);
                        lua_pushnil(L);
                        lua_settable(L, -4);
                    }
                    lua_pop(L, 1);
                }
                lua_settop(L, top);
            }
            unref_ref(L, chain->req_ref);
            unref_ref(L, chain->res_ref);
            unref_ref(L, chain->error_ref);
            for (auto& ref : chain->server_stages)
            {
                unref_ref(L, ref);
            }
            chain->server_stages.clear();
            for (auto& ref : chain->route_stages)
            {
                unref_ref(L, ref);
            }
            chain->route_stages.clear();
            for (auto& ref : chain->route_error_stages)
            {
                unref_ref(L, ref);
            }
            chain->route_error_stages.clear();
            for (auto& ref : chain->error_stages)
            {
                unref_ref(L, ref);
            }
            chain->error_stages.clear();
            for (auto& ref : chain->completion_hooks)
            {
                unref_ref(L, ref);
            }
            chain->completion_hooks.clear();
            chain->active_stage.reset();
            chain->active_task.reset();
        }

        void cancel_http_chain(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain)
            {
                return;
            }
            chain->cancelled = true;
            if (chain->refs_released)
            {
                return;
            }
            if (auto task = chain->active_task.lock())
            {
                task_cancel(L, task);
            }
            chain->active_task.reset();
            if (chain->active_stage)
            {
                chain->active_stage->active = false;
                unref_ref(L, chain->active_stage->next_error_ref);
            }
            release_http_chain_refs(L, chain);
        }

        bool HttpChainState::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load() || refs_released)
            {
                return true;
            }
            if (std::holds_alternative<HttpChainCancelEvent>(payload))
            {
                cancel_http_chain(L, std::static_pointer_cast<HttpChainState>(self));
                return true;
            }
            return false;
        }

        void flush_deferred_http_response(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            (void)L;
            if (!chain || !chain->response)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (!response.deferred)
            {
                return;
            }
            response.deferred = false;
            if (!response.exchange || response.exchange->is_closed() || response.exchange->is_finished())
            {
                return;
            }
            int status = response.status;
            if (status < 100 || status > 599)
            {
                status = 200;
            }
            response.started = true;
            response.finished = true;
            response.exchange->send(status, response.headers, response.body);
        }

        void http_chain_run_next_hook(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            while (chain->completion_hook_index < chain->completion_hooks.size())
            {
                int ref = chain->completion_hooks[chain->completion_hook_index];
                ++chain->completion_hook_index;
                if (ref == LUA_NOREF || ref == LUA_REFNIL)
                {
                    continue;
                }
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                if (!lua_isfunction(L, -1))
                {
                    lua_settop(L, top);
                    continue;
                }
                auto on_complete = [chain](lua_State* L, lua_State*) {
                    chain->active_task.reset();
                    if (chain->cancelled || chain->refs_released)
                    {
                        return;
                    }
                    http_chain_run_next_hook(L, chain);
                };
                auto on_error = [chain](lua_State* L, const std::string& message, const std::string& traceback) {
                    chain->active_task.reset();
                    if (chain->cancelled || chain->refs_released)
                    {
                        return;
                    }
                    report_callback_error(L, "http session", traceback.empty() ? message : traceback);
                    http_chain_run_next_hook(L, chain);
                };
                auto task = chain->rt->start_task(L, 0, on_complete, on_error);
                chain->active_task = task;
                lua_settop(L, top);
                return;
            }
            flush_deferred_http_response(L, chain);
            release_http_chain_refs(L, chain);
        }

        void http_chain_finish(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            if (chain->completion_started)
            {
                return;
            }
            if (chain->completion_hooks.empty())
            {
                flush_deferred_http_response(L, chain);
                release_http_chain_refs(L, chain);
                return;
            }
            chain->completion_started = true;
            http_chain_run_next_hook(L, chain);
        }

        std::string lua_value_text(lua_State* L, int index)
        {
            int type = lua_type(L, index);
            if (type == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, index, &len);
                return std::string(value != nullptr ? value : "", value != nullptr ? len : 0);
            }
            if (type == LUA_TNUMBER)
            {
                char buffer[64];
                int written = std::snprintf(buffer, sizeof(buffer), "%.14g", static_cast<double>(lua_tonumber(L, index)));
                return std::string(buffer, written > 0 ? static_cast<std::size_t>(written) : 0);
            }
            if (type == LUA_TBOOLEAN)
            {
                return lua_toboolean(L, index) ? std::string("true") : std::string("false");
            }
            if (type == LUA_TNIL)
            {
                return std::string("nil");
            }
            if (type == LUA_TTABLE)
            {
                lua_getfield(L, index, "message");
                std::string text;
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t len = 0;
                    const char* value = lua_tolstring(L, -1, &len);
                    text.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                }
                lua_pop(L, 1);
                if (!text.empty())
                {
                    return text;
                }
                return std::string("error");
            }
            return std::string("error");
        }

        std::string lua_value_text_from_ref(lua_State* L, int ref)
        {
            if (ref == LUA_NOREF || ref == LUA_REFNIL)
            {
                return std::string();
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            std::string text = lua_value_text(L, lua_gettop(L));
            lua_settop(L, top);
            return text;
        }

        void set_http_chain_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain, int& error_ref, const char* source, bool reported)
        {
            unref_ref(L, chain->error_ref);
            chain->error_ref = error_ref;
            error_ref = LUA_NOREF;
            chain->error_text = lua_value_text_from_ref(L, chain->error_ref);
            chain->error_source = source != nullptr ? source : "http middleware";
            chain->error_reported = reported;
        }

        void set_http_chain_text_error(
            lua_State* L, const std::shared_ptr<HttpChainState>& chain, const std::string& message, const char* source, bool reported)
        {
            lua_pushlstring(L, message.data(), message.size());
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            set_http_chain_error(L, chain, ref, source, reported);
        }

        void report_unhandled_chain_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (chain->error_reported)
            {
                return;
            }
            std::string message = chain->error_text.empty() ? std::string("error") : chain->error_text;
            report_callback_error(L, chain->error_source.c_str(), message);
            chain->error_reported = true;
        }

        void http_chain_no_response(lua_State* L, const std::shared_ptr<HttpChainState>& chain, HttpStageKind kind)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                http_chain_finish(L, chain);
                return;
            }
            if (response.started)
            {
                response.finished = true;
                chain->exchange->finish_stream(std::string());
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                http_chain_finish(L, chain);
                return;
            }
            report_callback_error(L, http_stage_source(kind), "handler returned without sending a response");
            response.finished = true;
            chain->exchange->send(500, {}, "internal server error");
            http_chain_finish(L, chain);
        }

        void http_chain_fallback_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            report_unhandled_chain_error(L, chain);
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                http_chain_finish(L, chain);
                return;
            }
            if (response.started || (chain->exchange && chain->exchange->is_started()))
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->abort();
                }
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                http_chain_finish(L, chain);
                return;
            }
            response.finished = true;
            chain->exchange->send(500, {}, http_response_expose_errors(chain->response) ? chain->error_text : std::string("internal server error"));
            http_chain_finish(L, chain);
        }

        void http_chain_run_normal_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index, bool route_phase);
        void http_chain_run_error_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index);
        void http_chain_dispatch_route(lua_State* L, const std::shared_ptr<HttpChainState>& chain);
        void http_chain_enter_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t start_index);

        void http_chain_enter_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t start_index)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                report_unhandled_chain_error(L, chain);
                http_chain_finish(L, chain);
                return;
            }
            if (response.started || (chain->exchange && chain->exchange->is_started()))
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->abort();
                }
                report_unhandled_chain_error(L, chain);
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                report_unhandled_chain_error(L, chain);
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->error_stages_ready)
            {
                chain->error_stages_ready = true;
                for (int ref : chain->route_error_stages)
                {
                    chain->error_stages.push_back(ref);
                }
                chain->route_error_stages.clear();
                if (chain->server)
                {
                    for (const auto& entry : chain->server->error_middlewares)
                    {
                        if (path_matches_prefix(chain->data->path, entry.prefix))
                        {
                            int copied = copy_lua_handler(L, entry.ref);
                            if (copied != LUA_NOREF)
                            {
                                chain->error_stages.push_back(copied);
                            }
                        }
                    }
                }
            }
            if (start_index >= chain->error_stages.size())
            {
                http_chain_fallback_error(L, chain);
                return;
            }
            chain->error_stage_index = start_index;
            http_chain_run_error_stage(L, chain, start_index);
        }

        void http_chain_launch_stage(
            lua_State* L, const std::shared_ptr<HttpChainState>& chain, int stage_ref, HttpStageKind kind, bool error_stage, bool route_phase,
            std::size_t index)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            auto control = std::make_shared<HttpStageControl>();
            control->chain = chain;
            control->kind = kind;
            chain->active_stage = control;
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, stage_ref);
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, top);
                control->active = false;
                chain->active_stage.reset();
                chain->response->finished = true;
                if (chain->exchange)
                {
                    chain->exchange->send(500, {}, "internal server error");
                }
                http_chain_finish(L, chain);
                return;
            }
            if (error_stage)
            {
                if (chain->error_ref != LUA_NOREF && chain->error_ref != LUA_REFNIL)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, chain->error_ref);
                }
                else
                {
                    lua_pushnil(L);
                }
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->res_ref);
                push_http_next(L, control);
            }
            else
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->res_ref);
                push_http_next(L, control);
            }
            int nargs = error_stage ? 4 : 3;
            auto on_complete = [chain, control, kind, error_stage, route_phase, index](lua_State* L, lua_State*) {
                control->active = false;
                chain->active_task.reset();
                if (chain->active_stage == control)
                {
                    chain->active_stage.reset();
                }
                if (chain->cancelled || chain->refs_released)
                {
                    unref_ref(L, control->next_error_ref);
                    return;
                }
                bool next_called = control->next_called;
                bool next_has_error = control->next_has_error;
                int next_error_ref = control->next_error_ref;
                control->next_error_ref = LUA_NOREF;
                HttpResponse& response = *chain->response;
                if (error_stage)
                {
                    if (response.finished)
                    {
                        unref_ref(L, next_error_ref);
                        http_chain_finish(L, chain);
                        return;
                    }
                    if (response.started)
                    {
                        unref_ref(L, next_error_ref);
                        response.finished = true;
                        if (chain->exchange)
                        {
                            chain->exchange->finish_stream(std::string());
                        }
                        http_chain_finish(L, chain);
                        return;
                    }
                    if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
                    {
                        unref_ref(L, next_error_ref);
                        response.finished = true;
                        http_chain_finish(L, chain);
                        return;
                    }
                    if (next_called)
                    {
                        if (next_has_error)
                        {
                            set_http_chain_error(L, chain, next_error_ref, "http middleware", false);
                        }
                        else
                        {
                            unref_ref(L, next_error_ref);
                        }
                        std::size_t next_index = index + 1;
                        if (next_index < chain->error_stages.size())
                        {
                            http_chain_run_error_stage(L, chain, next_index);
                        }
                        else
                        {
                            http_chain_fallback_error(L, chain);
                        }
                        return;
                    }
                    unref_ref(L, next_error_ref);
                    http_chain_fallback_error(L, chain);
                    return;
                }
                if (response.finished)
                {
                    unref_ref(L, next_error_ref);
                    http_chain_finish(L, chain);
                    return;
                }
                if (response.started || (chain->exchange && chain->exchange->is_started()))
                {
                    response.finished = true;
                    if (next_has_error)
                    {
                        set_http_chain_error(L, chain, next_error_ref, http_stage_source(kind), false);
                        report_unhandled_chain_error(L, chain);
                        if (chain->exchange)
                        {
                            chain->exchange->abort();
                        }
                    }
                    else
                    {
                        unref_ref(L, next_error_ref);
                        if (chain->exchange)
                        {
                            chain->exchange->finish_stream(std::string());
                        }
                    }
                    http_chain_finish(L, chain);
                    return;
                }
                if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
                {
                    unref_ref(L, next_error_ref);
                    response.finished = true;
                    http_chain_finish(L, chain);
                    return;
                }
                if (next_has_error)
                {
                    set_http_chain_error(L, chain, next_error_ref, http_stage_source(kind), false);
                    http_chain_enter_error(L, chain, 0);
                    return;
                }
                unref_ref(L, next_error_ref);
                if (next_called)
                {
                    std::size_t next_index = index + 1;
                    if (route_phase)
                    {
                        if (next_index < chain->route_stages.size())
                        {
                            http_chain_run_normal_stage(L, chain, next_index, true);
                        }
                        else
                        {
                            http_chain_no_response(L, chain, kind);
                        }
                    }
                    else
                    {
                        if (next_index < chain->server_stages.size())
                        {
                            http_chain_run_normal_stage(L, chain, next_index, false);
                        }
                        else
                        {
                            http_chain_dispatch_route(L, chain);
                        }
                    }
                    return;
                }
                http_chain_no_response(L, chain, kind);
            };
            auto on_error = [chain, control, kind, error_stage, index](lua_State* L, const std::string& message, const std::string& traceback) {
                control->active = false;
                unref_ref(L, control->next_error_ref);
                chain->active_task.reset();
                if (chain->active_stage == control)
                {
                    chain->active_stage.reset();
                }
                if (chain->cancelled || chain->refs_released)
                {
                    return;
                }
                const char* source = http_stage_source(kind);
                report_callback_error(L, source, traceback.empty() ? message : traceback);
                set_http_chain_text_error(L, chain, message, source, true);
                if (error_stage)
                {
                    http_chain_enter_error(L, chain, index + 1);
                }
                else
                {
                    http_chain_enter_error(L, chain, 0);
                }
            };
            auto task = chain->rt->start_task(L, nargs, on_complete, on_error);
            chain->active_task = task;
            lua_settop(L, top);
            if (chain->exchange && chain->exchange->is_closed())
            {
                cancel_http_chain(L, chain);
            }
        }

        void http_chain_run_normal_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index, bool route_phase)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            const std::vector<int>& refs = route_phase ? chain->route_stages : chain->server_stages;
            if (index >= refs.size())
            {
                if (route_phase)
                {
                    http_chain_no_response(L, chain, HttpStageKind::Handler);
                }
                else
                {
                    http_chain_dispatch_route(L, chain);
                }
                return;
            }
            HttpStageKind kind = route_phase ? (index + 1 == refs.size() ? HttpStageKind::Handler : HttpStageKind::RouteMiddleware)
                                             : HttpStageKind::ServerMiddleware;
            http_chain_launch_stage(L, chain, refs[index], kind, false, route_phase, index);
        }

        void http_chain_run_error_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            if (index >= chain->error_stages.size())
            {
                http_chain_fallback_error(L, chain);
                return;
            }
            chain->error_stage_index = index;
            http_chain_launch_stage(L, chain, chain->error_stages[index], HttpStageKind::ErrorMiddleware, true, false, index);
        }

        void http_chain_dispatch_route(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                http_chain_finish(L, chain);
                return;
            }
            if (response.started)
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->finish_stream(std::string());
                }
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->server)
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->send(404, {}, "not found");
                }
                http_chain_finish(L, chain);
                return;
            }
            const RouterEntry* matched = nullptr;
            PathParamMatch match;
            for (const auto& entry : chain->server->routes)
            {
                if (!route_method_match(entry.method, chain->data->method))
                {
                    continue;
                }
                PathParamMatch candidate = match_route_path(entry.path, chain->data->path);
                if (candidate.matched && (matched == nullptr || route_more_specific(entry.specificity, matched->specificity)))
                {
                    matched = &entry;
                    match = std::move(candidate);
                }
            }
            chain->data->path_params = matched != nullptr ? std::move(match.params) : std::vector<std::pair<std::string, std::string>>();
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
            if (lua_istable(L, -1))
            {
                lua_createtable(L, 0, static_cast<int>(chain->data->path_params.size()));
                for (const auto& entry : chain->data->path_params)
                {
                    push_string(L, entry.second);
                    lua_setfield(L, -2, entry.first.c_str());
                }
                lua_setfield(L, -2, "params");
            }
            lua_settop(L, top);
            if (matched != nullptr)
            {
                for (int middleware_ref : matched->middleware_refs)
                {
                    int copied = copy_lua_handler(L, middleware_ref);
                    if (copied != LUA_NOREF)
                    {
                        chain->route_stages.push_back(copied);
                    }
                }
                for (int middleware_ref : matched->error_middleware_refs)
                {
                    int copied = copy_lua_handler(L, middleware_ref);
                    if (copied != LUA_NOREF)
                    {
                        chain->route_error_stages.push_back(copied);
                    }
                }
                int handler = copy_lua_handler(L, matched->ref);
                if (handler == LUA_NOREF)
                {
                    response.finished = true;
                    if (chain->exchange)
                    {
                        chain->exchange->send(500, {}, "internal server error");
                    }
                    http_chain_finish(L, chain);
                    return;
                }
                chain->route_stages.push_back(handler);
            }
            else if (chain->server->on_request_ref != LUA_NOREF && chain->server->on_request_ref != LUA_REFNIL)
            {
                int handler = copy_lua_handler(L, chain->server->on_request_ref);
                if (handler != LUA_NOREF)
                {
                    chain->route_stages.push_back(handler);
                }
            }
            if (chain->route_stages.empty())
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->send(404, {}, "not found");
                }
                http_chain_finish(L, chain);
                return;
            }
            chain->route_stage_index = 0;
            http_chain_run_normal_stage(L, chain, 0, true);
        }

        HttpRouterState* test_http_router_state(lua_State* L, int index)
        {
            if (lua_type(L, index) != LUA_TUSERDATA)
            {
                return nullptr;
            }
            if (!lua_getmetatable(L, index))
            {
                return nullptr;
            }
            luaL_getmetatable(L, "selenite.http.router");
            bool match = lua_rawequal(L, -1, -2) != 0;
            lua_pop(L, 2);
            if (!match)
            {
                return nullptr;
            }
            HttpRouterBox* box = static_cast<HttpRouterBox*>(lua_touserdata(L, index));
            return box != nullptr ? &box->state : nullptr;
        }

        void release_http_route_entry(lua_State* L, RouterEntry& entry)
        {
            for (int ref : entry.middleware_refs)
            {
                unref_ref(L, ref);
            }
            entry.middleware_refs.clear();
            for (int ref : entry.error_middleware_refs)
            {
                unref_ref(L, ref);
            }
            entry.error_middleware_refs.clear();
            unref_ref(L, entry.ref);
            entry.ref = LUA_NOREF;
        }

        void store_http_route(lua_State* L, const std::shared_ptr<HttpServerState>& state, RouterEntry&& entry)
        {
            for (auto& existing : state->routes)
            {
                if (existing.method == entry.method && existing.path == entry.path)
                {
                    release_http_route_entry(L, existing);
                    existing = std::move(entry);
                    return;
                }
            }
            state->routes.push_back(std::move(entry));
        }

        bool remove_http_route(lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& method, const std::string& path)
        {
            if (!state || state->closed.load())
            {
                return false;
            }
            const std::string route_method = ascii_upper(method);
            for (auto it = state->routes.begin(); it != state->routes.end(); ++it)
            {
                if (it->method == route_method && it->path == path)
                {
                    release_http_route_entry(L, *it);
                    state->routes.erase(it);
                    return true;
                }
            }
            return false;
        }

        void append_copied_handler(lua_State* L, int ref, std::vector<int>& target)
        {
            int copied = copy_lua_handler(L, ref);
            if (copied != LUA_NOREF)
            {
                target.push_back(copied);
            }
        }

        std::string join_http_router_path(const std::string& mount_path, const std::string& route_path)
        {
            std::string base = normalize_http_path_prefix(mount_path);
            if (base == "/")
            {
                base.clear();
            }
            std::string right = normalize_http_path_prefix(route_path);
            if (right.empty() || right == "/")
            {
                return base.empty() ? std::string("/") : base;
            }
            if (base.empty())
            {
                return right;
            }
            return base + right;
        }

        void mount_http_router(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& method, const std::string& path, int first_function,
            int router_index, const HttpRouterState& router)
        {
            if (!state || state->closed.load())
            {
                return;
            }
            const std::string mount_method = ascii_upper(method);
            for (const auto& route : router.routes)
            {
                std::string effective;
                if (mount_method == "*")
                {
                    effective = route.method;
                }
                else if (route.method == "*" || route.method == mount_method)
                {
                    effective = mount_method;
                }
                else
                {
                    continue;
                }
                RouterEntry entry;
                entry.method = std::move(effective);
                entry.path = join_http_router_path(path, route.path);
                entry.specificity = route_specificity(entry.path);
                for (int index = first_function; index < router_index; ++index)
                {
                    lua_pushvalue(L, index);
                    entry.middleware_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
                }
                for (const auto& middleware : router.middlewares)
                {
                    if (path_matches_prefix(route.path, middleware.prefix))
                    {
                        append_copied_handler(L, middleware.ref, entry.middleware_refs);
                    }
                }
                for (const auto& middleware : router.error_middlewares)
                {
                    if (path_matches_prefix(route.path, middleware.prefix))
                    {
                        append_copied_handler(L, middleware.ref, entry.error_middleware_refs);
                    }
                }
                for (int middleware_ref : route.middleware_refs)
                {
                    append_copied_handler(L, middleware_ref, entry.middleware_refs);
                }
                entry.ref = copy_lua_handler(L, route.ref);
                if (entry.ref == LUA_NOREF)
                {
                    release_http_route_entry(L, entry);
                    continue;
                }
                store_http_route(L, state, std::move(entry));
            }
        }

        void register_http_route(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& method, const std::string& path, int first_function)
        {
            int last = lua_gettop(L);
            if (last < first_function)
            {
                luaL_checktype(L, first_function, LUA_TFUNCTION);
                return;
            }
            if (lua_is_removal_sentinel(L, last))
            {
                if (last != first_function)
                {
                    luaL_error(L, "route removal does not accept middleware");
                    return;
                }
                remove_http_route(L, state, method, path);
                return;
            }
            HttpRouterState* router = test_http_router_state(L, last);
            if (router != nullptr)
            {
                for (int index = first_function; index < last; ++index)
                {
                    luaL_checktype(L, index, LUA_TFUNCTION);
                }
                mount_http_router(L, state, method, path, first_function, last, *router);
                return;
            }
            for (int index = first_function; index <= last; ++index)
            {
                luaL_checktype(L, index, LUA_TFUNCTION);
            }
            if (!state || state->closed.load())
            {
                return;
            }
            RouterEntry entry;
            entry.method = ascii_upper(method);
            entry.path = path;
            entry.specificity = route_specificity(path);
            for (int index = first_function; index < last; ++index)
            {
                lua_pushvalue(L, index);
                entry.middleware_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
            }
            lua_pushvalue(L, last);
            entry.ref = luaL_ref(L, LUA_REGISTRYINDEX);
            store_http_route(L, state, std::move(entry));
        }

        void add_http_middleware(lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& prefix, int function_index)
        {
            luaL_checktype(L, function_index, LUA_TFUNCTION);
            if (!state || state->closed.load())
            {
                return;
            }
            int arity = lua_function_arity(L, function_index);
            lua_pushvalue(L, function_index);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            MiddlewareEntry entry;
            entry.prefix = normalize_http_path_prefix(prefix);
            entry.ref = ref;
            if (arity >= 4)
            {
                state->error_middlewares.push_back(std::move(entry));
            }
            else
            {
                state->middlewares.push_back(std::move(entry));
            }
        }

        int http_server_use(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::string prefix;
            int function_index = 2;
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, 2, &len);
                prefix.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                function_index = 3;
            }
            add_http_middleware(L, state, prefix, function_index);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_server_add_route(lua_State* L, const char* method)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 2, &path_len);
            register_http_route(L, state, method, std::string(path != nullptr ? path : "", path_len), 3);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_server_route(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 3, &path_len);
            register_http_route(
                L, state, std::string(method != nullptr ? method : "", method_len), std::string(path != nullptr ? path : "", path_len), 4);
            lua_pushvalue(L, 1);
            return 1;
        }

        struct HttpGroupBox
        {
            std::weak_ptr<HttpServerState> state;
            std::string prefix;
        };

        HttpGroupBox* check_http_group(lua_State* L, int index)
        {
            return static_cast<HttpGroupBox*>(luaL_checkudata(L, index, "selenite.http.group"));
        }

        void push_http_group(lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& prefix)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(HttpGroupBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(HttpGroupBox));
#endif
            new (memory) HttpGroupBox{ state, prefix };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.group");
            lua_setmetatable(L, -2);
        }

        int http_group_gc(lua_State* L)
        {
            HttpGroupBox* box = static_cast<HttpGroupBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HttpGroupBox();
            }
            return 0;
        }

        int http_server_group(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::size_t prefix_len = 0;
            const char* prefix = luaL_checklstring(L, 2, &prefix_len);
            luaL_checktype(L, 3, LUA_TFUNCTION);
            std::string normalized = normalize_http_path_prefix(prefix != nullptr ? std::string(prefix, prefix_len) : std::string());
            lua_pushvalue(L, 3);
            push_http_group(L, state, normalized);
            lua_call(L, 1, 0);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_use(lua_State* L)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::string subprefix;
            int function_index = 2;
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, 2, &len);
                subprefix.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                function_index = 3;
            }
            auto state = box->state.lock();
            if (state)
            {
                std::string prefix = subprefix.empty() ? box->prefix : join_http_path(box->prefix, subprefix);
                add_http_middleware(L, state, prefix, function_index);
            }
            else
            {
                luaL_checktype(L, function_index, LUA_TFUNCTION);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_add_route(lua_State* L, const char* method)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 2, &path_len);
            auto state = box->state.lock();
            std::string joined = join_http_path(box->prefix, std::string(path != nullptr ? path : "", path_len));
            register_http_route(L, state, method, joined, 3);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_route(lua_State* L)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 3, &path_len);
            auto state = box->state.lock();
            std::string joined = join_http_path(box->prefix, std::string(path != nullptr ? path : "", path_len));
            register_http_route(L, state, std::string(method != nullptr ? method : "", method_len), joined, 4);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_group(lua_State* L)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::size_t prefix_len = 0;
            const char* prefix = luaL_checklstring(L, 2, &prefix_len);
            luaL_checktype(L, 3, LUA_TFUNCTION);
            auto state = box->state.lock();
            if (state)
            {
                std::string joined = join_http_path(box->prefix, prefix != nullptr ? std::string(prefix, prefix_len) : std::string());
                lua_pushvalue(L, 3);
                push_http_group(L, state, joined);
                lua_call(L, 1, 0);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "use") == 0)
                {
                    fn = &http_group_use;
                }
                else if (std::strcmp(key, "route") == 0)
                {
                    fn = &http_group_route;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "GET"); };
                }
                else if (std::strcmp(key, "post") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "POST"); };
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "PUT"); };
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "DELETE"); };
                }
                else if (std::strcmp(key, "patch") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "PATCH"); };
                }
                else if (std::strcmp(key, "head") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "HEAD"); };
                }
                else if (std::strcmp(key, "options") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "OPTIONS"); };
                }
                else if (std::strcmp(key, "group") == 0)
                {
                    fn = &http_group_group;
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        int http_router_new(lua_State* L)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(HttpRouterBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(HttpRouterBox));
#endif
            new (memory) HttpRouterBox{};
            luaL_getmetatable(L, "selenite.http.router");
            lua_setmetatable(L, -2);
            return 1;
        }

        int http_router_gc(lua_State* L)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                for (auto& route : box->state.routes)
                {
                    for (int ref : route.middleware_refs)
                    {
                        unref_ref(L, ref);
                    }
                    unref_ref(L, route.ref);
                }
                box->state.routes.clear();
                for (auto& entry : box->state.middlewares)
                {
                    unref_ref(L, entry.ref);
                }
                box->state.middlewares.clear();
                for (auto& entry : box->state.error_middlewares)
                {
                    unref_ref(L, entry.ref);
                }
                box->state.error_middlewares.clear();
                box->~HttpRouterBox();
            }
            return 0;
        }

        int http_router_use(lua_State* L)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(luaL_checkudata(L, 1, "selenite.http.router"));
            std::string prefix;
            int function_index = 2;
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, 2, &len);
                prefix.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                function_index = 3;
            }
            luaL_checktype(L, function_index, LUA_TFUNCTION);
            int arity = lua_function_arity(L, function_index);
            lua_pushvalue(L, function_index);
            MiddlewareEntry entry;
            entry.prefix = normalize_http_path_prefix(prefix);
            entry.ref = luaL_ref(L, LUA_REGISTRYINDEX);
            if (arity >= 4)
            {
                box->state.error_middlewares.push_back(std::move(entry));
            }
            else
            {
                box->state.middlewares.push_back(std::move(entry));
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        void register_http_router_route(lua_State* L, HttpRouterState& state, const std::string& method, const std::string& path, int first_function)
        {
            int last = lua_gettop(L);
            if (last < first_function)
            {
                luaL_checktype(L, first_function, LUA_TFUNCTION);
                return;
            }
            if (lua_is_removal_sentinel(L, last))
            {
                if (last != first_function)
                {
                    luaL_error(L, "route removal does not accept middleware");
                    return;
                }
                const std::string route_method = ascii_upper(method);
                for (auto it = state.routes.begin(); it != state.routes.end(); ++it)
                {
                    if (it->method == route_method && it->path == path)
                    {
                        for (int ref : it->middleware_refs)
                        {
                            unref_ref(L, ref);
                        }
                        unref_ref(L, it->ref);
                        state.routes.erase(it);
                        return;
                    }
                }
                return;
            }
            for (int index = first_function; index <= last; ++index)
            {
                luaL_checktype(L, index, LUA_TFUNCTION);
            }
            HttpRouterRouteEntry entry;
            entry.method = ascii_upper(method);
            entry.path = path;
            for (int index = first_function; index < last; ++index)
            {
                lua_pushvalue(L, index);
                entry.middleware_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
            }
            lua_pushvalue(L, last);
            entry.ref = luaL_ref(L, LUA_REGISTRYINDEX);
            for (auto& existing : state.routes)
            {
                if (existing.method == entry.method && existing.path == entry.path)
                {
                    for (int ref : existing.middleware_refs)
                    {
                        unref_ref(L, ref);
                    }
                    unref_ref(L, existing.ref);
                    existing = std::move(entry);
                    return;
                }
            }
            state.routes.push_back(std::move(entry));
        }

        int http_router_add_route(lua_State* L, const char* method)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(luaL_checkudata(L, 1, "selenite.http.router"));
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 2, &path_len);
            register_http_router_route(L, box->state, method, std::string(path != nullptr ? path : "", path_len), 3);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_router_route(lua_State* L)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(luaL_checkudata(L, 1, "selenite.http.router"));
            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 3, &path_len);
            register_http_router_route(
                L, box->state, std::string(method != nullptr ? method : "", method_len), std::string(path != nullptr ? path : "", path_len), 4);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_router_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "use") == 0)
                {
                    fn = &http_router_use;
                }
                else if (std::strcmp(key, "route") == 0)
                {
                    fn = &http_router_route;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "GET"); };
                }
                else if (std::strcmp(key, "post") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "POST"); };
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "PUT"); };
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "DELETE"); };
                }
                else if (std::strcmp(key, "patch") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "PATCH"); };
                }
                else if (std::strcmp(key, "head") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "HEAD"); };
                }
                else if (std::strcmp(key, "options") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "OPTIONS"); };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        void release_ws_route_entry(lua_State* L, WsRouteEntry& entry)
        {
            unref_ref(L, entry.on_handshake_ref);
            unref_ref(L, entry.on_open_ref);
            unref_ref(L, entry.on_message_ref);
            unref_ref(L, entry.on_close_ref);
            unref_ref(L, entry.on_error_ref);
            entry = WsRouteEntry{};
        }

        int http_server_configure(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            if (state->closed.load() || state->closing.load() || !state->server)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string error;
            if (!apply_http_server_config(L, state, 2, HttpOptionMode::Configure, error))
            {
                lua_pushnil(L);
                push_string(L, error);
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_server_config(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            push_http_server_config_table(L, state->tunables);
            return 1;
        }

        int http_server_close(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->stop_transport();
            if (auto rt = state->runtime.lock())
            {
                if (state->children)
                {
                    state->children->close_all(L, rt);
                }
                rt->remove_aux_handle(state->id, L);
            }
            state->release_refs(L);
            lua_pushboolean(L, 1);
            return 1;
        }

        int http_server_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "use") == 0)
                {
                    fn = &http_server_use;
                }
                else if (std::strcmp(key, "route") == 0)
                {
                    fn = &http_server_route;
                }
                else if (std::strcmp(key, "group") == 0)
                {
                    fn = &http_server_group;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "GET"); };
                }
                else if (std::strcmp(key, "post") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "POST"); };
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "PUT"); };
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "DELETE"); };
                }
                else if (std::strcmp(key, "patch") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "PATCH"); };
                }
                else if (std::strcmp(key, "head") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "HEAD"); };
                }
                else if (std::strcmp(key, "options") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "OPTIONS"); };
                }
                else if (std::strcmp(key, "ws") == 0)
                {
                    fn = [](lua_State* L) -> int {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        std::size_t path_len = 0;
                        const char* path = luaL_checklstring(L, 2, &path_len);
                        std::string route_path(path != nullptr ? path : "", path_len);
                        if (lua_is_removal_sentinel(L, 3))
                        {
                            std::vector<WsRouteEntry> removed;
                            {
                                std::lock_guard<std::mutex> lock(state->ws_routes_mutex);
                                for (auto it = state->ws_routes.begin(); it != state->ws_routes.end();)
                                {
                                    if (it->path == route_path)
                                    {
                                        removed.push_back(std::move(*it));
                                        it = state->ws_routes.erase(it);
                                    }
                                    else
                                    {
                                        ++it;
                                    }
                                }
                            }
                            for (auto& old : removed)
                            {
                                release_ws_route_entry(L, old);
                            }
                            lua_pushvalue(L, 1);
                            return 1;
                        }
                        WsRouteEntry entry;
                        entry.path = route_path;
                        entry.specificity = route_specificity(entry.path);
                        if (lua_istable(L, 3))
                        {
                            entry.on_handshake_ref = take_handler(L, 3, "on_handshake");
                            entry.on_open_ref = take_handler(L, 3, "on_open");
                            entry.on_message_ref = take_handler(L, 3, "on_message");
                            entry.on_close_ref = take_handler(L, 3, "on_close");
                            entry.on_error_ref = take_handler(L, 3, "on_error");
                            long handshake_ms = table_integer(L, 3, "handshake_timeout_ms", k_default_ws_handshake_ms);
                            if (handshake_ms > 0)
                            {
                                entry.handshake_timeout_ms = handshake_ms;
                            }
                        }
                        std::vector<WsRouteEntry> replaced;
                        {
                            std::lock_guard<std::mutex> lock(state->ws_routes_mutex);
                            for (auto it = state->ws_routes.begin(); it != state->ws_routes.end();)
                            {
                                if (it->path == entry.path)
                                {
                                    replaced.push_back(std::move(*it));
                                    it = state->ws_routes.erase(it);
                                }
                                else
                                {
                                    ++it;
                                }
                            }
                            state->ws_routes.push_back(std::move(entry));
                        }
                        for (auto& old : replaced)
                        {
                            release_ws_route_entry(L, old);
                        }
                        lua_pushvalue(L, 1);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "configure") == 0)
                {
                    fn = &http_server_configure;
                }
                else if (std::strcmp(key, "config") == 0)
                {
                    fn = &http_server_config;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &http_server_close;
                }
                else if (std::strcmp(key, "port") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->bound_port));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "io_workers") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        const std::size_t count = state->server ? state->server->io_workers() : state->io_workers;
                        lua_pushinteger(L, static_cast<lua_Integer>(count));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "host") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        push_string(L, state->host);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_running") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        lua_pushboolean(L, state->server && state->server->is_running() ? 1 : 0);
                        return 1;
                    };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        void dispatch_http_request_owner(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::shared_ptr<HttpExchange>& exchange,
            const std::shared_ptr<HttpRequestData>& data);

        void enqueue_http_request(const std::weak_ptr<HttpServerState>& weak_state, const std::shared_ptr<HttpExchange>& exchange)
        {
            auto state = weak_state.lock();
            if (!state || state->closed.load() || state->closing.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }
            auto rt = state->runtime.lock();
            if (!rt)
            {
                exchange->send(503, {}, "no runtime");
                return;
            }
            auto data = std::make_shared<HttpRequestData>();
            fill_http_request_data(exchange->request(), *data);
            HttpRequestEvent event;
            event.target = make_event_target(*state);
            event.exchange = exchange;
            event.data = data;
            if (!rt->post_event(make_stabilized_event(std::move(event))))
            {
                exchange->send(503, {}, "runtime queue full");
            }
        }

        bool HttpServerState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<HttpRequestEvent>(&payload);
            if (!event || !event->exchange || !event->data)
            {
                return false;
            }
            dispatch_http_request_owner(L, std::static_pointer_cast<HttpServerState>(self), event->exchange, event->data);
            return true;
        }

        void dispatch_http_request_owner(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::shared_ptr<HttpExchange>& exchange,
            const std::shared_ptr<HttpRequestData>& data)
        {
            if (state->closed.load() || state->closing.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                exchange->send(503, {}, "no runtime");
                return;
            }
            if (exchange->is_closed())
            {
                return;
            }
            const HttpRequest& request = exchange->request();
            bool is_ws_upgrade = request.upgrade && ws_header_has_token(request.header("connection"), "upgrade");
            if (is_ws_upgrade)
            {
                WsRouteEntry matched_route;
                bool matched = false;
                {
                    std::lock_guard<std::mutex> lock(state->ws_routes_mutex);
                    for (const auto& entry : state->ws_routes)
                    {
                        PathParamMatch match = match_route_path(entry.path, data->path);
                        if (match.matched && (!matched || route_more_specific(entry.specificity, matched_route.specificity)))
                        {
                            matched_route = entry;
                            data->path_params = std::move(match.params);
                            matched = true;
                        }
                    }
                }
                if (matched)
                {
                    WsHandlerRefs refs;
                    refs.on_open_ref = matched_route.on_open_ref;
                    refs.on_message_ref = matched_route.on_message_ref;
                    refs.on_close_ref = matched_route.on_close_ref;
                    refs.on_error_ref = matched_route.on_error_ref;
                    if (matched_route.on_handshake_ref != LUA_NOREF && matched_route.on_handshake_ref != LUA_REFNIL)
                    {
                        auto flow = std::make_shared<HandshakeFlow>();
                        flow->rt = rt;
                        flow->exchange = exchange;
                        flow->request = *data;
                        flow->handlers = refs;
                        flow->children = state->children;
                        flow->send_queue_capacity = state->tunables.send_queue_capacity;
                        flow->max_message = state->tunables.max_body_bytes;
                        if (!rt->add_event_target(flow))
                        {
                            exchange->send(503, {}, "server closed");
                            return;
                        }
                        std::weak_ptr<HandshakeFlow> weak_flow = flow;
                        exchange->set_close_callback([weak_flow]() {
                            if (auto locked = weak_flow.lock())
                            {
                                locked->cancel_from_transport();
                            }
                        });
                        exchange->set_timeout_callback([weak_flow]() {
                            if (auto locked = weak_flow.lock())
                            {
                                locked->cancel_from_transport();
                            }
                        });
                        long timeout_ms = matched_route.handshake_timeout_ms > 0 ? matched_route.handshake_timeout_ms : k_default_ws_handshake_ms;
                        if (timeout_ms > 0)
                        {
                            auto timer = std::make_shared<asio::steady_timer>(rt->io);
                            timer->expires_after(std::chrono::milliseconds(timeout_ms));
                            std::weak_ptr<Runtime> weak_rt = rt;
                            std::weak_ptr<HandshakeFlow> weak_timer_flow = flow;
                            timer->async_wait([weak_timer_flow, weak_rt](const asio::error_code& ec) {
                                auto active_flow = weak_timer_flow.lock();
                                if (ec || !active_flow || active_flow->closed.load())
                                {
                                    return;
                                }
                                auto locked_rt = weak_rt.lock();
                                if (locked_rt && !locked_rt->closed.load())
                                {
                                    WsHandshakeTimeoutEvent event;
                                    event.target = make_event_target(*active_flow);
                                    locked_rt->post_event(make_stabilized_event(std::move(event)));
                                }
                            });
                            flow->timer = timer;
                        }
                        int top = lua_gettop(L);
                        lua_rawgeti(L, LUA_REGISTRYINDEX, matched_route.on_handshake_ref);
                        if (!lua_isfunction(L, -1))
                        {
                            lua_settop(L, top);
                            flow->reject(500, "handshake handler missing");
                            return;
                        }
                        push_ws_handshake_userdata(L, flow);
                        if (lua_pcall(L, 1, 1, 0) != 0)
                        {
                            std::string message = lua_error_message(L, -1);
                            lua_pop(L, 1);
                            report_callback_error(L, "ws handshake", message);
                            lua_settop(L, top);
                            if (!flow->is_settled())
                            {
                                flow->reject(500, "handshake error");
                            }
                            return;
                        }
                        if (!flow->is_settled() && lua_isboolean(L, -1))
                        {
                            if (lua_toboolean(L, -1) != 0)
                            {
                                flow->accept(L);
                            }
                            else
                            {
                                flow->reject(401, "unauthorized");
                            }
                        }
                        lua_settop(L, top);
                        return;
                    }
                    ws_accept_and_upgrade(
                        L, rt, exchange, refs, state->tunables.send_queue_capacity, state->tunables.max_body_bytes, std::string(), state->children);
                    return;
                }
            }

            auto response = std::make_shared<HttpResponse>();
            response->exchange = exchange;
            response->expose_errors = state->tunables.expose_errors;
            response->max_response_bytes = state->tunables.max_response_bytes;
            response->server_state = state;
            response->request_method = data->method;

            auto chain = std::make_shared<HttpChainState>();
            chain->server = state;
            chain->rt = rt;
            chain->exchange = exchange;
            chain->data = data;
            chain->response = response;
            if (!rt->add_event_target(chain))
            {
                exchange->send(503, {}, "server closed");
                return;
            }

            int top = lua_gettop(L);
            push_http_request_table(L, *data, static_cast<long>(state->tunables.max_body_bytes));
            int request_index = lua_gettop(L);
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlinks");
            if (lua_istable(L, -1))
            {
                lua_pushvalue(L, request_index);
                push_http_chain_link(L, chain);
                lua_rawset(L, -3);
            }
            lua_pop(L, 1);
            chain->req_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            push_http_response_userdata(L, response);
            chain->res_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_settop(L, top);

            for (const auto& entry : state->middlewares)
            {
                if (path_matches_prefix(data->path, entry.prefix))
                {
                    int copied = copy_lua_handler(L, entry.ref);
                    if (copied != LUA_NOREF)
                    {
                        chain->server_stages.push_back(copied);
                    }
                }
            }

            std::weak_ptr<Runtime> weak_rt = rt;
            std::weak_ptr<HttpChainState> weak_chain = chain;
            auto cancel_chain_callback = [weak_rt, weak_chain]() {
                auto active_chain = weak_chain.lock();
                if (!active_chain || active_chain->closed.load())
                {
                    return;
                }
                auto locked_rt = weak_rt.lock();
                if (locked_rt && !locked_rt->closed.load())
                {
                    HttpChainCancelEvent event;
                    event.target = make_event_target(*active_chain);
                    locked_rt->post_completion_event(make_stabilized_event(std::move(event)));
                }
            };
            exchange->set_close_callback(cancel_chain_callback);
            exchange->set_timeout_callback(cancel_chain_callback);
            if (exchange->is_closed())
            {
                cancel_http_chain(L, chain);
                return;
            }
            if (chain->server_stages.empty())
            {
                http_chain_dispatch_route(L, chain);
            }
            else
            {
                http_chain_run_normal_stage(L, chain, 0, false);
            }
        }

        bool WsServerState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<HttpRequestEvent>(&payload);
            if (!event || !event->exchange)
            {
                return false;
            }
            std::shared_ptr<WsServerState> state = std::static_pointer_cast<WsServerState>(self);
            if (state->closed.load() || state->closing.load())
            {
                event->exchange->send(503, {}, "server closed");
                return true;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                event->exchange->send(503, {}, "no runtime");
                return true;
            }
            WsHandlerRefs refs;
            refs.on_open_ref = state->on_open_ref;
            refs.on_message_ref = state->on_message_ref;
            refs.on_close_ref = state->on_close_ref;
            refs.on_error_ref = state->on_error_ref;
            ws_accept_and_upgrade(
                L, rt, event->exchange, refs, state->send_queue_capacity,
                state->max_body_bytes > 0 ? static_cast<std::size_t>(state->max_body_bytes) : 0, state->subprotocols, state->children);
            return true;
        }

        int ws_socket_send(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            bool binary = false;
            if (lua_istable(L, 3))
            {
                lua_getfield(L, 3, "binary");
                binary = lua_toboolean(L, -1) != 0;
                lua_pop(L, 1);
            }
            std::shared_ptr<WsConnection> connection;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                connection = state->connection;
            }
            if (!connection)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            WsSendResult result = connection->send(std::string(data, len), binary);
            if (result != WsSendResult::ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, result == WsSendResult::queue_full ? "queue_full" : "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_send_binary(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            std::shared_ptr<WsConnection> connection;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                connection = state->connection;
            }
            if (!connection)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            WsSendResult result = connection->send(std::string(data, len), true);
            if (result != WsSendResult::ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, result == WsSendResult::queue_full ? "queue_full" : "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_close(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_is_open(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            bool open = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                open = !state->closed.load() && state->connection && state->connection->is_open();
            }
            lua_pushboolean(L, open ? 1 : 0);
            return 1;
        }

        int ws_socket_is_closed(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            bool open = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                open = !state->closed.load() && state->connection && state->connection->is_open();
            }
            lua_pushboolean(L, open ? 0 : 1);
            return 1;
        }

        int ws_socket_protocol(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            std::string protocol;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->connection)
                {
                    protocol = state->connection->protocol();
                }
                else
                {
                    protocol = state->protocol;
                }
            }
            push_string(L, protocol);
            return 1;
        }

        int ws_socket_set_handler(lua_State* L, int WsSocketState::* slot)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int ref = lua_capture_optional_handler(L, 2);
            unref_ref(L, state.get()->*slot);
            state.get()->*slot = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int ws_socket_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_open") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_open_ref); };
                }
                else if (std::strcmp(key, "on_message") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_message_ref); };
                }
                else if (std::strcmp(key, "on_close") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_close_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_error_ref); };
                }
                else if (std::strcmp(key, "send") == 0)
                {
                    fn = &ws_socket_send;
                }
                else if (std::strcmp(key, "send_binary") == 0)
                {
                    fn = &ws_socket_send_binary;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &ws_socket_close;
                }
                else if (std::strcmp(key, "is_open") == 0)
                {
                    fn = &ws_socket_is_open;
                }
                else if (std::strcmp(key, "is_closed") == 0)
                {
                    fn = &ws_socket_is_closed;
                }
                else if (std::strcmp(key, "protocol") == 0)
                {
                    fn = &ws_socket_protocol;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        int ws_server_close(lua_State* L)
        {
            auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->stop_transport();
            if (auto rt = state->runtime.lock())
            {
                if (state->children)
                {
                    state->children->close_all(L, rt);
                }
                rt->remove_aux_handle(state->id, L);
            }
            state->release_refs(L);
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_server_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &ws_server_close;
                }
                else if (std::strcmp(key, "port") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->bound_port));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "io_workers") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        const std::size_t count = state->server ? state->server->io_workers() : state->io_workers;
                        lua_pushinteger(L, static_cast<lua_Integer>(count));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "host") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        push_string(L, state->host);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_running") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        lua_pushboolean(L, state->server && state->server->is_running() ? 1 : 0);
                        return 1;
                    };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        int http_request_gc(lua_State* L)
        {
            return state_gc<HttpRequestState>(L);
        }

        int http_stream_gc(lua_State* L)
        {
            return state_gc<HttpStreamState>(L);
        }

        int http_server_gc(lua_State* L)
        {
            return state_gc<HttpServerState>(L);
        }

        int ws_socket_gc(lua_State* L)
        {
            return state_gc<WsSocketState>(L);
        }

        int ws_server_gc(lua_State* L)
        {
            return state_gc<WsServerState>(L);
        }

        int make_http_request(
            lua_State* L, const std::string& method, const std::string& url, int callback_index, int options_index, const std::string* body_override)
        {
            UrlParts parts;
            if (!parse_url_parts(url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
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

            auto state = std::make_shared<HttpRequestState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->method = ascii_upper(method);
            state->url = url;
            if (body_override != nullptr)
            {
                state->body = *body_override;
            }

            if (callback_index > 0 && lua_isfunction(L, callback_index))
            {
                lua_pushvalue(L, callback_index);
                state->on_response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }

            if (options_index > 0 && lua_istable(L, options_index))
            {
                state->on_error_ref = take_handler(L, options_index, "on_error");
                read_nested_headers(L, options_index, state->headers);
                if (!has_header_named(state->headers, "cookie"))
                {
                    std::string cookie_header;
                    if (!read_cookie_table(L, options_index, cookie_header))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    if (!cookie_header.empty())
                    {
                        state->headers.emplace_back("Cookie", cookie_header);
                    }
                }
                if (body_override == nullptr)
                {
                    std::string body;
                    if (table_string(L, options_index, "body", body))
                    {
                        state->body = body;
                    }
                }
                state->timeout_ms = table_integer(L, options_index, "timeout_ms", k_default_timeout_ms);
                if (!read_redirect_options(L, options_index, state->follow_redirects, state->safe_redirects, state->max_redirects))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->verify_tls = table_bool(L, options_index, "verify_tls", true);
                state->max_response_bytes = table_integer(L, options_index, "max_response_bytes", k_default_response_bytes);
                if (state->max_response_bytes < 0)
                {
                    state->max_response_bytes = k_default_response_bytes;
                }
                std::string http_version;
                if (table_string(L, options_index, "http_version", http_version))
                {
                    if (!valid_http_version(http_version))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    state->http_version = http_version;
                }
                table_string(L, options_index, "proxy", state->proxy);
                table_string(L, options_index, "ca_pem", state->ca_pem);
            }

            if (!valid_http_method(state->method))
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            for (const auto& entry : state->headers)
            {
                if (!valid_http_header_name(entry.first) || !valid_http_header_value(entry.second))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }

            std::shared_ptr<HttpClient> http_client = ensure_http_client(rt);
            if (!http_client)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }
            state->http_client = http_client;
            rt->add_aux_handle(state);
            if (!submit_http_request(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.http.request");
            return 1;
        }

        int make_http_stream(
            lua_State* L, const std::string& method, const std::string& url, int callback_index, int options_index, const std::string* body_override)
        {
            UrlParts parts;
            if (!parse_url_parts(url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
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

            auto state = std::make_shared<HttpStreamState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->method = ascii_upper(method);
            state->url = url;
            if (body_override != nullptr)
            {
                state->body = *body_override;
            }

            if (callback_index > 0 && lua_isfunction(L, callback_index))
            {
                lua_pushvalue(L, callback_index);
                state->callback_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }

            if (options_index > 0 && lua_istable(L, options_index))
            {
                read_nested_headers(L, options_index, state->headers);
                if (!has_header_named(state->headers, "cookie"))
                {
                    std::string cookie_header;
                    if (!read_cookie_table(L, options_index, cookie_header))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    if (!cookie_header.empty())
                    {
                        state->headers.emplace_back("Cookie", cookie_header);
                    }
                }
                if (body_override == nullptr)
                {
                    std::string body;
                    if (table_string(L, options_index, "body", body))
                    {
                        state->body = body;
                    }
                }
                state->timeout_ms = table_integer(L, options_index, "timeout_ms", k_default_timeout_ms);
                if (!read_redirect_options(L, options_index, state->follow_redirects, state->safe_redirects, state->max_redirects))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->verify_tls = table_bool(L, options_index, "verify_tls", true);
                state->max_response_bytes = table_integer(L, options_index, "max_response_bytes", k_default_response_bytes);
                if (state->max_response_bytes < 0)
                {
                    state->max_response_bytes = k_default_response_bytes;
                }
                std::string http_version;
                if (table_string(L, options_index, "http_version", http_version))
                {
                    if (!valid_http_version(http_version))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    state->http_version = http_version;
                }
                table_string(L, options_index, "proxy", state->proxy);
                table_string(L, options_index, "ca_pem", state->ca_pem);
            }

            if (!valid_http_method(state->method))
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            for (const auto& entry : state->headers)
            {
                if (!valid_http_header_name(entry.first) || !valid_http_header_value(entry.second))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }

            std::shared_ptr<HttpClient> http_client = ensure_http_client(rt);
            if (!http_client)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }
            state->http_client = http_client;
            rt->add_aux_handle(state);
            if (!submit_http_stream(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.http.stream");
            return 1;
        }

    } // namespace

    int http_session_register_hook(lua_State* L)
    {
        if (!lua_istable(L, 1) || !lua_isfunction(L, 2))
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        std::shared_ptr<HttpChainState> chain = read_http_chain_link(L, 1);
        if (!chain || chain->cancelled || chain->refs_released)
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        lua_pushvalue(L, 2);
        int ref = luaL_ref(L, LUA_REGISTRYINDEX);
        chain->completion_hooks.push_back(ref);
        if (chain->response)
        {
            chain->response->defer_send = true;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    int http_session_set_cookie(lua_State* L)
    {
        HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
        if (!box->response)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        std::shared_ptr<HttpResponse> response = box->response;
        if ((response->finished || response->started) && !response->deferred)
        {
            lua_pushnil(L);
            lua_pushstring(L, "finished");
            return 2;
        }
        std::size_t name_len = 0;
        std::size_t value_len = 0;
        const char* name = luaL_checklstring(L, 2, &name_len);
        const char* value = luaL_checklstring(L, 3, &value_len);
        std::string cookie_name(name, name_len);
        std::string cookie_value(value, value_len);
        if (!valid_host_name(cookie_name) || !valid_cookie_value(cookie_value))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::string header;
        if (!build_cookie_header(L, cookie_name, cookie_value, 4, header))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::string prefix = ascii_lower(cookie_name);
        prefix += '=';
        auto& headers = response->headers;
        for (auto it = headers.begin(); it != headers.end();)
        {
            if (ascii_lower(it->first) == "set-cookie" && ascii_lower(it->second).compare(0, prefix.size(), prefix) == 0)
            {
                it = headers.erase(it);
            }
            else
            {
                ++it;
            }
        }
        headers.emplace_back("set-cookie", std::move(header));
        lua_pushboolean(L, 1);
        return 1;
    }

    void net_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.http.request") != 0)
        {
            lua_pushcclosure(L, &http_request_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_request_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.server") != 0)
        {
            lua_pushcclosure(L, &http_server_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_server_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.stream") != 0)
        {
            lua_pushcclosure(L, &http_stream_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_stream_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.response") != 0)
        {
            lua_pushcclosure(L, &http_response_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_response_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.next") != 0)
        {
            lua_pushcclosure(L, &http_next_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.chainlink") != 0)
        {
            lua_pushcclosure(L, &http_chain_link_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        lua_newtable(L);
        lua_createtable(L, 0, 1);
        lua_pushstring(L, "k");
        lua_setfield(L, -2, "__mode");
        lua_setmetatable(L, -2);
        lua_setfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlinks");

        if (luaL_newmetatable(L, "selenite.http.group") != 0)
        {
            lua_pushcclosure(L, &http_group_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_group_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.router") != 0)
        {
            lua_pushcclosure(L, &http_router_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_router_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.ws.socket") != 0)
        {
            lua_pushcclosure(L, &ws_socket_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &ws_socket_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.ws.handshake") != 0)
        {
            lua_pushcclosure(L, &ws_handshake_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &ws_handshake_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.ws.server") != 0)
        {
            lua_pushcclosure(L, &ws_server_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &ws_server_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    namespace
    {
        struct HttpCallArgs
        {
            int callback_index = 0;
            int options_index = 0;
            std::string method;
            std::string url;
            std::string body;
            bool has_body = false;
        };

        bool parse_http_args(lua_State* L, const char* forced_method, int first_arg, HttpCallArgs& out)
        {
            std::size_t url_len = 0;
            const char* url = luaL_checklstring(L, first_arg, &url_len);

            int next = first_arg + 1;
            if (lua_isfunction(L, next))
            {
                out.callback_index = next;
                if (lua_istable(L, next + 1))
                {
                    out.options_index = next + 1;
                }
            }
            else if (lua_istable(L, next))
            {
                out.options_index = next;
            }
            else if (!lua_isnoneornil(L, next))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return false;
            }

            out.method = forced_method != nullptr ? std::string(forced_method) : std::string("GET");
            if (out.options_index > 0)
            {
                if (forced_method == nullptr)
                {
                    table_string(L, out.options_index, "method", out.method);
                }
                out.has_body = table_string(L, out.options_index, "body", out.body);
            }

            std::string final_url(url, url_len);
            if (out.options_index > 0)
            {
                std::vector<std::pair<std::string, std::string>> parameters;
                read_parameters(L, out.options_index, parameters);
                final_url = apply_parameters(std::move(final_url), parameters);
            }
            out.url = std::move(final_url);
            return true;
        }
    } // namespace

    int http_submit(lua_State* L, const char* forced_method, int first_arg)
    {
        HttpCallArgs args;
        if (!parse_http_args(L, forced_method, first_arg, args))
        {
            return 2;
        }
        return make_http_request(L, args.method, args.url, args.callback_index, args.options_index, args.has_body ? &args.body : nullptr);
    }

    int http_stream(lua_State* L)
    {
        HttpCallArgs args;
        if (!parse_http_args(L, nullptr, 1, args))
        {
            return 2;
        }
        return make_http_stream(L, args.method, args.url, args.callback_index, args.options_index, args.has_body ? &args.body : nullptr);
    }

    int http_call(lua_State* L)
    {
        return http_submit(L, nullptr, 2);
    }

    int http_get(lua_State* L)
    {
        return http_submit(L, "GET", 1);
    }

    int http_post(lua_State* L)
    {
        return http_submit(L, "POST", 1);
    }

    int http_put(lua_State* L)
    {
        return http_submit(L, "PUT", 1);
    }

    int http_delete(lua_State* L)
    {
        return http_submit(L, "DELETE", 1);
    }

    int http_head(lua_State* L)
    {
        return http_submit(L, "HEAD", 1);
    }

    int http_options(lua_State* L)
    {
        return http_submit(L, "OPTIONS", 1);
    }

    int http_patch(lua_State* L)
    {
        return http_submit(L, "PATCH", 1);
    }

    int http_router(lua_State* L)
    {
        return http_router_new(L);
    }

    int http_serve(lua_State* L)
    {
        std::string host;
        int port = 0;
        int options_index = 0;
        if (lua_type(L, 1) == LUA_TSTRING)
        {
            std::size_t len = 0;
            const char* value = lua_tolstring(L, 1, &len);
            host.assign(value, len);
            port = static_cast<int>(luaL_checkinteger(L, 2));
            options_index = 3;
        }
        else if (lua_type(L, 1) == LUA_TNUMBER)
        {
            port = static_cast<int>(luaL_checkinteger(L, 1));
            options_index = 2;
        }
        else if (lua_istable(L, 1))
        {
            options_index = 1;
            table_string(L, 1, "host", host);
            port = static_cast<int>(table_integer(L, 1, "port", 0));
        }
        else
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }

        if (host.empty())
        {
            host = k_loopback_host;
        }

        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("http", host, static_cast<uint16_t>(port));
            std::shared_ptr<AuxHandle> existing;
            if (rt->push_existing_aux_endpoint(L, endpoint, &existing))
            {
                if (auto http_state = std::dynamic_pointer_cast<HttpServerState>(existing))
                {
                    if (lua_istable(L, options_index))
                    {
                        std::string error;
                        if (!apply_http_server_config(L, http_state, options_index, HttpOptionMode::RepeatedServe, error))
                        {
                            lua_pop(L, 1);
                            lua_pushnil(L);
                            push_string(L, error);
                            return 2;
                        }
                    }
                }
                return 1;
            }
        }

        HttpServerTunablesPatch server_tunables_patch;
        if (lua_istable(L, options_index))
        {
            std::string error;
            if (!parse_http_tunables(L, options_index, HttpOptionMode::InitialServe, HttpServerTunables(), server_tunables_patch, error))
            {
                lua_pushnil(L);
                push_string(L, error);
                return 2;
            }
        }

        auto state = std::make_shared<HttpServerState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = host;
        std::string io_workers = "1";
        if (!read_io_workers_option(L, options_index, io_workers))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (options_index > 0)
        {
            state->on_request_ref = take_handler(L, options_index, "on_request");
            state->on_error_ref = take_handler(L, options_index, "on_error");
        }

        bool tls = table_bool(L, options_index, "tls", false);
        std::string cert_pem;
        std::string key_pem;
        table_string(L, options_index, "cert_pem", cert_pem);
        table_string(L, options_index, "key_pem", key_pem);
        if (!cert_pem.empty() || !key_pem.empty())
        {
            tls = true;
        }
#if !SELENITE_ENABLE_TLS
        if (tls)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "tls_unavailable");
            return 2;
        }
#else
        if (tls && (cert_pem.empty() || key_pem.empty()))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
#endif

        state->children = std::make_shared<WsChildList>();
        HttpServerOptions server_options;
        server_tunables_patch.apply(server_options);
        long backlog = table_integer(L, options_index, "backlog", 1024);
        if (backlog > 0)
        {
            server_options.backlog = static_cast<int>(backlog);
        }
        server_options.has_tls = tls;
        server_options.cert_pem = cert_pem;
        server_options.key_pem = key_pem;
#if SELENITE_ENABLE_HTTP2
        constexpr bool default_http2 = true;
#else
        constexpr bool default_http2 = false;
#endif
        bool http2_value = default_http2;
        bool http2_present = false;
        if (lua_istable(L, options_index))
        {
            lua_getfield(L, options_index, "http2");
            if (!lua_isnil(L, -1))
            {
                http2_present = true;
                if (lua_type(L, -1) == LUA_TBOOLEAN)
                {
                    http2_value = lua_toboolean(L, -1) != 0;
                }
            }
            lua_pop(L, 1);
        }
#if !SELENITE_ENABLE_HTTP2
        if (http2_present && http2_value)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "http2_unavailable");
            return 2;
        }
#endif
        server_options.http2 = http2_value;
        bool http3_value = table_bool(L, options_index, "http3", false);
        if (http3_value)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "http3_unavailable");
            return 2;
        }
        server_options.http3 = http3_value;
        server_options.alt_svc = table_bool(L, options_index, "alt_svc", true);
        server_options.io_workers = io_workers;
        state->tunables = static_cast<const HttpServerTunables&>(server_options);

        std::weak_ptr<HttpServerState> weak_state = state;
        auto server = std::make_shared<HttpServer>(
            rt->io_pool, server_options, [weak_state](std::shared_ptr<HttpExchange> exchange) { enqueue_http_request(weak_state, exchange); });
        state->server = server;
        std::string error_code;
        if (!server->start(host, static_cast<uint16_t>(port), error_code))
        {
            state->server.reset();
            state->release_refs(L);
            lua_pushnil(L);
            push_string(L, error_code.empty() ? "bind_error" : error_code);
            return 2;
        }
        state->bound_port = static_cast<int>(server->port());
        state->io_workers = server->io_workers();
        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.http.server");
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_aux_endpoint(endpoint, state, luaL_ref(L, LUA_REGISTRYINDEX));
        }
        return 1;
    }

    namespace
    {
        std::vector<std::string> read_subprotocol_list(lua_State* L, int index, const char* name)
        {
            std::vector<std::string> out;
            if (!lua_istable(L, index))
            {
                return out;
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
                        out.emplace_back(value, len);
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
            return out;
        }
    } // namespace

    int ws_connect(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url = luaL_checklstring(L, 1, &url_len);
        int options_index = 2;

        std::string url_string(url, url_len);
        UrlParts parts;
        if (!parse_url_parts(url_string, parts) || (parts.scheme != "ws" && parts.scheme != "wss"))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
#if !SELENITE_ENABLE_TLS
        if (parts.scheme == "wss")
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

        auto state = std::make_shared<WsSocketState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;

        WsClientOptions client_options;
        client_options.url = url_string;
        if (options_index > 0 && lua_istable(L, options_index))
        {
            state->on_open_ref = take_handler(L, options_index, "on_open");
            state->on_message_ref = take_handler(L, options_index, "on_message");
            state->on_close_ref = take_handler(L, options_index, "on_close");
            state->on_error_ref = take_handler(L, options_index, "on_error");
            read_nested_headers(L, options_index, client_options.headers);
            client_options.subprotocols = read_subprotocol_list(L, options_index, "subprotocols");
            client_options.timeout_ms = table_integer(L, options_index, "timeout_ms", k_default_timeout_ms);
            long max_message = table_integer(L, options_index, "max_message", 0);
            client_options.max_message = max_message > 0 ? static_cast<std::size_t>(max_message) : 0;
            client_options.verify_tls = table_bool(L, options_index, "verify_tls", true);
            long send_queue = table_integer(L, options_index, "send_queue_capacity", static_cast<long>(k_default_ws_send_queue));
            if (send_queue < 1 || send_queue > 65536)
            {
                send_queue = static_cast<long>(k_default_ws_send_queue);
            }
            client_options.send_queue_capacity = static_cast<std::size_t>(send_queue);
            state->outbound_capacity = client_options.send_queue_capacity;
            table_string(L, options_index, "server_name", client_options.server_name);
            table_string(L, options_index, "ca_pem", client_options.ca_pem);
            table_string(L, options_index, "cert_pem", client_options.cert_pem);
            table_string(L, options_index, "key_pem", client_options.key_pem);
        }
        client_options.callbacks = make_ws_callbacks(state);

        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.ws.socket");

        auto client = std::make_shared<WsClient>(rt->io, std::move(client_options));
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->connector = client;
        }
        std::weak_ptr<WsSocketState> weak_state = state;
        std::weak_ptr<Runtime> weak_rt = rt;
        try
        {
            client->connect(
                [weak_state](std::shared_ptr<WsConnection> connection) {
                    if (auto locked = weak_state.lock())
                    {
                        std::lock_guard<std::mutex> lock(locked->mutex);
                        locked->connection = std::move(connection);
                    }
                },
                [weak_state, weak_rt](const std::string& code, const std::string& message) {
                    if (auto locked = weak_state.lock())
                    {
                        if (locked->closed.load())
                        {
                            return;
                        }
                        if (auto runtime = weak_rt.lock())
                        {
                            if (!runtime->closed.load())
                            {
                                WebSocketErrorEvent event;
                                event.target = make_event_target(*locked);
                                event.code = code;
                                event.message = message;
                                runtime->post_event(make_stabilized_event(std::move(event)));
                            }
                        }
                    }
                });
        }
        catch (const std::exception&)
        {
            rt->remove_aux_handle(state->id, L);
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "thread_error");
            return 2;
        }
        return 1;
    }

    int ws_listen(lua_State* L)
    {
        std::string host;
        int port = 0;
        int options_index = 0;
        if (lua_type(L, 1) == LUA_TSTRING)
        {
            std::size_t len = 0;
            const char* value = lua_tolstring(L, 1, &len);
            host.assign(value, len);
            port = static_cast<int>(luaL_checkinteger(L, 2));
            options_index = 3;
        }
        else if (lua_type(L, 1) == LUA_TNUMBER)
        {
            port = static_cast<int>(luaL_checkinteger(L, 1));
            options_index = 2;
        }
        else if (lua_istable(L, 1))
        {
            options_index = 1;
            table_string(L, 1, "host", host);
            port = static_cast<int>(table_integer(L, 1, "port", 0));
        }
        else
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }

        if (host.empty())
        {
            host = k_loopback_host;
        }

        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("ws", host, static_cast<uint16_t>(port));
            if (rt->push_existing_aux_endpoint(L, endpoint))
            {
                return 1;
            }
        }

        auto state = std::make_shared<WsServerState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = host;
        std::string io_workers = "1";
        if (!read_io_workers_option(L, options_index, io_workers))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (options_index > 0)
        {
            state->on_open_ref = take_handler(L, options_index, "on_open");
            state->on_message_ref = take_handler(L, options_index, "on_message");
            state->on_close_ref = take_handler(L, options_index, "on_close");
            state->on_error_ref = take_handler(L, options_index, "on_error");
        }
        state->max_body_bytes = table_integer(L, options_index, "max_body_bytes", k_default_body_bytes);
        if (state->max_body_bytes < 0)
        {
            state->max_body_bytes = k_default_body_bytes;
        }
        long send_queue = table_integer(L, options_index, "send_queue_capacity", static_cast<long>(k_default_ws_send_queue));
        if (send_queue < 1 || send_queue > 65536)
        {
            send_queue = static_cast<long>(k_default_ws_send_queue);
        }
        state->send_queue_capacity = static_cast<std::size_t>(send_queue);
        read_string_list(L, options_index, "subprotocols", state->subprotocols);

        bool tls = table_bool(L, options_index, "tls", false);
        std::string cert_pem;
        std::string key_pem;
        table_string(L, options_index, "cert_pem", cert_pem);
        table_string(L, options_index, "key_pem", key_pem);
        if (!cert_pem.empty() || !key_pem.empty())
        {
            tls = true;
        }
#if !SELENITE_ENABLE_TLS
        if (tls)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "tls_unavailable");
            return 2;
        }
#else
        if (tls && (cert_pem.empty() || key_pem.empty()))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
#endif

        state->children = std::make_shared<WsChildList>();
        HttpServerOptions server_options;
        server_options.max_body_bytes = state->max_body_bytes > 0 ? static_cast<std::size_t>(state->max_body_bytes) : 0;
        server_options.has_tls = tls;
        server_options.cert_pem = cert_pem;
        server_options.key_pem = key_pem;
        server_options.io_workers = io_workers;

        std::weak_ptr<WsServerState> weak_state = state;
        auto server = std::make_shared<HttpServer>(rt->io_pool, server_options, [weak_state](std::shared_ptr<HttpExchange> exchange) {
            auto locked = weak_state.lock();
            if (!locked || locked->closed.load() || locked->closing.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }
            auto runtime = locked->runtime.lock();
            if (!runtime)
            {
                exchange->send(503, {}, "no runtime");
                return;
            }
            HttpRequestEvent event;
            event.target = make_event_target(*locked);
            event.exchange = exchange;
            if (!runtime->post_event(make_stabilized_event(std::move(event))))
            {
                exchange->send(503, {}, "runtime queue full");
            }
        });
        state->server = server;
        std::string error_code;
        if (!server->start(state->host, static_cast<uint16_t>(port), error_code))
        {
            state->server.reset();
            state->release_refs(L);
            lua_pushnil(L);
            push_string(L, error_code.empty() ? "bind_error" : error_code);
            return 2;
        }
        state->bound_port = static_cast<int>(server->port());
        state->io_workers = server->io_workers();
        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.ws.server");
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_aux_endpoint(endpoint, state, luaL_ref(L, LUA_REGISTRYINDEX));
        }
        return 1;
    }
} // namespace selenite
