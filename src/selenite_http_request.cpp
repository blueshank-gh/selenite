#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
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
    } // namespace net_detail

} // namespace selenite
