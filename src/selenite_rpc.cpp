#include "selenite_rpc.hpp"
#include "selenite_http.hpp"

#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"
#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace selenite
{
    struct RpcCompletionData
    {
        enum class kind
        {
            none,
            result,
            rpc_error,
            transport_error
        };

        kind type = kind::none;
        nlohmann::json result;
        long rpc_code = 0;
        std::string message;
        bool has_data = false;
        nlohmann::json data;
        std::string cause;
    };

    namespace
    {
        using json = nlohmann::json;
        using RpcCompletion = RpcCompletionData;

        constexpr long k_default_timeout_ms = 30000;
        constexpr long k_handler_wait_ms = 30000;
        constexpr long k_default_max_body_bytes = 1048576;
        constexpr long k_default_response_bytes = 8 * 1024 * 1024;
        constexpr const char* k_loopback_host = "127.0.0.1";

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

        bool valid_utf8(const std::string& value)
        {
            const unsigned char* data = reinterpret_cast<const unsigned char*>(value.data());
            const std::size_t size = value.size();
            std::size_t i = 0;
            while (i < size)
            {
                const unsigned char c = data[i];
                if (c < 0x80)
                {
                    ++i;
                    continue;
                }
                std::size_t extra = 0;
                unsigned int code = 0;
                if ((c & 0xE0) == 0xC0)
                {
                    extra = 1;
                    code = c & 0x1F;
                    if (code < 2)
                    {
                        return false;
                    }
                }
                else if ((c & 0xF0) == 0xE0)
                {
                    extra = 2;
                    code = c & 0x0F;
                }
                else if ((c & 0xF8) == 0xF0)
                {
                    extra = 3;
                    code = c & 0x07;
                    if (code > 4)
                    {
                        return false;
                    }
                }
                else
                {
                    return false;
                }
                if (i + extra >= size)
                {
                    return false;
                }
                for (std::size_t j = 1; j <= extra; ++j)
                {
                    const unsigned char next = data[i + j];
                    if ((next & 0xC0) != 0x80)
                    {
                        return false;
                    }
                    code = (code << 6) | (next & 0x3F);
                }
                if (extra == 2 && code < 0x800)
                {
                    return false;
                }
                if (extra == 3 && (code < 0x10000 || code > 0x10FFFF))
                {
                    return false;
                }
                if (code >= 0xD800 && code <= 0xDFFF)
                {
                    return false;
                }
                i += extra + 1;
            }
            return true;
        }

        std::string json_dump_safe(const json& value)
        {
            try
            {
                return value.dump(-1, ' ', false, json::error_handler_t::replace);
            }
            catch (...)
            {
                return "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,\"message\":\"internal error\"}}";
            }
        }

        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        using UrlParts = ParsedHttpUrl;

        bool parse_url_parts(const std::string& url, UrlParts& out)
        {
            return parse_http_url(url, out);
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
                    out.emplace_back(std::string(key, key_len), std::string(value, value_len));
                }
                lua_pop(L, 1);
            }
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

        bool header_name_equal(const std::string& a, const std::string& b)
        {
            if (a.size() != b.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                char left = a[i];
                char right = b[i];
                if (left >= 'A' && left <= 'Z')
                {
                    left = static_cast<char>(left - 'A' + 'a');
                }
                if (right >= 'A' && right <= 'Z')
                {
                    right = static_cast<char>(right - 'A' + 'a');
                }
                if (left != right)
                {
                    return false;
                }
            }
            return true;
        }

        void apply_headers_override(
            std::vector<std::pair<std::string, std::string>>& base, const std::vector<std::pair<std::string, std::string>>& overrides)
        {
            for (const auto& entry : overrides)
            {
                bool replaced = false;
                for (auto& existing : base)
                {
                    if (header_name_equal(existing.first, entry.first))
                    {
                        existing.second = entry.second;
                        replaced = true;
                    }
                }
                if (!replaced)
                {
                    base.push_back(entry);
                }
            }
        }

        void lowercase_string(std::string& value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
        }

        void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        std::size_t table_length(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            return static_cast<std::size_t>(lua_rawlen(L, index));
#else
            return static_cast<std::size_t>(lua_objlen(L, index));
#endif
        }

        bool lua_to_json(lua_State* L, int index, json& out, int depth, std::string& error)
        {
            if (index < 0)
            {
                index = lua_gettop(L) + index + 1;
            }
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }

            switch (lua_type(L, index))
            {
                case LUA_TNIL:
                    out = nullptr;
                    return true;
                case LUA_TBOOLEAN:
                    out = lua_toboolean(L, index) != 0;
                    return true;
                case LUA_TNUMBER:
                {
                    double value = static_cast<double>(lua_tonumber(L, index));
                    if (!std::isfinite(value))
                    {
                        error = "number is not finite";
                        return false;
                    }
                    if (value == std::floor(value) && value >= -9007199254740992.0 && value <= 9007199254740992.0)
                    {
                        out = static_cast<long long>(value);
                    }
                    else
                    {
                        out = value;
                    }
                    return true;
                }
                case LUA_TSTRING:
                {
                    std::size_t len = 0;
                    const char* value = lua_tolstring(L, index, &len);
                    std::string text(value != nullptr ? value : "", len);
                    if (!valid_utf8(text))
                    {
                        error = "string is not valid utf8";
                        return false;
                    }
                    out = std::move(text);
                    return true;
                }
                case LUA_TTABLE:
                    break;
                default:
                    error = "unsupported value";
                    return false;
            }

            if (depth >= 64)
            {
                error = "table nesting too deep";
                return false;
            }

            int start_top = lua_gettop(L);
            std::size_t array_len = 0;
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            array_len = static_cast<std::size_t>(lua_rawlen(L, index));
#else
            array_len = static_cast<std::size_t>(lua_objlen(L, index));
#endif
            std::size_t total = 0;
            bool array_like = array_len > 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                ++total;
                if (array_like)
                {
                    if (lua_type(L, -2) == LUA_TNUMBER)
                    {
                        double key = static_cast<double>(lua_tonumber(L, -2));
                        if (!(key >= 1.0 && key <= static_cast<double>(array_len) && key == std::floor(key)))
                        {
                            array_like = false;
                        }
                    }
                    else
                    {
                        array_like = false;
                    }
                }
                lua_pop(L, 1);
            }

            if (total == 0)
            {
                out = json::object();
                return true;
            }

            if (array_like && total == array_len)
            {
                json array = json::array();
                for (std::size_t i = 1; i <= array_len; ++i)
                {
                    lua_rawgeti(L, index, static_cast<int>(i));
                    json value;
                    bool ok = lua_to_json(L, -1, value, depth + 1, error);
                    lua_pop(L, 1);
                    if (!ok)
                    {
                        lua_settop(L, start_top);
                        return false;
                    }
                    array.push_back(std::move(value));
                }
                out = std::move(array);
                return true;
            }

            json object = json::object();
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                std::string key;
                if (lua_type(L, -2) == LUA_TSTRING)
                {
                    std::size_t len = 0;
                    const char* value = lua_tolstring(L, -2, &len);
                    key.assign(value, len);
                }
                else if (lua_type(L, -2) == LUA_TNUMBER)
                {
                    lua_pushvalue(L, -2);
                    const char* value = lua_tolstring(L, -1, nullptr);
                    key.assign(value != nullptr ? value : "");
                    lua_pop(L, 1);
                }
                else
                {
                    error = "unsupported table key";
                    lua_settop(L, start_top);
                    return false;
                }

                json value;
                if (!lua_to_json(L, -1, value, depth + 1, error))
                {
                    lua_settop(L, start_top);
                    return false;
                }
                if (!valid_utf8(key))
                {
                    error = "object key is not valid utf8";
                    lua_settop(L, start_top);
                    return false;
                }
                object[key] = std::move(value);
                lua_pop(L, 1);
            }
            out = std::move(object);
            return true;
        }

        bool json_to_lua(lua_State* L, const json& value, int depth)
        {
            if (!lua_checkstack(L, 4))
            {
                lua_pushnil(L);
                return false;
            }
            if (depth > 128)
            {
                lua_pushnil(L);
                return true;
            }
            if (value.is_null())
            {
                lua_pushnil(L);
                return true;
            }
            if (value.is_boolean())
            {
                lua_pushboolean(L, value.get<bool>() ? 1 : 0);
                return true;
            }
            if (value.is_number_unsigned())
            {
                unsigned long long number = value.get<unsigned long long>();
                if (number <= 9223372036854775807ULL)
                {
                    lua_pushinteger(L, static_cast<lua_Integer>(static_cast<long long>(number)));
                }
                else
                {
                    lua_pushnumber(L, static_cast<lua_Number>(number));
                }
                return true;
            }
            if (value.is_number_integer())
            {
                long long number = value.get<long long>();
                if (number >= static_cast<long long>(std::numeric_limits<lua_Integer>::min())
                    && number <= static_cast<long long>(std::numeric_limits<lua_Integer>::max()))
                {
                    lua_pushinteger(L, static_cast<lua_Integer>(number));
                }
                else
                {
                    lua_pushnumber(L, static_cast<lua_Number>(number));
                }
                return true;
            }
            if (value.is_number_float())
            {
                lua_pushnumber(L, static_cast<lua_Number>(value.get<double>()));
                return true;
            }
            if (value.is_string())
            {
                const std::string text = value.get<std::string>();
                lua_pushlstring(L, text.data(), text.size());
                return true;
            }
            if (value.is_array())
            {
                lua_createtable(L, static_cast<int>(value.size()), 0);
                int index = 1;
                for (const auto& item : value)
                {
                    if (!json_to_lua(L, item, depth + 1))
                    {
                        lua_pop(L, 2);
                        lua_pushnil(L);
                        return false;
                    }
                    lua_rawseti(L, -2, index++);
                }
                return true;
            }
            if (value.is_object())
            {
                lua_createtable(L, 0, static_cast<int>(value.size()));
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    lua_pushlstring(L, it.key().data(), it.key().size());
                    if (!json_to_lua(L, it.value(), depth + 1))
                    {
                        lua_pop(L, 3);
                        lua_pushnil(L);
                        return false;
                    }
                    lua_settable(L, -3);
                }
                return true;
            }
            lua_pushnil(L);
            return true;
        }

        bool json_to_lua(lua_State* L, const json& value)
        {
            return json_to_lua(L, value, 0);
        }

        json make_rpc_error(const json& id, long code, const std::string& message, const json* data)
        {
            json object = json::object();
            object["jsonrpc"] = "2.0";
            object["id"] = id;
            json error = json::object();
            error["code"] = static_cast<long long>(code);
            error["message"] = message;
            if (data != nullptr)
            {
                error["data"] = *data;
            }
            object["error"] = std::move(error);
            return object;
        }

        json make_rpc_result(const json& id, const json& result)
        {
            json object = json::object();
            object["jsonrpc"] = "2.0";
            object["id"] = id;
            object["result"] = result;
            return object;
        }

        long rpc_code_from_string(const std::string& code)
        {
            if (code == "rpc_invalid_params" || code == "invalid_argument")
            {
                return -32602;
            }
            if (code == "rpc_method_not_found")
            {
                return -32601;
            }
            if (code == "rpc_server_error")
            {
                return -32000;
            }
            return -32603;
        }

        void read_handler_error(lua_State* L, int index, long& code, std::string& message, json& data, bool& has_data)
        {
            code = -32603;
            message = "handler error";
            has_data = false;

            if (lua_type(L, index) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, index, &len);
                message.assign(value, len);
                return;
            }
            if (!lua_istable(L, index))
            {
                return;
            }

            lua_getfield(L, index, "code");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                code = rpc_code_from_string(std::string(value, len));
            }
            else if (lua_type(L, -1) == LUA_TNUMBER)
            {
                code = static_cast<long>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);

            lua_getfield(L, index, "message");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                message.assign(value, len);
            }
            lua_pop(L, 1);

            lua_getfield(L, index, "data");
            if (!lua_isnil(L, -1))
            {
                std::string error;
                if (lua_to_json(L, -1, data, 0, error))
                {
                    has_data = true;
                }
            }
            lua_pop(L, 1);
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

        struct RpcCallState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;

            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::string url;
            std::string method;
            json params;
            bool has_params = false;
            bool batch = false;
            json batch_requests;
            std::vector<std::pair<std::string, std::string>> headers;
            long timeout_ms = k_default_timeout_ms;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;
            std::uint64_t rpc_id = 0;

            std::mutex completion_mutex;
            std::shared_ptr<RpcCompletion> completion;
            bool completion_resumed = false;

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

        struct RpcClientState : AuxHandle
        {
            std::string url;
            std::vector<std::pair<std::string, std::string>> headers;
            long timeout_ms = k_default_timeout_ms;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;

            void stop_transport() override
            {
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
            }
        };

        struct RpcNotifyState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;
            std::string url;
            std::string body;
            long timeout_ms = k_default_timeout_ms;
            bool verify_tls = true;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;
            std::vector<std::pair<std::string, std::string>> headers;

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
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct RpcMethodEntry
        {
            std::string name;
            int ref = LUA_NOREF;
        };

        struct RpcServerState;
        struct RpcRequestState;

        void cancel_rpc_requests_for_server(lua_State* L, RpcServerState& state);

        struct RpcServerState : AuxHandle
        {
            std::shared_ptr<HttpServer> server;
            std::atomic<bool> closing{ false };
            std::vector<RpcMethodEntry> methods;
            std::string path = "/";
            long max_body_bytes = k_default_max_body_bytes;
            long handler_timeout_ms = k_handler_wait_ms;
            bool expose_errors = false;
            int bound_port = 0;
            std::size_t io_workers = 1;
            std::string host;
            std::uint64_t next_request_id = 1;
            std::unordered_map<std::uint64_t, std::weak_ptr<RpcRequestState>> active_requests;

            void stop_transport() override
            {
                closing.store(true);
                if (server)
                {
                    server->stop();
                    server.reset();
                }
            }

            void release_refs(lua_State* L) override
            {
                cancel_rpc_requests_for_server(L, *this);
                unref_self_reference(L, self_ref);
                for (auto& entry : methods)
                {
                    unref_ref(L, entry.ref);
                }
                methods.clear();
            }
        };

        struct RpcHandlerResponse
        {
            int status = 200;
            std::string body;
        };

        struct RpcHttpResponse
        {
            int status = 200;
            std::string body;
        };

        struct RpcRequestData
        {
            std::string method;
            json id;
            bool has_id = false;
            json params;
            bool has_params = false;
            std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> headers;
            std::string remote_addr;
            int remote_port = 0;
        };

        void push_rpc_error_table(lua_State* L, const RpcCompletion& completion, std::uint64_t handle)
        {
            lua_createtable(L, 0, 6);
            if (completion.type == RpcCompletion::kind::rpc_error)
            {
                lua_pushinteger(L, static_cast<lua_Integer>(completion.rpc_code));
                lua_setfield(L, -2, "code");
                push_string(L, completion.message);
                lua_setfield(L, -2, "message");
                if (completion.has_data)
                {
                    json_to_lua(L, completion.data);
                    lua_setfield(L, -2, "data");
                }
            }
            else
            {
                lua_pushstring(L, "rpc_error");
                lua_setfield(L, -2, "code");
                push_string(L, completion.message);
                lua_setfield(L, -2, "message");
                push_string(L, completion.cause);
                lua_setfield(L, -2, "cause");
            }
            lua_pushstring(L, "rpc");
            lua_setfield(L, -2, "module");
            lua_pushinteger(L, static_cast<lua_Integer>(handle));
            lua_setfield(L, -2, "handle");
        }

        void push_rpc_closed_error(lua_State* L, std::uint64_t handle)
        {
            lua_createtable(L, 0, 4);
            lua_pushstring(L, "closed");
            lua_setfield(L, -2, "code");
            lua_pushstring(L, "call is closed");
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "rpc");
            lua_setfield(L, -2, "module");
            lua_pushinteger(L, static_cast<lua_Integer>(handle));
            lua_setfield(L, -2, "handle");
        }

        bool close_rpc_call(lua_State* L, const std::shared_ptr<RpcCallState>& state)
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

        void dispatch_rpc_completion(lua_State* L, const std::shared_ptr<RpcCallState>& state, const std::shared_ptr<RpcCompletion>& completion)
        {
            if (state->closed.load() || !completion || completion->type == RpcCompletion::kind::none)
            {
                return;
            }

            if (completion->type == RpcCompletion::kind::result)
            {
                if (state->on_response_ref != LUA_NOREF && state->on_response_ref != LUA_REFNIL)
                {
                    call_ref(L, state->on_response_ref, [&](lua_State* L) {
                        json_to_lua(L, completion->result);
                        return 1;
                    });
                }
            }
            else if (state->on_error_ref != LUA_NOREF && state->on_error_ref != LUA_REFNIL)
            {
                call_ref(L, state->on_error_ref, [&](lua_State* L) {
                    push_rpc_error_table(L, *completion, state->id);
                    return 1;
                });
            }
            else
            {
                call_ref(L, state->on_response_ref, [&](lua_State* L) {
                    lua_pushnil(L);
                    push_rpc_error_table(L, *completion, state->id);
                    return 2;
                });
            }

            close_rpc_call(L, state);
        }

        bool RpcCallState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            auto* event = std::get_if<RpcCompletionEvent>(&payload);
            if (!event)
            {
                return false;
            }
            dispatch_rpc_completion(L, std::static_pointer_cast<RpcCallState>(self), event->completion);
            return true;
        }

        void finish_rpc_call(const std::shared_ptr<RpcCallState>& state, RpcCompletion completion)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                return;
            }
            auto completion_ptr = std::make_shared<RpcCompletion>(std::move(completion));
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                state->completion = completion_ptr;
            }
            RpcCompletionEvent event;
            event.target = make_event_target(*state);
            event.completion = std::move(completion_ptr);
            rt->post_completion_event(make_stabilized_event(std::move(event)));
        }

        bool submit_rpc_call(const std::shared_ptr<RpcCallState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }

            auto post_transport_error = [&](const char* cause, const std::string& message) {
                RpcCompletion completion;
                completion.type = RpcCompletion::kind::transport_error;
                completion.cause = cause;
                completion.message = message;
                finish_rpc_call(state, std::move(completion));
                return true;
            };

            UrlParts parts;
            if (!parse_url_parts(state->url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                return post_transport_error("invalid_argument", "invalid url");
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                return post_transport_error("tls_unavailable", "https requires a build with TLS support");
            }
#endif

            std::string body;
            try
            {
                if (state->batch)
                {
                    body = state->batch_requests.dump();
                }
                else
                {
                    json envelope = json::object();
                    envelope["jsonrpc"] = "2.0";
                    envelope["id"] = state->rpc_id;
                    envelope["method"] = state->method;
                    if (state->has_params)
                    {
                        envelope["params"] = state->params;
                    }
                    body = envelope.dump();
                }
            }
            catch (const std::exception& e)
            {
                return post_transport_error("http_error", e.what());
            }
            catch (...)
            {
                return post_transport_error("http_error", "unknown rpc error");
            }

            std::vector<std::pair<std::string, std::string>> headers = state->headers;
            bool has_content_type = false;
            for (const auto& entry : headers)
            {
                if (header_name_equal(entry.first, "content-type"))
                {
                    has_content_type = true;
                    break;
                }
            }
            if (!has_content_type)
            {
                headers.emplace_back("Content-Type", "application/json");
            }

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = "POST";
            transfer->options.url = state->url;
            transfer->options.body = std::move(body);
            transfer->options.headers = std::move(headers);
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = false;
            transfer->options.verify_tls = state->verify_tls;
            transfer->options.max_response_bytes = state->max_response_bytes;
            transfer->options.http_version = state->http_version;
            transfer->options.proxy = state->proxy;
            transfer->options.ca_pem = state->ca_pem;
            transfer->on_complete = [state](HttpResult result) {
                if (state->closed.load())
                {
                    return;
                }
                if (!result.ok)
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::transport_error;
                    completion.cause = std::move(result.error_code);
                    completion.message = std::move(result.error_message);
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                if (state->batch)
                {
                    if (result.status < 200 || result.status >= 300)
                    {
                        RpcCompletion completion;
                        completion.type = RpcCompletion::kind::transport_error;
                        completion.cause = "http_error";
                        completion.message = "http status " + std::to_string(result.status);
                        finish_rpc_call(state, std::move(completion));
                        return;
                    }
                    json parsed_batch = json::parse(result.body, nullptr, false);
                    if (parsed_batch.is_discarded() || !parsed_batch.is_array())
                    {
                        RpcCompletion completion;
                        completion.type = RpcCompletion::kind::transport_error;
                        completion.cause = "protocol_error";
                        completion.message = "invalid JSON-RPC batch response";
                        finish_rpc_call(state, std::move(completion));
                        return;
                    }
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::result;
                    completion.result = std::move(parsed_batch);
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                json parsed = json::parse(result.body, nullptr, false);
                if (parsed.is_discarded() || !parsed.is_object() || (!parsed.contains("error") && !parsed.contains("result")))
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::transport_error;
                    if (result.status < 200 || result.status >= 300)
                    {
                        completion.cause = "http_error";
                        completion.message = "http status " + std::to_string(result.status);
                    }
                    else
                    {
                        completion.cause = "protocol_error";
                        completion.message = "invalid JSON-RPC response";
                    }
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                if (parsed.contains("error") && parsed["error"].is_object())
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::rpc_error;
                    const json& error = parsed["error"];
                    if (error.contains("code") && error["code"].is_number_integer())
                    {
                        completion.rpc_code = static_cast<long>(error["code"].get<long long>());
                    }
                    else if (error.contains("code") && error["code"].is_number_unsigned())
                    {
                        completion.rpc_code = static_cast<long>(error["code"].get<unsigned long long>());
                    }
                    else
                    {
                        completion.rpc_code = -32603;
                    }
                    if (error.contains("message") && error["message"].is_string())
                    {
                        completion.message = error["message"].get<std::string>();
                    }
                    else
                    {
                        completion.message = "rpc error";
                    }
                    if (error.contains("data"))
                    {
                        completion.has_data = true;
                        completion.data = error["data"];
                    }
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                if (!parsed.contains("result"))
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::transport_error;
                    completion.cause = "protocol_error";
                    completion.message = "invalid JSON-RPC response";
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                RpcCompletion completion;
                completion.type = RpcCompletion::kind::result;
                completion.result = parsed["result"];
                finish_rpc_call(state, std::move(completion));
            };
            return state->http_client->submit(transfer);
        }

        bool submit_rpc_notify(const std::shared_ptr<RpcNotifyState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }
            auto finish = [rt, state]() {
                if (!rt || rt->closed.load() || state->closed.load())
                {
                    return;
                }
                RpcNotifyCleanupEvent event;
                event.target = make_event_target(*state);
                rt->post_event(make_stabilized_event(std::move(event)));
            };

            UrlParts parts;
            if (!parse_url_parts(state->url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                finish();
                return true;
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                finish();
                return true;
            }
#endif

            std::vector<std::pair<std::string, std::string>> headers = state->headers;
            bool has_content_type = false;
            for (const auto& entry : headers)
            {
                if (header_name_equal(entry.first, "content-type"))
                {
                    has_content_type = true;
                    break;
                }
            }
            if (!has_content_type)
            {
                headers.emplace_back("Content-Type", "application/json");
            }

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = "POST";
            transfer->options.url = state->url;
            transfer->options.body = state->body;
            transfer->options.headers = std::move(headers);
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = false;
            transfer->options.verify_tls = state->verify_tls;
            transfer->options.max_response_bytes = 0;
            transfer->options.http_version = state->http_version;
            transfer->options.proxy = state->proxy;
            transfer->options.ca_pem = state->ca_pem;
            transfer->on_body = [](const char*, std::size_t) { return HttpBodyAction::proceed; };
            transfer->on_complete = [finish = std::move(finish)](HttpResult) { finish(); };
            return state->http_client->submit(transfer);
        }

        bool RpcNotifyState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<RpcNotifyCleanupEvent>(payload))
            {
                return false;
            }
            std::shared_ptr<RpcNotifyState> state = std::static_pointer_cast<RpcNotifyState>(self);
            if (state->closed.exchange(true))
            {
                return true;
            }
            state->stop_transport();
            if (auto owner = state->runtime.lock())
            {
                owner->remove_aux_handle(state->id, L);
            }
            state->release_refs(L);
            return true;
        }

        int rpc_call_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.rpc.call"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion_resumed)
                {
                    return 0;
                }
                state->completion_resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            lua_call(L, 1, 0);
            return 0;
        }

        int rpc_call_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.rpc.call"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion_resumed)
                {
                    return 0;
                }
                state->completion_resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushnil(L);
            lua_pushvalue(L, 1);
            lua_call(L, 2, 0);
            return 0;
        }

        int rpc_call_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.rpc.call"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &rpc_call_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &rpc_call_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            std::shared_ptr<RpcCompletion> completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion && state->completion->type != RpcCompletion::kind::none && !state->completion_resumed)
                {
                    state->completion_resumed = true;
                    ready = true;
                    completion = state->completion;
                }
            }

            if (ready)
            {
                lua_pushvalue(L, 1);
                if (completion->type == RpcCompletion::kind::result)
                {
                    json_to_lua(L, completion->result);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_rpc_error_table(L, *completion, state->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int rpc_call_await(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;

            bool completed = false;
            std::shared_ptr<RpcCompletion> completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion && state->completion->type != RpcCompletion::kind::none)
                {
                    state->completion_resumed = true;
                    completed = true;
                    completion = state->completion;
                }
            }

            if (completed)
            {
                close_rpc_call(L, state);
                if (completion->type == RpcCompletion::kind::result)
                {
                    json_to_lua(L, completion->result);
                    return 1;
                }
                lua_pushnil(L);
                push_rpc_error_table(L, *completion, state->id);
                return 2;
            }

            if (state->closed.load())
            {
                lua_pushnil(L);
                push_rpc_closed_error(L, state->id);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &rpc_call_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int rpc_call_set_handler(lua_State* L, int RpcCallState::* slot)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;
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

        int rpc_call_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;
            bool closed = close_rpc_call(L, state);
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int rpc_call_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return rpc_call_set_handler(L, &RpcCallState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return rpc_call_set_handler(L, &RpcCallState::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &rpc_call_await;
                }
                else if (std::strcmp(key, "cancel") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &rpc_call_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;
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

        int rpc_client_call(lua_State* L)
        {
            auto client = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
            if (client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }

            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            if (method_len == 0 || !valid_utf8(std::string(method, method_len)))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!lua_isnoneornil(L, 3) && !lua_istable(L, 3))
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

            auto state = std::make_shared<RpcCallState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->url = client->url;
            state->method.assign(method, method_len);
            state->timeout_ms = client->timeout_ms;
            state->verify_tls = client->verify_tls;
            state->max_response_bytes = client->max_response_bytes;
            state->http_version = client->http_version;
            state->proxy = client->proxy;
            state->ca_pem = client->ca_pem;
            state->headers = client->headers;
            state->rpc_id = state->id;

            if (lua_istable(L, 3))
            {
                std::string error;
                if (!lua_to_json(L, 3, state->params, 0, error))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->has_params = true;
            }

            if (lua_istable(L, 4))
            {
                state->timeout_ms = table_integer(L, 4, "timeout_ms", state->timeout_ms);
                state->max_response_bytes = table_integer(L, 4, "max_response_bytes", state->max_response_bytes);
                if (state->max_response_bytes < 0)
                {
                    state->max_response_bytes = k_default_response_bytes;
                }
                std::vector<std::pair<std::string, std::string>> extra;
                read_nested_headers(L, 4, extra);
                apply_headers_override(state->headers, extra);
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
            if (!submit_rpc_call(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.rpc.call");
            return 1;
        }

        int rpc_client_batch(lua_State* L)
        {
            auto client = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
            if (client->closed.load())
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

            const std::size_t count = table_length(L, 2);
            if (count == 0 || count > 1024)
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

            auto state = std::make_shared<RpcCallState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->url = client->url;
            state->timeout_ms = client->timeout_ms;
            state->verify_tls = client->verify_tls;
            state->max_response_bytes = client->max_response_bytes;
            state->http_version = client->http_version;
            state->proxy = client->proxy;
            state->ca_pem = client->ca_pem;
            state->headers = client->headers;
            state->batch = true;

            json requests = json::array();
            for (std::size_t i = 1; i <= count; ++i)
            {
                lua_rawgeti(L, 2, static_cast<int>(i));
                if (!lua_istable(L, -1))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }

                lua_getfield(L, -1, "method");
                std::size_t method_length = 0;
                const char* method_data = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &method_length) : nullptr;
                std::string method(method_data != nullptr ? method_data : "", method_length);
                lua_pop(L, 1);
                if (method.empty() || !valid_utf8(method))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }

                json params;
                bool has_params = false;
                lua_getfield(L, -1, "params");
                if (!lua_isnil(L, -1))
                {
                    std::string error;
                    if (!lua_to_json(L, -1, params, 0, error))
                    {
                        lua_pop(L, 2);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    has_params = true;
                }
                lua_pop(L, 1);
                lua_pop(L, 1);

                json envelope = json::object();
                envelope["jsonrpc"] = "2.0";
                envelope["id"] = std::to_string(state->id) + "-" + std::to_string(i);
                envelope["method"] = std::move(method);
                if (has_params)
                {
                    envelope["params"] = std::move(params);
                }
                requests.push_back(std::move(envelope));
            }
            state->batch_requests = std::move(requests);

            if (lua_istable(L, 3))
            {
                state->timeout_ms = table_integer(L, 3, "timeout_ms", state->timeout_ms);
                std::vector<std::pair<std::string, std::string>> extra;
                read_nested_headers(L, 3, extra);
                apply_headers_override(state->headers, extra);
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
            if (!submit_rpc_call(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.rpc.call");
            return 1;
        }

        int rpc_client_notify(lua_State* L)
        {
            auto client = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
            if (client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }

            std::size_t method_length = 0;
            const char* method = luaL_checklstring(L, 2, &method_length);
            if (method_length == 0 || !valid_utf8(std::string(method, method_length)))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            json params;
            bool has_params = false;
            if (!lua_isnoneornil(L, 3))
            {
                std::string error;
                if (!lua_to_json(L, 3, params, 0, error))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                has_params = true;
            }

            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto state = std::make_shared<RpcNotifyState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->url = client->url;
            state->timeout_ms = client->timeout_ms;
            state->verify_tls = client->verify_tls;
            state->http_version = client->http_version;
            state->proxy = client->proxy;
            state->ca_pem = client->ca_pem;
            state->headers = client->headers;

            if (lua_istable(L, 4))
            {
                state->timeout_ms = table_integer(L, 4, "timeout_ms", state->timeout_ms);
                std::vector<std::pair<std::string, std::string>> extra;
                read_nested_headers(L, 4, extra);
                apply_headers_override(state->headers, extra);
            }

            try
            {
                json envelope = json::object();
                envelope["jsonrpc"] = "2.0";
                envelope["method"] = std::string(method, method_length);
                if (has_params)
                {
                    envelope["params"] = std::move(params);
                }
                state->body = envelope.dump();
            }
            catch (const std::exception&)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            catch (...)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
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
            if (!submit_rpc_notify(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            lua_pushboolean(L, 1);
            return 1;
        }

        int rpc_client_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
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

        int rpc_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "call") == 0)
                {
                    fn = &rpc_client_call;
                }
                else if (std::strcmp(key, "batch") == 0)
                {
                    fn = &rpc_client_batch;
                }
                else if (std::strcmp(key, "notify") == 0)
                {
                    fn = &rpc_client_notify;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &rpc_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_open") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
                        lua_pushboolean(L, state->closed.load() ? 0 : 1);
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

        int find_rpc_method(const RpcServerState& state, const std::string& name)
        {
            for (const auto& entry : state.methods)
            {
                if (entry.name == name)
                {
                    return entry.ref;
                }
            }
            return LUA_NOREF;
        }

        bool add_rpc_method(lua_State* L, RpcServerState& state, const std::string& name, int ref)
        {
            for (auto& entry : state.methods)
            {
                if (entry.name == name)
                {
                    unref_ref(L, entry.ref);
                    entry.ref = ref;
                    return true;
                }
            }
            RpcMethodEntry entry;
            entry.name = name;
            entry.ref = ref;
            state.methods.push_back(std::move(entry));
            return true;
        }

        bool remove_rpc_method(lua_State* L, RpcServerState& state, const std::string& name)
        {
            for (auto it = state.methods.begin(); it != state.methods.end(); ++it)
            {
                if (it->name == name)
                {
                    unref_ref(L, it->ref);
                    state.methods.erase(it);
                    return true;
                }
            }
            return false;
        }

        bool load_rpc_methods(lua_State* L, int index, RpcServerState& state)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            lua_getfield(L, index, "methods");
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            int table = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, table) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING || !lua_isfunction(L, -1))
                {
                    lua_pop(L, 3);
                    return false;
                }
                std::size_t len = 0;
                const char* name = lua_tolstring(L, -2, &len);
                lua_pushvalue(L, -1);
                int ref = luaL_ref(L, LUA_REGISTRYINDEX);
                add_rpc_method(L, state, std::string(name, len), ref);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            return true;
        }

        void push_rpc_context(lua_State* L, const RpcRequestData& data)
        {
            lua_createtable(L, 0, 4);
            push_string(L, data.method);
            lua_setfield(L, -2, "method");
            if (data.has_id)
            {
                json_to_lua(L, data.id);
            }
            else
            {
                lua_pushnil(L);
            }
            lua_setfield(L, -2, "id");

            lua_createtable(L, 0, data.headers ? static_cast<int>(data.headers->size()) : 0);
            if (data.headers)
            {
                for (const auto& entry : *data.headers)
                {
                    lua_pushlstring(L, entry.first.data(), entry.first.size());
                    push_string(L, entry.second);
                    lua_settable(L, -3);
                }
            }
            lua_setfield(L, -2, "headers");

            lua_createtable(L, 0, 2);
            push_string(L, data.remote_addr);
            lua_setfield(L, -2, "host");
            lua_pushinteger(L, static_cast<lua_Integer>(data.remote_port));
            lua_setfield(L, -2, "port");
            lua_setfield(L, -2, "peer");
        }

        struct RpcPendingItem
        {
            bool precomputed = false;
            bool has_id = false;
            json id;
            json response;
            std::shared_ptr<RpcRequestData> data;
        };

        struct RpcRequestState : std::enable_shared_from_this<RpcRequestState>, EventTargetBase
        {
            std::uint64_t request_id = 0;
            std::weak_ptr<Runtime> runtime;
            std::weak_ptr<RpcServerState> server;
            std::shared_ptr<HttpExchange> exchange;
            bool batch = false;
            bool finished = false;
            bool cancelled = false;
            std::vector<RpcPendingItem> items;
            std::size_t next_item = 0;
            json responses = json::array();
            std::weak_ptr<TaskState> current_task;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        RpcHandlerResponse make_rpc_handler_error_response(const json& id, long code, const std::string& message, const json* data)
        {
            RpcHandlerResponse out;
            out.status = 200;
            out.body = json_dump_safe(make_rpc_error(id, code, message, data));
            return out;
        }

        void cleanup_rpc_request(const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req)
            {
                return;
            }
            req->finished = true;
            if (auto server = req->server.lock())
            {
                server->active_requests.erase(req->request_id);
            }
            if (auto rt = req->runtime.lock())
            {
                rt->retire_event_target(req);
            }
            else
            {
                req->closed.store(true);
            }
            req->current_task.reset();
            req->exchange.reset();
            req->items.clear();
            req->responses.clear();
        }

        void cancel_rpc_request(lua_State* L, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req || req->finished)
            {
                return;
            }
            req->cancelled = true;
            if (auto task = req->current_task.lock())
            {
                task_cancel(L, task);
            }
            cleanup_rpc_request(req);
        }

        void cancel_rpc_requests_for_server(lua_State* L, RpcServerState& state)
        {
            std::vector<std::shared_ptr<RpcRequestState>> active;
            active.reserve(state.active_requests.size());
            for (auto& entry : state.active_requests)
            {
                if (auto req = entry.second.lock())
                {
                    active.push_back(std::move(req));
                }
            }
            state.active_requests.clear();
            for (auto& req : active)
            {
                cancel_rpc_request(L, req);
            }
        }

        void send_rpc_http_response(const std::shared_ptr<RpcRequestState>& req, int status, std::string body)
        {
            if (req->exchange)
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                req->exchange->send(status, headers, body);
            }
            cleanup_rpc_request(req);
        }

        RpcHandlerResponse build_rpc_handler_response(lua_State* co, const RpcServerState& state, const RpcRequestData& data)
        {
            RpcHandlerResponse out;
            out.status = 200;
            int results = lua_gettop(co);
            if (results >= 2 && lua_isnil(co, 1) && !lua_isnil(co, 2))
            {
                long code = -32603;
                std::string message;
                json detail;
                bool has_data = false;
                read_handler_error(co, 2, code, message, detail, has_data);
                out.body = json_dump_safe(make_rpc_error(data.id, code, message, has_data ? &detail : nullptr));
                return out;
            }

            json result = nullptr;
            if (results >= 1 && !lua_isnil(co, 1))
            {
                std::string error;
                if (!lua_to_json(co, 1, result, 0, error))
                {
                    if (state.expose_errors)
                    {
                        json detail = error;
                        out.body = json_dump_safe(make_rpc_error(data.id, -32603, "result is not serializable", &detail));
                    }
                    else
                    {
                        out.body = json_dump_safe(make_rpc_error(data.id, -32603, "internal error", nullptr));
                    }
                    return out;
                }
            }
            out.body = json_dump_safe(make_rpc_result(data.id, result));
            return out;
        }

        bool apply_rpc_item_response(const std::shared_ptr<RpcRequestState>& req, const RpcPendingItem& item, RpcHandlerResponse handler_response)
        {
            if (req->batch)
            {
                if (!item.has_id)
                {
                    return false;
                }
                if (handler_response.status != 200)
                {
                    req->responses.push_back(make_rpc_error(item.id, -32603, "handler unavailable", nullptr));
                    return false;
                }
                json item_response = json::parse(handler_response.body, nullptr, false);
                if (item_response.is_discarded())
                {
                    req->responses.push_back(make_rpc_error(item.id, -32603, "invalid handler response", nullptr));
                }
                else
                {
                    req->responses.push_back(std::move(item_response));
                }
                return false;
            }
            if (!item.has_id)
            {
                send_rpc_http_response(req, 204, std::string());
                return true;
            }
            send_rpc_http_response(req, handler_response.status, std::move(handler_response.body));
            return true;
        }

        void continue_rpc_request(lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req);

        void complete_rpc_handler_success(
            lua_State* L, lua_State* co, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!state || !req || req->finished || req->cancelled || req->next_item >= req->items.size())
            {
                return;
            }
            RpcPendingItem& item = req->items[req->next_item];
            if (!item.data)
            {
                return;
            }
            RpcHandlerResponse handler_response = build_rpc_handler_response(co, *state, *item.data);
            req->current_task.reset();
            if (apply_rpc_item_response(req, item, std::move(handler_response)))
            {
                return;
            }
            ++req->next_item;
            continue_rpc_request(L, state, req);
        }

        void complete_rpc_handler_error(
            lua_State* L, const std::string& message, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!state || !req || req->finished || req->cancelled || req->next_item >= req->items.size())
            {
                return;
            }
            RpcPendingItem& item = req->items[req->next_item];
            if (!item.data)
            {
                return;
            }
            std::string message_text = message.empty() ? "handler error" : message;
            report_callback_error(L, "rpc handler", message_text);
            RpcHandlerResponse handler_response;
            handler_response.status = 200;
            if (state->expose_errors)
            {
                json detail = message_text;
                handler_response.body = json_dump_safe(make_rpc_error(item.data->id, -32603, "internal error", &detail));
            }
            else
            {
                handler_response.body = json_dump_safe(make_rpc_error(item.data->id, -32603, "internal error", nullptr));
            }
            req->current_task.reset();
            if (apply_rpc_item_response(req, item, std::move(handler_response)))
            {
                return;
            }
            ++req->next_item;
            continue_rpc_request(L, state, req);
        }

        bool start_rpc_item_task(
            lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req, const RpcPendingItem& item,
            int handler_ref, RpcHandlerResponse& immediate)
        {
            std::shared_ptr<Runtime> rt = req->runtime.lock();
            if (!rt)
            {
                immediate.status = 503;
                immediate.body = "no runtime";
                return false;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, handler_ref);
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, top);
                immediate = make_rpc_handler_error_response(item.data->id, -32603, "internal error", nullptr);
                return false;
            }
            if (item.data->has_params)
            {
                if (!json_to_lua(L, item.data->params))
                {
                    lua_settop(L, top);
                    immediate = make_rpc_handler_error_response(item.data->id, -32603, "internal error", nullptr);
                    return false;
                }
            }
            else
            {
                lua_pushnil(L);
            }
            push_rpc_context(L, *item.data);

            std::shared_ptr<RpcServerState> state_keep = state;
            std::shared_ptr<RpcRequestState> req_keep = req;
            auto on_complete = [state_keep, req_keep](lua_State* L, lua_State* co) { complete_rpc_handler_success(L, co, state_keep, req_keep); };
            auto on_error = [state_keep, req_keep](lua_State* L, const std::string& message, const std::string&) {
                complete_rpc_handler_error(L, message, state_keep, req_keep);
            };
            auto task = rt->start_task(L, 2, on_complete, on_error);
            req->current_task = task;
            return true;
        }

        void continue_rpc_request(lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!state || !req || req->finished || req->cancelled)
            {
                return;
            }
            while (req->next_item < req->items.size())
            {
                RpcPendingItem& item = req->items[req->next_item];
                if (item.precomputed)
                {
                    if (req->batch)
                    {
                        req->responses.push_back(item.response);
                    }
                    ++req->next_item;
                    continue;
                }
                if (!item.data)
                {
                    ++req->next_item;
                    continue;
                }
                if (state->closed.load() || state->closing.load())
                {
                    RpcHandlerResponse immediate;
                    immediate.status = 503;
                    immediate.body = "server closed";
                    if (apply_rpc_item_response(req, item, std::move(immediate)))
                    {
                        return;
                    }
                    ++req->next_item;
                    continue;
                }
                int handler_ref = find_rpc_method(*state, item.data->method);
                if (handler_ref == LUA_NOREF || handler_ref == LUA_REFNIL)
                {
                    RpcHandlerResponse immediate = make_rpc_handler_error_response(item.data->id, -32601, "method not found", nullptr);
                    if (apply_rpc_item_response(req, item, std::move(immediate)))
                    {
                        return;
                    }
                    ++req->next_item;
                    continue;
                }
                RpcHandlerResponse immediate;
                if (start_rpc_item_task(L, state, req, item, handler_ref, immediate))
                {
                    return;
                }
                if (apply_rpc_item_response(req, item, std::move(immediate)))
                {
                    return;
                }
                ++req->next_item;
            }
            if (req->finished || req->cancelled)
            {
                return;
            }
            if (!req->batch)
            {
                send_rpc_http_response(req, 204, std::string());
                return;
            }
            if (req->responses.empty())
            {
                send_rpc_http_response(req, 204, std::string());
                return;
            }
            send_rpc_http_response(req, 200, json_dump_safe(req->responses));
        }

        std::shared_ptr<std::vector<std::pair<std::string, std::string>>> collect_rpc_headers(const HttpRequest& request)
        {
            auto request_headers = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
            request_headers->reserve(request.headers.size());
            for (const auto& entry : request.headers)
            {
                std::string name = entry.first;
                lowercase_string(name);
                request_headers->emplace_back(std::move(name), entry.second);
            }
            return request_headers;
        }

        void dispatch_rpc_http_owner(lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req || req->finished || req->cancelled)
            {
                return;
            }
            if (!state || !req->exchange)
            {
                cleanup_rpc_request(req);
                return;
            }
            req->request_id = state->next_request_id++;
            const HttpRequest& request = req->exchange->request();
            if (request.path != state->path)
            {
                send_rpc_http_response(req, 404, "not found");
                return;
            }

            if (state->max_body_bytes > 0 && request.body.size() > static_cast<std::size_t>(state->max_body_bytes))
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "request too large", nullptr)));
                return;
            }
            if (!valid_utf8(request.body))
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32700, "parse error", nullptr)));
                return;
            }

            json parsed = json::parse(request.body, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_array())
            {
                if (parsed.empty())
                {
                    send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "invalid request", nullptr)));
                    return;
                }
                if (parsed.size() > 1024)
                {
                    send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "batch is too large", nullptr)));
                    return;
                }
                auto request_headers = collect_rpc_headers(request);
                req->batch = true;
                req->items.reserve(parsed.size());
                for (const auto& item_json : parsed)
                {
                    RpcPendingItem item;
                    if (!item_json.is_object())
                    {
                        item.precomputed = true;
                        item.response = make_rpc_error(nullptr, -32600, "invalid request", nullptr);
                        req->items.push_back(std::move(item));
                        continue;
                    }
                    const bool has_id = item_json.contains("id");
                    json id = nullptr;
                    if (has_id)
                    {
                        id = item_json["id"];
                        if (!(id.is_null() || id.is_string() || id.is_number()))
                        {
                            item.precomputed = true;
                            item.response = make_rpc_error(nullptr, -32600, "invalid request", nullptr);
                            req->items.push_back(std::move(item));
                            continue;
                        }
                    }
                    const bool valid = item_json.contains("jsonrpc") && item_json["jsonrpc"].is_string()
                        && item_json["jsonrpc"].get<std::string>() == "2.0" && item_json.contains("method") && item_json["method"].is_string()
                        && !item_json["method"].get<std::string>().empty();
                    if (!valid)
                    {
                        item.precomputed = true;
                        item.response = make_rpc_error(has_id ? id : json(nullptr), -32600, "invalid request", nullptr);
                        req->items.push_back(std::move(item));
                        continue;
                    }
                    item.has_id = has_id;
                    item.id = id;
                    auto data = std::make_shared<RpcRequestData>();
                    data->method = item_json["method"].get<std::string>();
                    data->id = id;
                    data->has_id = has_id;
                    if (item_json.contains("params"))
                    {
                        data->params = item_json["params"];
                        data->has_params = true;
                    }
                    data->headers = request_headers;
                    data->remote_addr = request.remote_addr;
                    data->remote_port = request.remote_port;
                    item.data = std::move(data);
                    req->items.push_back(std::move(item));
                }
                state->active_requests[req->request_id] = req;
                continue_rpc_request(L, state, req);
                return;
            }
            if (parsed.is_discarded() || !parsed.is_object())
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32700, "parse error", nullptr)));
                return;
            }

            json id = nullptr;
            bool has_id = parsed.contains("id");
            if (has_id)
            {
                id = parsed["id"];
                if (!(id.is_null() || id.is_string() || id.is_number()))
                {
                    send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "invalid request", nullptr)));
                    return;
                }
            }

            bool valid = parsed.contains("jsonrpc") && parsed["jsonrpc"].is_string() && parsed["jsonrpc"].get<std::string>() == "2.0"
                && parsed.contains("method") && parsed["method"].is_string() && !parsed["method"].get<std::string>().empty();
            if (!valid)
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(has_id ? id : json(nullptr), -32600, "invalid request", nullptr)));
                return;
            }

            req->batch = false;
            RpcPendingItem item;
            item.has_id = has_id;
            item.id = id;
            auto data = std::make_shared<RpcRequestData>();
            data->method = parsed["method"].get<std::string>();
            data->id = id;
            data->has_id = has_id;
            if (parsed.contains("params"))
            {
                data->params = parsed["params"];
                data->has_params = true;
            }
            data->headers = collect_rpc_headers(request);
            data->remote_addr = request.remote_addr;
            data->remote_port = request.remote_port;
            item.data = std::move(data);
            req->items.push_back(std::move(item));
            state->active_requests[req->request_id] = req;
            continue_rpc_request(L, state, req);
        }

        bool RpcRequestState::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            std::shared_ptr<RpcRequestState> request = std::static_pointer_cast<RpcRequestState>(self);
            if (request->finished || request->cancelled || request->closed.load())
            {
                return true;
            }
            if (std::holds_alternative<RpcRequestDispatchEvent>(payload))
            {
                std::shared_ptr<RpcServerState> server = request->server.lock();
                if (!server)
                {
                    cleanup_rpc_request(request);
                    return true;
                }
                dispatch_rpc_http_owner(L, server, request);
                return true;
            }
            if (std::holds_alternative<RpcRequestCancelEvent>(payload))
            {
                cancel_rpc_request(L, request);
                return true;
            }
            return false;
        }

        int rpc_server_method(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t len = 0;
            const char* name = luaL_checklstring(L, 2, &len);
            std::string method(name != nullptr ? name : "", len);
            if (lua_is_removal_sentinel(L, 3))
            {
                remove_rpc_method(L, *state, method);
                lua_pushvalue(L, 1);
                return 1;
            }
            luaL_checktype(L, 3, LUA_TFUNCTION);
            lua_pushvalue(L, 3);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            add_rpc_method(L, *state, method, ref);
            lua_pushvalue(L, 1);
            return 1;
        }

        int rpc_server_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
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

        int rpc_server_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "method") == 0)
                {
                    fn = &rpc_server_method;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &rpc_server_close;
                }
                else if (std::strcmp(key, "port") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->bound_port));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "io_workers") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        const std::size_t count = state->server ? state->server->io_workers() : state->io_workers;
                        lua_pushinteger(L, static_cast<lua_Integer>(count));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "host") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        push_string(L, state->host);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_running") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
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

        int rpc_call_gc(lua_State* L)
        {
            return state_gc<RpcCallState>(L);
        }

        int rpc_client_gc(lua_State* L)
        {
            return state_gc<RpcClientState>(L);
        }

        int rpc_server_gc(lua_State* L)
        {
            return state_gc<RpcServerState>(L);
        }
    } // namespace

    void rpc_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.rpc.call") != 0)
        {
            lua_pushcclosure(L, &rpc_call_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rpc_call_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.rpc.client") != 0)
        {
            lua_pushcclosure(L, &rpc_client_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rpc_client_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.rpc.server") != 0)
        {
            lua_pushcclosure(L, &rpc_server_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rpc_server_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int rpc_client(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url = luaL_checklstring(L, 1, &url_len);
        std::string url_string(url, url_len);

        UrlParts parts;
        if (!parse_url_parts(url_string, parts) || (parts.scheme != "http" && parts.scheme != "https"))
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

        auto state = std::make_shared<RpcClientState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->url = url_string;
        if (lua_istable(L, 2))
        {
            read_nested_headers(L, 2, state->headers);
            state->timeout_ms = table_integer(L, 2, "timeout_ms", k_default_timeout_ms);
            state->verify_tls = table_bool(L, 2, "verify_tls", true);
            state->max_response_bytes = table_integer(L, 2, "max_response_bytes", k_default_response_bytes);
            if (state->max_response_bytes < 0)
            {
                state->max_response_bytes = k_default_response_bytes;
            }
            std::string http_version;
            if (table_string(L, 2, "http_version", http_version))
            {
                if (!valid_http_version(http_version))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->http_version = http_version;
            }
            table_string(L, 2, "proxy", state->proxy);
            table_string(L, 2, "ca_pem", state->ca_pem);
        }

        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.rpc.client");
        return 1;
    }

    int rpc_serve(lua_State* L)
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

        auto state = std::make_shared<RpcServerState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = host;
        if (state->host.empty())
        {
            state->host = k_loopback_host;
        }
        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("rpc", state->host, static_cast<uint16_t>(port));
            if (rt->push_existing_aux_endpoint(L, endpoint))
            {
                return 1;
            }
        }
        state->expose_errors = table_bool(L, options_index, "expose_errors", false);
        std::string io_workers = "1";
        if (!read_io_workers_option(L, options_index, io_workers))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        if (!load_rpc_methods(L, options_index, *state))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        std::string path;
        if (table_string(L, options_index, "path", path) && !path.empty())
        {
            if (path.front() != '/')
            {
                path.insert(path.begin(), '/');
            }
            state->path = path;
        }
        long max_body = table_integer(L, options_index, "max_body_bytes", k_default_max_body_bytes);
        state->max_body_bytes = max_body > 0 ? max_body : 0;
        state->handler_timeout_ms = table_integer(L, options_index, "handler_timeout_ms", k_handler_wait_ms);
        if (state->handler_timeout_ms < 0)
        {
            state->handler_timeout_ms = k_handler_wait_ms;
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

        HttpServerOptions server_options;
        server_options.max_body_bytes = state->max_body_bytes > 0 ? static_cast<std::size_t>(state->max_body_bytes) : 0;
        server_options.handler_timeout_ms = state->handler_timeout_ms;
        server_options.has_tls = tls;
        server_options.cert_pem = cert_pem;
        server_options.key_pem = key_pem;
        server_options.io_workers = io_workers;

        std::weak_ptr<RpcServerState> weak_state = state;
        auto server = std::make_shared<HttpServer>(rt->io_pool, server_options, [weak_state](std::shared_ptr<HttpExchange> exchange) {
            auto locked = weak_state.lock();
            if (!locked || locked->closed.load() || locked->closing.load())
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "server closed");
                return;
            }
            auto runtime = locked->runtime.lock();
            if (!runtime)
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "no runtime");
                return;
            }
            auto request = std::make_shared<RpcRequestState>();
            request->runtime = runtime;
            request->server = locked;
            request->exchange = exchange;
            if (!runtime->add_event_target(request))
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "server closed");
                return;
            }
            std::weak_ptr<Runtime> weak_runtime = runtime;
            std::weak_ptr<RpcRequestState> weak_request = request;
            auto cancel_callback = [weak_runtime, weak_request]() {
                auto owner = weak_runtime.lock();
                auto active = weak_request.lock();
                if (!owner || !active || owner->closed.load() || active->closed.load())
                {
                    return;
                }
                RpcRequestCancelEvent event;
                event.target = make_event_target(*active);
                owner->post_completion_event(make_stabilized_event(std::move(event)));
            };
            exchange->set_close_callback(cancel_callback);
            exchange->set_timeout_callback(cancel_callback);
            RpcRequestDispatchEvent dispatch_event;
            dispatch_event.target = make_event_target(*request);
            if (!runtime->post_event(make_stabilized_event(std::move(dispatch_event))))
            {
                runtime->retire_event_target(request);
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "runtime queue full");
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
        push_state_userdata(L, state, "selenite.rpc.server");
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_aux_endpoint(endpoint, state, luaL_ref(L, LUA_REGISTRYINDEX));
        }
        return 1;
    }
} // namespace selenite