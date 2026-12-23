#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        namespace
        {
            bool is_cookie_header(const std::string& name)
            {
                static constexpr const char* lower = "cookie";
                if (name.size() != 6)
                {
                    return false;
                }
                for (std::size_t index = 0; index < 6; ++index)
                {
                    char c = name[index];
                    if (c >= 'A' && c <= 'Z')
                    {
                        c = static_cast<char>(c - 'A' + 'a');
                    }
                    if (c != lower[index])
                    {
                        return false;
                    }
                }
                return true;
            }
        } // namespace

        void parse_query_string(const std::string& query, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (query.empty())
            {
                return;
            }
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
            long long value = 0;
            lua_to_int64(L, lua_upvalueindex(1), value);
            return value;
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
            std::vector<std::pair<std::string, std::string>> entries;
            std::string decode_error;
            if (!parse_form_urlencoded(body, entries, decode_error))
            {
                lua_settop(L, 0);
                return push_body_helper_error(L, "invalid_form", decode_error);
            }
            lua_settop(L, 0);
            lua_createtable(L, 0, static_cast<int>(entries.size()));
            for (const auto& entry : entries)
            {
                push_string(L, entry.first);
                push_string(L, entry.second);
                lua_settable(L, -3);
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
            if (!data.protocol.empty())
            {
                push_string(L, data.protocol);
                lua_setfield(L, -2, "protocol");
            }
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

            auto push_cached_helper = [&](const char* cache_key, const char* field_name, lua_CFunction fn) {
                lua_getfield(L, LUA_REGISTRYINDEX, cache_key);
                push_lua_unsigned(L, static_cast<unsigned long long>(max_body_bytes));
                lua_pushvalue(L, -1);
                lua_rawget(L, -3);
                if (lua_isfunction(L, -1))
                {
                    lua_setfield(L, -4, field_name);
                    lua_pop(L, 2);
                    return;
                }
                lua_pop(L, 1);
                lua_pushvalue(L, -1);
                lua_pushcclosure(L, fn, 1);
                lua_rawset(L, -3);
                push_lua_unsigned(L, static_cast<unsigned long long>(max_body_bytes));
                lua_rawget(L, -2);
                lua_setfield(L, -3, field_name);
                lua_pop(L, 1);
            };
            push_cached_helper("selenite.http.request_json_fns", "json", &http_request_json);
            push_cached_helper("selenite.http.request_form_fns", "form", &http_request_form);
        }

        struct HttpRequestLazyBox
        {
            std::shared_ptr<HttpRequestData> data;
            long max_body_bytes = k_default_body_bytes;
        };

        int http_request_lazy_box_gc(lua_State* L)
        {
            HttpRequestLazyBox* box = static_cast<HttpRequestLazyBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HttpRequestLazyBox();
            }
            return 0;
        }

        void push_http_request_table_lazy(lua_State* L, const std::shared_ptr<HttpRequestData>& data, long max_body_bytes)
        {
            const int base = lua_gettop(L);
            const int req_index = base + 1;
            lua_createtable(L, 0, 0);

            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.request_lazy");
            lua_pushvalue(L, req_index);
            void* memory = new_userdata_box<HttpRequestLazyBox>(L, &simple_box_luau_dtor<HttpRequestLazyBox>);
            HttpRequestLazyBox* box = new (memory) HttpRequestLazyBox{};
            box->data = data;
            box->max_body_bytes = max_body_bytes;
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.request_lazy_box");
            lua_setmetatable(L, -2);
            lua_rawset(L, req_index + 1);
            lua_pop(L, 1);
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.request_table");
            lua_setmetatable(L, req_index);
        }

        int http_request_table_index(lua_State* L)
        {
            if (lua_type(L, 2) != LUA_TSTRING)
            {
                lua_pushnil(L);
                return 1;
            }
            const int top = lua_gettop(L);
            std::size_t key_length = 0;
            const char* key = lua_tolstring(L, 2, &key_length);
            if (key == nullptr)
            {
                lua_pushnil(L);
                return 1;
            }
            enum class LazyField
            {
                None,
                Method,
                Path,
                Body,
                ContentEncoding,
                HttpVersion,
                Protocol,
                Secure,
                Query,
                Params,
                Cookies,
                Peer,
                State,
                Json,
                Form,
                Headers
            };
            LazyField field = LazyField::None;
            if (key_length == 7 && std::memcmp(key, "headers", 7) == 0)
            {
                field = LazyField::Headers;
            }
            else if (key_length == 5 && std::memcmp(key, "query", 5) == 0)
            {
                field = LazyField::Query;
            }
            else if (key_length == 6 && std::memcmp(key, "params", 6) == 0)
            {
                field = LazyField::Params;
            }
            else if (key_length == 7 && std::memcmp(key, "cookies", 7) == 0)
            {
                field = LazyField::Cookies;
            }
            else if (key_length == 4 && std::memcmp(key, "peer", 4) == 0)
            {
                field = LazyField::Peer;
            }
            else if (key_length == 5 && std::memcmp(key, "state", 5) == 0)
            {
                field = LazyField::State;
            }
            else if (key_length == 4 && std::memcmp(key, "json", 4) == 0)
            {
                field = LazyField::Json;
            }
            else if (key_length == 4 && std::memcmp(key, "form", 4) == 0)
            {
                field = LazyField::Form;
            }
            else if (key_length == 6 && std::memcmp(key, "method", 6) == 0)
            {
                field = LazyField::Method;
            }
            else if (key_length == 4 && std::memcmp(key, "path", 4) == 0)
            {
                field = LazyField::Path;
            }
            else if (key_length == 4 && std::memcmp(key, "body", 4) == 0)
            {
                field = LazyField::Body;
            }
            else if (key_length == 16 && std::memcmp(key, "content_encoding", 16) == 0)
            {
                field = LazyField::ContentEncoding;
            }
            else if (key_length == 12 && std::memcmp(key, "http_version", 12) == 0)
            {
                field = LazyField::HttpVersion;
            }
            else if (key_length == 8 && std::memcmp(key, "protocol", 8) == 0)
            {
                field = LazyField::Protocol;
            }
            else if (key_length == 6 && std::memcmp(key, "secure", 6) == 0)
            {
                field = LazyField::Secure;
            }
            if (field == LazyField::None)
            {
                lua_pushnil(L);
                return 1;
            }

            HttpRequestLazyBox* box = nullptr;
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.request_lazy");
            if (lua_istable(L, -1))
            {
                lua_pushvalue(L, 1);
                lua_rawget(L, -2);
                if (void* raw = lua_touserdata(L, -1))
                {
                    if (lua_getmetatable(L, -1) != 0)
                    {
                        lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.request_lazy_box");
                        if (lua_rawequal(L, -1, -2) != 0)
                        {
                            box = static_cast<HttpRequestLazyBox*>(raw);
                        }
                        lua_pop(L, 2);
                    }
                }
            }
            lua_settop(L, top);
            if (box == nullptr || !box->data)
            {
                lua_pushnil(L);
                return 1;
            }
            const HttpRequestData& data = *box->data;

            auto cache_and_return = [&]() {
                lua_pushvalue(L, 2);
                lua_pushvalue(L, -2);
                lua_rawset(L, 1);
                return 1;
            };

            if (field == LazyField::Method)
            {
                push_string(L, data.method);
                return cache_and_return();
            }
            if (field == LazyField::Path)
            {
                push_string(L, data.path);
                return cache_and_return();
            }
            if (field == LazyField::Body)
            {
                push_string(L, data.body);
                return cache_and_return();
            }
            if (field == LazyField::ContentEncoding)
            {
                if (data.content_encoding.empty())
                {
                    lua_pushnil(L);
                    return 1;
                }
                push_string(L, data.content_encoding);
                return cache_and_return();
            }
            if (field == LazyField::HttpVersion)
            {
                push_string(L, data.version);
                return cache_and_return();
            }
            if (field == LazyField::Protocol)
            {
                if (data.protocol.empty())
                {
                    lua_pushnil(L);
                    return 1;
                }
                push_string(L, data.protocol);
                return cache_and_return();
            }
            if (field == LazyField::Secure)
            {
                lua_pushboolean(L, data.secure ? 1 : 0);
                return cache_and_return();
            }
            if (field == LazyField::Headers)
            {
                push_headers(L, data.headers);
                lua_pushvalue(L, -1);
                lua_setfield(L, 1, "headers");
                return 1;
            }
            if (field == LazyField::Query)
            {
                lua_createtable(L, 0, static_cast<int>(data.query.size()));
                for (const auto& entry : data.query)
                {
                    push_string(L, entry.second);
                    lua_setfield(L, -2, entry.first.c_str());
                }
                lua_pushvalue(L, -1);
                lua_setfield(L, 1, "query");
                return 1;
            }
            if (field == LazyField::Params)
            {
                lua_createtable(L, 0, static_cast<int>(data.path_params.size()));
                for (const auto& entry : data.path_params)
                {
                    push_string(L, entry.second);
                    lua_setfield(L, -2, entry.first.c_str());
                }
                lua_pushvalue(L, -1);
                lua_setfield(L, 1, "params");
                return 1;
            }
            if (field == LazyField::Cookies)
            {
                lua_createtable(L, 0, static_cast<int>(data.cookies.size()));
                for (const auto& entry : data.cookies)
                {
                    push_string(L, entry.second);
                    lua_setfield(L, -2, entry.first.c_str());
                }
                lua_pushvalue(L, -1);
                lua_setfield(L, 1, "cookies");
                return 1;
            }
            if (field == LazyField::Peer)
            {
                lua_createtable(L, 0, 2);
                push_string(L, data.remote_addr);
                lua_setfield(L, -2, "host");
                lua_pushinteger(L, static_cast<lua_Integer>(data.remote_port));
                lua_setfield(L, -2, "port");
                lua_pushvalue(L, -1);
                lua_setfield(L, 1, "peer");
                return 1;
            }
            if (field == LazyField::State)
            {
                lua_createtable(L, 0, 0);
                lua_pushvalue(L, -1);
                lua_setfield(L, 1, "state");
                return 1;
            }

            const bool is_json = field == LazyField::Json;
            const char* cache_key = is_json ? "selenite.http.request_json_fns" : "selenite.http.request_form_fns";
            const char* field_name = is_json ? "json" : "form";
            lua_CFunction fn = is_json ? &http_request_json : &http_request_form;
            lua_getfield(L, LUA_REGISTRYINDEX, cache_key);
            push_lua_unsigned(L, static_cast<unsigned long long>(box->max_body_bytes));
            lua_pushvalue(L, -1);
            lua_rawget(L, -3);
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                lua_pushvalue(L, -1);
                lua_pushcclosure(L, fn, 1);
                lua_rawset(L, -3);
                push_lua_unsigned(L, static_cast<unsigned long long>(box->max_body_bytes));
                lua_rawget(L, -2);
            }
            lua_pushvalue(L, -1);
            lua_setfield(L, 1, field_name);
            return 1;
        }

        void fill_http_request_data(const HttpRequest& request, HttpRequestData& data)
        {
            data.method = request.method;
            data.path = request.path;
            data.body = request.body;
            data.content_encoding = request.content_encoding;
            data.version = request.http_version;
            data.protocol = request.protocol;
            data.remote_addr = request.remote_addr;
            data.remote_port = request.remote_port;
            data.secure = request.secure;
            data.headers.reserve(request.headers.size());
            for (const auto& entry : request.headers)
            {
                data.headers.emplace_back(entry.first, entry.second);
                if (is_cookie_header(entry.first))
                {
                    parse_cookie_header(entry.second, data.cookies);
                }
            }
            parse_query_string(request.query, data.query);
        }

        void fill_http_request_data_move(HttpRequest& request, HttpRequestData& data)
        {
            data.method = request.method;
            data.path = std::move(request.path);
            data.body = std::move(request.body);
            data.content_encoding = std::move(request.content_encoding);
            data.version = request.http_version;
            data.protocol = request.protocol;
            data.remote_addr = std::move(request.remote_addr);
            data.remote_port = request.remote_port;
            data.secure = request.secure;
            data.headers = std::move(request.headers);
            for (const auto& entry : data.headers)
            {
                if (is_cookie_header(entry.first))
                {
                    parse_cookie_header(entry.second, data.cookies);
                }
            }
            parse_query_string(request.query, data.query);
            request.query.clear();
            request.target.clear();
        }
    } // namespace net_detail

} // namespace selenite
