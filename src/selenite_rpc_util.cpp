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

#include "selenite_rpc_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace rpc_detail;

    namespace rpc_detail
    {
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
    } // namespace rpc_detail

    namespace rpc_detail
    {
        using UrlParts = ParsedHttpUrl;

        bool parse_url_parts(const std::string& url, UrlParts& out)
        {
            return parse_http_url(url, out);
        }
    } // namespace rpc_detail

    namespace rpc_detail
    {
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
    } // namespace rpc_detail

    namespace rpc_detail
    {
        std::size_t table_length(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            return static_cast<std::size_t>(lua_rawlen(L, index));
#else
            return static_cast<std::size_t>(lua_objlen(L, index));
#endif
        }
    } // namespace rpc_detail

    namespace rpc_detail
    {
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
    } // namespace rpc_detail

} // namespace selenite
