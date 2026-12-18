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

namespace selenite
{
    namespace
    {
        using json = nlohmann::json;

        constexpr std::size_t k_nats_read_buffer = 65536;
        constexpr std::size_t k_nats_max_line = 65536;
        constexpr std::size_t k_nats_default_max_incoming_bytes = 8 * 1024 * 1024;
        constexpr std::size_t k_nats_max_headers = 64;
        constexpr std::size_t k_nats_max_header_block = 65536;
        constexpr long k_nats_default_connect_timeout_ms = 30000;
        constexpr long k_nats_default_request_timeout_ms = 5000;

        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        struct NatsClientState;
        struct NatsSubscription;
        struct NatsRequest;
        struct NatsFlush;
        struct NatsPull;
        struct NatsJsState;
        struct NatsKvState;
        struct NatsJsMessage;

        struct NatsSubscriptionBox
        {
            std::shared_ptr<NatsSubscription> sub;
        };

        struct NatsUrlParts
        {
            std::string scheme;
            std::string host;
            int port = 0;
        };

        struct NatsCompletion
        {
            enum class kind
            {
                none,
                response,
                error
            };

            kind type = kind::none;
            bool resumed = false;
            std::string subject;
            std::string reply;
            std::string payload;
            std::vector<std::pair<std::string, std::string>> headers;
            int status = 0;
            std::string error_code;
            std::string error_message;
        };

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

        bool parse_nats_url(const std::string& url, NatsUrlParts& out)
        {
            auto sep = url.find("://");
            if (sep == std::string::npos)
            {
                return false;
            }
            out.scheme = ascii_lower(url.substr(0, sep));
            if (out.scheme != "nats" && out.scheme != "tls")
            {
                return false;
            }
            std::size_t pos = sep + 3;
            std::size_t authority_end = url.find_first_of("/?#", pos);
            std::string authority = url.substr(pos, authority_end == std::string::npos ? std::string::npos : authority_end - pos);
            if (authority.empty())
            {
                return false;
            }

            if (authority[0] == '[')
            {
                auto close = authority.find(']');
                if (close == std::string::npos)
                {
                    return false;
                }
                out.host = authority.substr(1, close - 1);
                if (close + 1 < authority.size() && authority[close + 1] == ':')
                {
                    out.port = std::atoi(authority.c_str() + close + 2);
                }
            }
            else
            {
                auto colon = authority.find(':');
                if (colon != std::string::npos && authority.find(':', colon + 1) == std::string::npos)
                {
                    out.host = authority.substr(0, colon);
                    out.port = std::atoi(authority.c_str() + colon + 1);
                }
                else
                {
                    out.host = authority;
                }
            }

            if (out.host.empty())
            {
                return false;
            }
            if (out.port <= 0 || out.port > 65535)
            {
                out.port = 4222;
            }
            return true;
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

        void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        void push_nats_error(lua_State* L, const std::string& code, const std::string& message, std::uint64_t handle)
        {
            lua_createtable(L, 0, 4);
            push_string(L, code);
            lua_setfield(L, -2, "code");
            push_string(L, message);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "nats");
            lua_setfield(L, -2, "module");
            lua_pushinteger(L, static_cast<lua_Integer>(handle));
            lua_setfield(L, -2, "handle");
        }

        void push_header_table(lua_State* L, const std::vector<std::pair<std::string, std::string>>& headers);

        void push_nats_response(lua_State* L, const NatsCompletion& completion)
        {
            lua_createtable(L, 0, 5);
            push_string(L, completion.subject);
            lua_setfield(L, -2, "subject");
            push_string(L, completion.reply);
            lua_setfield(L, -2, "reply");
            push_string(L, completion.payload);
            lua_setfield(L, -2, "data");
            push_header_table(L, completion.headers);
            lua_setfield(L, -2, "headers");
            lua_pushinteger(L, static_cast<lua_Integer>(completion.status));
            lua_setfield(L, -2, "status");
        }

        std::string header_value(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name)
        {
            std::string wanted = ascii_lower(name);
            for (const auto& entry : headers)
            {
                if (ascii_lower(entry.first) == wanted)
                {
                    return entry.second;
                }
            }
            return std::string();
        }

        bool header_present(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name)
        {
            std::string wanted = ascii_lower(name);
            for (const auto& entry : headers)
            {
                if (ascii_lower(entry.first) == wanted)
                {
                    return true;
                }
            }
            return false;
        }

        void push_header_table(lua_State* L, const std::vector<std::pair<std::string, std::string>>& headers)
        {
            lua_createtable(L, 0, static_cast<int>(headers.size()));
            for (const auto& entry : headers)
            {
                push_string(L, entry.second);
                lua_setfield(L, -2, entry.first.c_str());
            }
        }

        bool valid_header_name(const char* name, std::size_t length);
        bool valid_header_value(const char* value, std::size_t length);

        bool parse_raw_headers(const std::string& raw, std::vector<std::pair<std::string, std::string>>& headers, int& status)
        {
            headers.clear();
            status = 0;
            std::size_t offset = 0;
            bool first_line = true;
            while (offset < raw.size())
            {
                std::size_t crlf = raw.find("\r\n", offset);
                std::string line;
                if (crlf == std::string::npos)
                {
                    line = raw.substr(offset);
                    offset = raw.size();
                }
                else
                {
                    line = raw.substr(offset, crlf - offset);
                    offset = crlf + 2;
                }
                if (line.empty())
                {
                    if (first_line)
                    {
                        return false;
                    }
                    return true;
                }
                if (first_line)
                {
                    first_line = false;
                    if (line.rfind("NATS/1.0", 0) != 0)
                    {
                        return false;
                    }
                    std::size_t pos = line.find(' ');
                    while (pos != std::string::npos && pos < line.size())
                    {
                        std::size_t start = line.find_first_not_of(' ', pos);
                        if (start == std::string::npos)
                        {
                            break;
                        }
                        std::size_t end = line.find(' ', start);
                        std::string token = line.substr(start, end == std::string::npos ? std::string::npos : end - start);
                        if (token.size() == 3 && token[0] >= '1' && token[0] <= '9' && token[1] >= '0' && token[1] <= '9' && token[2] >= '0'
                            && token[2] <= '9')
                        {
                            status = std::atoi(token.c_str());
                            break;
                        }
                        pos = end;
                    }
                    continue;
                }
                std::size_t colon = line.find(':');
                if (colon == std::string::npos || colon == 0)
                {
                    return false;
                }
                std::size_t key_end = colon;
                while (key_end > 0 && (line[key_end - 1] == ' ' || line[key_end - 1] == '\t'))
                {
                    --key_end;
                }
                std::size_t value_start = colon + 1;
                while (value_start < line.size() && (line[value_start] == ' ' || line[value_start] == '\t'))
                {
                    ++value_start;
                }
                if (!valid_header_name(line.data(), key_end) || !valid_header_value(line.data() + value_start, line.size() - value_start))
                {
                    return false;
                }
                headers.emplace_back(line.substr(0, key_end), line.substr(value_start));
                if (headers.size() > k_nats_max_headers)
                {
                    return false;
                }
            }
            return false;
        }

        bool valid_header_name(const char* name, std::size_t length)
        {
            if (length == 0)
            {
                return false;
            }
            for (std::size_t i = 0; i < length; ++i)
            {
                unsigned char c = static_cast<unsigned char>(name[i]);
                bool token = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '!' || c == '#' || c == '$'
                    || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' || c == '-' || c == '.' || c == '^' || c == '_' || c == '`'
                    || c == '|' || c == '~';
                if (!token)
                {
                    return false;
                }
            }
            return true;
        }

        bool valid_header_value(const char* value, std::size_t length)
        {
            for (std::size_t i = 0; i < length; ++i)
            {
                unsigned char c = static_cast<unsigned char>(value[i]);
                if (c == '\r' || c == '\n' || c == '\0' || (c < 0x20 && c != '\t') || c == 0x7f)
                {
                    return false;
                }
            }
            return true;
        }

        std::string build_header_block(lua_State* L, int index, bool& ok)
        {
            ok = true;
            std::string block = "NATS/1.0\r\n";
            if (!lua_istable(L, index))
            {
                return std::string();
            }
            std::size_t count = 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (++count > k_nats_max_headers)
                {
                    lua_pop(L, 2);
                    ok = false;
                    return std::string();
                }
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    ok = false;
                    return std::string();
                }
                std::size_t key_len = 0;
                const char* key = lua_tolstring(L, -2, &key_len);
                std::size_t value_len = 0;
                const char* value = nullptr;
                if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER)
                {
                    value = lua_tolstring(L, -1, &value_len);
                }
                if (key == nullptr || value == nullptr || !valid_header_name(key, key_len) || !valid_header_value(value, value_len))
                {
                    lua_pop(L, 2);
                    ok = false;
                    return std::string();
                }
                block.append(key, key_len);
                block.append(": ");
                block.append(value, value_len);
                block.append("\r\n");
                if (block.size() > k_nats_max_header_block)
                {
                    lua_pop(L, 2);
                    ok = false;
                    return std::string();
                }
                lua_pop(L, 1);
            }
            block.append("\r\n");
            return block;
        }

        bool json_lua_to_json(lua_State* L, int index, json& out, int depth, std::string& error)
        {
            if (index < 0)
            {
                index = lua_gettop(L) + index + 1;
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
                    const double value = static_cast<double>(lua_tonumber(L, index));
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
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, index, &length);
                    out = std::string(value != nullptr ? value : "", length);
                    return true;
                }
                case LUA_TTABLE:
                    break;
                default:
                    error = "unsupported value";
                    return false;
            }

            if (depth >= 128)
            {
                error = "table nesting too deep";
                return false;
            }

            bool array_like = true;
            std::vector<long long> keys;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) == LUA_TNUMBER)
                {
                    const double key = static_cast<double>(lua_tonumber(L, -2));
                    if (key >= 1.0 && key <= 9007199254740992.0 && key == std::floor(key))
                    {
                        keys.push_back(static_cast<long long>(key));
                    }
                    else
                    {
                        array_like = false;
                    }
                }
                else
                {
                    array_like = false;
                }
                lua_pop(L, 1);
            }
            if (array_like && !keys.empty())
            {
                std::sort(keys.begin(), keys.end());
                for (std::size_t i = 0; i < keys.size(); ++i)
                {
                    if (keys[i] != static_cast<long long>(i + 1))
                    {
                        array_like = false;
                        break;
                    }
                }
            }

            if (array_like && !keys.empty())
            {
                json array = json::array();
                for (std::size_t i = 1; i <= keys.size(); ++i)
                {
                    lua_rawgeti(L, index, static_cast<int>(i));
                    json value;
                    bool ok = json_lua_to_json(L, -1, value, depth + 1, error);
                    lua_pop(L, 1);
                    if (!ok)
                    {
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
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    error = "object keys must be strings";
                    return false;
                }
                std::size_t key_length = 0;
                const char* key_value = lua_tolstring(L, -2, &key_length);
                std::string key(key_value != nullptr ? key_value : "", key_length);
                json value;
                bool ok = json_lua_to_json(L, -1, value, depth + 1, error);
                if (!ok)
                {
                    lua_pop(L, 2);
                    return false;
                }
                object[key] = std::move(value);
                lua_pop(L, 1);
            }
            out = std::move(object);
            return true;
        }

        bool json_to_lua_value(lua_State* L, const json& value, int depth, std::string& error)
        {
            if (depth > 128)
            {
                error = "json nesting too deep";
                return false;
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
                const unsigned long long number = value.get<unsigned long long>();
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
                const long long number = value.get<long long>();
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
                int table = lua_gettop(L);
                int position = 1;
                for (const auto& item : value)
                {
                    if (!json_to_lua_value(L, item, depth + 1, error))
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    lua_rawseti(L, table, position++);
                }
                return true;
            }
            if (value.is_object())
            {
                lua_createtable(L, 0, static_cast<int>(value.size()));
                int table = lua_gettop(L);
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    lua_pushlstring(L, it.key().data(), it.key().size());
                    if (!json_to_lua_value(L, it.value(), depth + 1, error))
                    {
                        lua_pop(L, 2);
                        return false;
                    }
                    lua_settable(L, table);
                }
                return true;
            }
            error = "unsupported json value";
            return false;
        }

        void push_api_error(lua_State* L, const json& error)
        {
            lua_createtable(L, 0, 6);
            lua_pushstring(L, "api_error");
            lua_setfield(L, -2, "code");
            std::string description = "jetstream api error";
            if (error.is_object())
            {
                auto found = error.find("description");
                if (found != error.end() && found->is_string())
                {
                    description = found->get<std::string>();
                }
            }
            push_string(L, description);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "nats");
            lua_setfield(L, -2, "module");
            if (error.is_object())
            {
                auto code = error.find("code");
                if (code != error.end() && code->is_number())
                {
                    lua_pushinteger(L, static_cast<lua_Integer>(code->get<long long>()));
                    lua_setfield(L, -2, "api_code");
                }
                auto err_code = error.find("err_code");
                if (err_code != error.end() && err_code->is_number())
                {
                    lua_pushinteger(L, static_cast<lua_Integer>(err_code->get<long long>()));
                    lua_setfield(L, -2, "api_error_code");
                }
                auto type = error.find("type");
                if (type != error.end() && type->is_string())
                {
                    push_string(L, type->get<std::string>());
                    lua_setfield(L, -2, "api_type");
                }
            }
        }

        std::vector<std::string> split_spaces(const std::string& line)
        {
            std::vector<std::string> out;
            std::size_t i = 0;
            while (i < line.size())
            {
                while (i < line.size() && line[i] == ' ')
                {
                    ++i;
                }
                std::size_t start = i;
                while (i < line.size() && line[i] != ' ')
                {
                    ++i;
                }
                if (i > start)
                {
                    out.push_back(line.substr(start, i - start));
                }
            }
            return out;
        }

        bool has_control_or_space(const std::string& value)
        {
            for (unsigned char c : value)
            {
                if (c <= 0x20 || c == 0x7F)
                {
                    return true;
                }
            }
            return false;
        }

        bool valid_subject_token(const std::string& subject)
        {
            return !subject.empty() && !has_control_or_space(subject);
        }

        bool valid_literal_token(const std::string& token)
        {
            if (!valid_subject_token(token))
            {
                return false;
            }
            for (char c : token)
            {
                if (c == '.' || c == '*' || c == '>')
                {
                    return false;
                }
            }
            return true;
        }

        bool valid_literal_subject(const std::string& subject)
        {
            if (!valid_subject_token(subject))
            {
                return false;
            }
            bool last_dot = true;
            for (char c : subject)
            {
                if (c == '.')
                {
                    if (last_dot)
                    {
                        return false;
                    }
                    last_dot = true;
                }
                else
                {
                    if (c == '*' || c == '>')
                    {
                        return false;
                    }
                    last_dot = false;
                }
            }
            return !last_dot;
        }

        bool fill_secure_random(unsigned char* out, std::size_t length)
        {
            if (length == 0)
            {
                return true;
            }
#if SELENITE_ENABLE_SODIUM
            static std::once_flag init_flag;
            std::call_once(init_flag, []() { sodium_init(); });
            randombytes_buf(out, length);
            return true;
#elif defined(_WIN32)
            return BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(out), static_cast<ULONG>(length), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
            std::random_device source;
            for (std::size_t i = 0; i < length; ++i)
            {
                out[i] = static_cast<unsigned char>(source());
            }
            return true;
#endif
        }

        std::string random_token()
        {
            unsigned char bytes[16] = {};
            if (!fill_secure_random(bytes, sizeof(bytes)))
            {
                return std::string();
            }
            static const char* hex = "0123456789ABCDEF";
            std::string out;
            out.reserve(sizeof(bytes) * 2);
            for (unsigned char byte : bytes)
            {
                out.push_back(hex[byte >> 4]);
                out.push_back(hex[byte & 0x0F]);
            }
            return out;
        }

        constexpr unsigned char k_nkey_seed_prefix = 18 << 3;
        constexpr unsigned char k_nkey_user_prefix = 20 << 3;

        std::uint16_t nkeys_crc16(const unsigned char* data, std::size_t length)
        {
            std::uint16_t crc = 0;
            for (std::size_t i = 0; i < length; ++i)
            {
                crc ^= static_cast<std::uint16_t>(data[i]) << 8;
                for (int bit = 0; bit < 8; ++bit)
                {
                    if ((crc & 0x8000) != 0)
                    {
                        crc = static_cast<std::uint16_t>((crc << 1) ^ 0x1021);
                    }
                    else
                    {
                        crc = static_cast<std::uint16_t>(crc << 1);
                    }
                }
            }
            return crc;
        }

        int nkeys_base32_value(char c)
        {
            if (c >= 'A' && c <= 'Z')
            {
                return c - 'A';
            }
            if (c >= '2' && c <= '7')
            {
                return c - '2' + 26;
            }
            return -1;
        }

        bool nkeys_base32_decode(const std::string& text, std::vector<unsigned char>& out)
        {
            out.clear();
            out.reserve(text.size() * 5 / 8);
            std::uint32_t buffer = 0;
            int bits = 0;
            for (char c : text)
            {
                if (c == '\r' || c == '\n' || c == ' ' || c == '\t')
                {
                    continue;
                }
                int value = nkeys_base32_value(c);
                if (value < 0)
                {
                    return false;
                }
                buffer = (buffer << 5) | static_cast<std::uint32_t>(value);
                bits += 5;
                if (bits >= 8)
                {
                    bits -= 8;
                    out.push_back(static_cast<unsigned char>((buffer >> bits) & 0xFF));
                }
            }
            if (bits >= 5)
            {
                return false;
            }
            if (bits > 0)
            {
                std::uint32_t mask = (1u << bits) - 1u;
                if ((buffer & mask) != 0)
                {
                    return false;
                }
            }
            return true;
        }

        std::string nkeys_base32_encode(const unsigned char* data, std::size_t length)
        {
            static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
            std::string out;
            out.reserve((length * 8 + 4) / 5);
            std::uint32_t buffer = 0;
            int bits = 0;
            for (std::size_t i = 0; i < length; ++i)
            {
                buffer = (buffer << 8) | data[i];
                bits += 8;
                while (bits >= 5)
                {
                    bits -= 5;
                    out.push_back(alphabet[(buffer >> bits) & 31u]);
                }
            }
            if (bits > 0)
            {
                out.push_back(alphabet[(buffer << (5 - bits)) & 31u]);
            }
            return out;
        }

        std::string nkeys_encode_public(unsigned char prefix, const std::array<unsigned char, 32>& key)
        {
            std::vector<unsigned char> raw;
            raw.reserve(35);
            raw.push_back(prefix);
            raw.insert(raw.end(), key.begin(), key.end());
            std::uint16_t crc = nkeys_crc16(raw.data(), raw.size());
            raw.push_back(static_cast<unsigned char>(crc & 0xFF));
            raw.push_back(static_cast<unsigned char>((crc >> 8) & 0xFF));
            return nkeys_base32_encode(raw.data(), raw.size());
        }

        bool nkeys_validate_public(const std::string& text)
        {
            std::vector<unsigned char> raw;
            if (!nkeys_base32_decode(text, raw) || raw.size() != 35)
            {
                return false;
            }
            std::uint16_t expected = static_cast<std::uint16_t>(raw[33]) | (static_cast<std::uint16_t>(raw[34]) << 8);
            if (nkeys_crc16(raw.data(), 33) != expected)
            {
                return false;
            }
            return raw[0] == k_nkey_user_prefix;
        }

        bool ed25519_public_from_seed(const std::array<unsigned char, 32>& seed, std::array<unsigned char, 32>& public_key)
        {
#if SELENITE_ENABLE_SODIUM
            std::array<unsigned char, 64> secret_key{};
            if (crypto_sign_seed_keypair(public_key.data(), secret_key.data(), seed.data()) != 0)
            {
                sodium_memzero(secret_key.data(), secret_key.size());
                return false;
            }
            sodium_memzero(secret_key.data(), secret_key.size());
            return true;
#elif SELENITE_ENABLE_TLS
            EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
            if (key == nullptr)
            {
                return false;
            }
            std::size_t length = public_key.size();
            bool ok = EVP_PKEY_get_raw_public_key(key, public_key.data(), &length) == 1 && length == public_key.size();
            EVP_PKEY_free(key);
            return ok;
#else
            (void)seed;
            (void)public_key;
            return false;
#endif
        }

        bool ed25519_sign(const std::array<unsigned char, 32>& seed, const std::string& message, std::array<unsigned char, 64>& signature)
        {
#if SELENITE_ENABLE_SODIUM
            std::array<unsigned char, 32> public_key{};
            std::array<unsigned char, 64> secret_key{};
            if (crypto_sign_seed_keypair(public_key.data(), secret_key.data(), seed.data()) != 0)
            {
                sodium_memzero(secret_key.data(), secret_key.size());
                return false;
            }
            unsigned long long written = 0;
            bool ok = crypto_sign_detached(
                          signature.data(), &written, reinterpret_cast<const unsigned char*>(message.data()),
                          static_cast<unsigned long long>(message.size()), secret_key.data())
                    == 0
                && written == signature.size();
            sodium_memzero(secret_key.data(), secret_key.size());
            return ok;
#elif SELENITE_ENABLE_TLS
            EVP_PKEY* key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
            if (key == nullptr)
            {
                return false;
            }
            EVP_MD_CTX* ctx = EVP_MD_CTX_new();
            bool ok = false;
            if (ctx != nullptr)
            {
                std::size_t length = signature.size();
                if (EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1
                    && EVP_DigestSign(ctx, signature.data(), &length, reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1)
                {
                    ok = length == signature.size();
                }
                EVP_MD_CTX_free(ctx);
            }
            EVP_PKEY_free(key);
            return ok;
#else
            (void)seed;
            (void)message;
            (void)signature;
            return false;
#endif
        }

        std::string base64url_encode_nopad(const unsigned char* data, std::size_t length)
        {
            static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
            std::string out;
            out.reserve((length * 4 + 2) / 3);
            std::size_t i = 0;
            while (i + 3 <= length)
            {
                std::uint32_t value = (static_cast<std::uint32_t>(data[i]) << 16) | (static_cast<std::uint32_t>(data[i + 1]) << 8) | data[i + 2];
                out.push_back(alphabet[(value >> 18) & 63u]);
                out.push_back(alphabet[(value >> 12) & 63u]);
                out.push_back(alphabet[(value >> 6) & 63u]);
                out.push_back(alphabet[value & 63u]);
                i += 3;
            }
            if (i < length)
            {
                std::uint32_t value = static_cast<std::uint32_t>(data[i]) << 16;
                bool second = i + 1 < length;
                if (second)
                {
                    value |= static_cast<std::uint32_t>(data[i + 1]) << 8;
                }
                out.push_back(alphabet[(value >> 18) & 63u]);
                out.push_back(alphabet[(value >> 12) & 63u]);
                if (second)
                {
                    out.push_back(alphabet[(value >> 6) & 63u]);
                }
            }
            return out;
        }

        std::string base64url_encode_padded(const unsigned char* data, std::size_t length)
        {
            std::string out = base64url_encode_nopad(data, length);
            while ((out.size() & 3u) != 0)
            {
                out.push_back('=');
            }
            return out;
        }

        int base64_any_value(char c)
        {
            if (c >= 'A' && c <= 'Z')
            {
                return c - 'A';
            }
            if (c >= 'a' && c <= 'z')
            {
                return c - 'a' + 26;
            }
            if (c >= '0' && c <= '9')
            {
                return c - '0' + 52;
            }
            if (c == '+' || c == '-')
            {
                return 62;
            }
            if (c == '/' || c == '_')
            {
                return 63;
            }
            return -1;
        }

        bool base64_decode_any(const std::string& text, std::string& out)
        {
            out.clear();
            out.reserve(text.size() * 3 / 4);
            std::uint32_t buffer = 0;
            int bits = 0;
            for (char c : text)
            {
                if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t')
                {
                    continue;
                }
                int value = base64_any_value(c);
                if (value < 0)
                {
                    return false;
                }
                buffer = (buffer << 6) | static_cast<std::uint32_t>(value);
                bits += 6;
                if (bits >= 8)
                {
                    bits -= 8;
                    out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
                }
            }
            return true;
        }

        std::array<unsigned char, 32> sha256_digest(const unsigned char* data, std::size_t length)
        {
            static const std::uint32_t k[64] = {
                0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
                0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
                0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
                0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
                0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
                0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
                0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
            };
            auto rotr = [](std::uint32_t value, unsigned bits) { return (value >> bits) | (value << (32 - bits)); };
            std::uint32_t h[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
            auto process_block = [&](const unsigned char* block) {
                std::uint32_t w[64] = {};
                for (int i = 0; i < 16; ++i)
                {
                    const unsigned char* p = block + i * 4;
                    w[i] = (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16)
                        | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
                }
                for (int i = 16; i < 64; ++i)
                {
                    std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }
                std::uint32_t a = h[0];
                std::uint32_t b = h[1];
                std::uint32_t c = h[2];
                std::uint32_t d = h[3];
                std::uint32_t e = h[4];
                std::uint32_t f = h[5];
                std::uint32_t g = h[6];
                std::uint32_t hh = h[7];
                for (int i = 0; i < 64; ++i)
                {
                    std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                    std::uint32_t ch = (e & f) ^ ((~e) & g);
                    std::uint32_t temp1 = hh + s1 + ch + k[i] + w[i];
                    std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                    std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                    std::uint32_t temp2 = s0 + maj;
                    hh = g;
                    g = f;
                    f = e;
                    e = d + temp1;
                    d = c;
                    c = b;
                    b = a;
                    a = temp1 + temp2;
                }
                h[0] += a;
                h[1] += b;
                h[2] += c;
                h[3] += d;
                h[4] += e;
                h[5] += f;
                h[6] += g;
                h[7] += hh;
            };
            std::size_t offset = 0;
            while (length - offset >= 64)
            {
                process_block(data + offset);
                offset += 64;
            }
            unsigned char tail[128] = {};
            const std::size_t remaining = length - offset;
            if (remaining > 0)
            {
                std::memcpy(tail, data + offset, remaining);
            }
            tail[remaining] = 0x80;
            const std::size_t tail_size = remaining < 56 ? 64 : 128;
            const std::uint64_t bits = static_cast<std::uint64_t>(length) * 8u;
            for (int i = 0; i < 8; ++i)
            {
                tail[tail_size - 1 - static_cast<std::size_t>(i)] = static_cast<unsigned char>((bits >> (i * 8)) & 0xFF);
            }
            process_block(tail);
            if (tail_size == 128)
            {
                process_block(tail + 64);
            }
            std::array<unsigned char, 32> digest{};
            for (int i = 0; i < 8; ++i)
            {
                digest[i * 4] = static_cast<unsigned char>((h[i] >> 24) & 0xFF);
                digest[i * 4 + 1] = static_cast<unsigned char>((h[i] >> 16) & 0xFF);
                digest[i * 4 + 2] = static_cast<unsigned char>((h[i] >> 8) & 0xFF);
                digest[i * 4 + 3] = static_cast<unsigned char>(h[i] & 0xFF);
            }
            return digest;
        }

        std::string trim_ascii(const std::string& value)
        {
            std::size_t start = 0;
            while (start < value.size() && (value[start] == ' ' || value[start] == '\t' || value[start] == '\r' || value[start] == '\n'))
            {
                ++start;
            }
            std::size_t end = value.size();
            while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r' || value[end - 1] == '\n'))
            {
                --end;
            }
            return value.substr(start, end - start);
        }

        void secure_zero_memory(void* data, std::size_t length)
        {
            if (data == nullptr || length == 0)
            {
                return;
            }
            volatile unsigned char* bytes = static_cast<volatile unsigned char*>(data);
            for (std::size_t i = 0; i < length; ++i)
            {
                bytes[i] = 0;
            }
        }

        void secure_zero_string(std::string& value)
        {
            if (!value.empty())
            {
                secure_zero_memory(&value[0], value.size());
            }
            value.clear();
        }

        struct SecretWipe
        {
            std::string* values[6] = {};

            ~SecretWipe()
            {
                for (std::string* value : values)
                {
                    if (value != nullptr)
                    {
                        secure_zero_string(*value);
                    }
                }
            }
        };

        struct SecureVectorWipe
        {
            std::vector<unsigned char>& data;

            ~SecureVectorWipe()
            {
                if (!data.empty())
                {
                    secure_zero_memory(data.data(), data.size());
                }
            }
        };

        bool creds_marker_line(const std::string& line, const std::string& marker)
        {
            return line.size() >= marker.size() + 10 && line.compare(0, 5, "-----") == 0 && line.compare(line.size() - 5, 5, "-----") == 0
                && line.find(marker) != std::string::npos;
        }

        bool extract_creds_block(const std::string& text, const std::string& begin_marker, const std::string& end_marker, std::string& out)
        {
            out.clear();
            std::size_t offset = 0;
            bool in_block = false;
            while (offset <= text.size())
            {
                std::size_t line_end = text.find('\n', offset);
                std::string line = text.substr(offset, line_end == std::string::npos ? std::string::npos : line_end - offset);
                line = trim_ascii(line);
                if (!in_block)
                {
                    if (creds_marker_line(line, begin_marker))
                    {
                        in_block = true;
                    }
                }
                else if (creds_marker_line(line, end_marker))
                {
                    return !out.empty();
                }
                else if (!line.empty())
                {
                    for (char c : line)
                    {
                        if (c != ' ' && c != '\t' && c != '\r')
                        {
                            out.push_back(c);
                        }
                    }
                }
                if (line_end == std::string::npos)
                {
                    break;
                }
                offset = line_end + 1;
            }
            out.clear();
            return false;
        }

        bool parse_nats_creds(const std::string& creds, std::string& jwt_out, std::string& seed_out)
        {
            return extract_creds_block(creds, "BEGIN NATS USER JWT", "END NATS USER JWT", jwt_out)
                && extract_creds_block(creds, "BEGIN USER NKEY SEED", "END USER NKEY SEED", seed_out);
        }

        bool nkeys_decode_seed(const std::string& text, std::array<unsigned char, 32>& seed, std::string& public_key)
        {
            std::vector<unsigned char> raw;
            if (!nkeys_base32_decode(text, raw) || raw.size() != 36)
            {
                return false;
            }
            SecureVectorWipe raw_wipe{ raw };
            std::uint16_t expected = static_cast<std::uint16_t>(raw[34]) | (static_cast<std::uint16_t>(raw[35]) << 8);
            if (nkeys_crc16(raw.data(), 34) != expected)
            {
                return false;
            }
            if ((raw[0] & 0xF8) != k_nkey_seed_prefix || (raw[1] & 0x07) != 0)
            {
                return false;
            }
            unsigned char prefix = static_cast<unsigned char>(((raw[0] & 0x07) << 5) | ((raw[1] & 0xF8) >> 3));
            if (prefix != k_nkey_user_prefix || raw[0] != (k_nkey_seed_prefix | (prefix >> 5)))
            {
                return false;
            }
            std::copy(raw.begin() + 2, raw.begin() + 34, seed.begin());
            std::array<unsigned char, 32> derived{};
            if (!ed25519_public_from_seed(seed, derived))
            {
                return false;
            }
            public_key = nkeys_encode_public(k_nkey_user_prefix, derived);
            return true;
        }

        bool ed25519_available()
        {
            return SELENITE_ENABLE_SODIUM || SELENITE_ENABLE_TLS;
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

        struct NatsSubscription
        {
            std::uint64_t id = 0;
            std::uint64_t sid = 0;
            std::string subject;
            std::string queue;
            int on_message_ref = LUA_NOREF;
            int self_ref = LUA_NOREF;
            bool active = true;
            bool jetstream = false;
            std::string kv_prefix;
            std::weak_ptr<NatsClientState> client;
        };

        void push_subscription_userdata(lua_State* L, const std::shared_ptr<NatsSubscription>& sub)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(NatsSubscriptionBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(NatsSubscriptionBox));
#endif
            new (memory) NatsSubscriptionBox{ sub };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.subscription");
            lua_setmetatable(L, -2);
            sub->self_ref = register_self_reference(L, -1, true);
        }

        struct NatsIoRoute
        {
            bool is_request = false;
            std::weak_ptr<NatsRequest> request;
            std::weak_ptr<NatsPull> pull;
        };

        void dispatch_request_completion(lua_State* L, const std::shared_ptr<NatsRequest>& request);
        void dispatch_flush_completion(lua_State* L, const std::shared_ptr<NatsFlush>& flush);
        void dispatch_pull_completion(lua_State* L, const std::shared_ptr<NatsPull>& pull);

        struct NatsRequest : AuxHandle, std::enable_shared_from_this<NatsRequest>
        {
            std::uint64_t sid = 0;
            std::string inbox;
            std::weak_ptr<NatsClientState> client;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            bool internal = false;
            std::mutex mutex;
            NatsCompletion completion;
            std::function<void(const NatsCompletion&)> native_completion;
            std::atomic<bool> finished{ false };
            std::shared_ptr<asio::steady_timer> timer;

            void settle_response(
                const std::string& subject, const std::string& reply, const std::string& payload,
                const std::vector<std::pair<std::string, std::string>>& headers, int status);
            void settle_error(const std::string& code, const std::string& message);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsFlush : AuxHandle, std::enable_shared_from_this<NatsFlush>
        {
            std::weak_ptr<NatsClientState> client;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            std::mutex mutex;
            NatsCompletion completion;
            std::atomic<bool> finished{ false };

            void settle_ok();
            void settle_error(const std::string& code, const std::string& message);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsPull : AuxHandle, std::enable_shared_from_this<NatsPull>
        {
            struct Message
            {
                std::string subject;
                std::string reply;
                std::string payload;
                std::vector<std::pair<std::string, std::string>> headers;
                int status = 0;
            };

            std::uint64_t sid = 0;
            std::string inbox;
            std::weak_ptr<NatsClientState> client;
            std::size_t batch = 1;
            int on_done_ref = LUA_NOREF;
            std::mutex mutex;
            std::vector<Message> messages;
            std::string error_code;
            std::string error_message;
            bool has_error = false;
            bool timed_out = false;
            std::function<void(const std::vector<Message>&, bool, const std::string&, const std::string&)> native_completion;
            std::atomic<bool> finished{ false };
            std::shared_ptr<asio::steady_timer> timer;

            void add_message(const Message& message);
            void settle_done(bool from_timeout);
            void settle_error(const std::string& code, const std::string& message);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsJsState : AuxHandle, std::enable_shared_from_this<NatsJsState>
        {
            std::weak_ptr<NatsClientState> client;
            long timeout_ms = k_nats_default_request_timeout_ms;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
        };

        struct NatsKvState : AuxHandle, std::enable_shared_from_this<NatsKvState>
        {
            std::weak_ptr<NatsClientState> client;
            std::string bucket;
            std::string stream;
            long timeout_ms = k_nats_default_request_timeout_ms;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
        };

        struct NatsObjectState : AuxHandle, std::enable_shared_from_this<NatsObjectState>
        {
            std::weak_ptr<NatsClientState> client;
            std::string bucket;
            std::string stream;
            long timeout_ms = k_nats_default_request_timeout_ms;
            std::size_t chunk_size = 128 * 1024;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
        };

        struct NatsJsMessage
        {
            std::string subject;
            std::string reply;
            std::string payload;
            std::vector<std::pair<std::string, std::string>> headers;
            std::weak_ptr<NatsClientState> client;
        };

        struct NatsJsMessageBox
        {
            std::shared_ptr<NatsJsMessage> message;
        };

        struct NatsKvOp : std::enable_shared_from_this<NatsKvOp>, EventTargetBase
        {
            enum class kind
            {
                keys,
                history
            };

            kind type = kind::keys;
            std::shared_ptr<NatsClientState> client;
            std::shared_ptr<Runtime> runtime;
            std::string bucket;
            std::string stream;
            std::string filter;
            std::string key;
            long timeout_ms = k_nats_default_request_timeout_ms;
            std::string consumer;
            std::vector<NatsPull::Message> messages;
            std::shared_ptr<NatsRequest> create_request;
            std::shared_ptr<NatsPull> pull;
            int self_ref = LUA_NOREF;
            int resume_ref = LUA_NOREF;
            std::atomic<bool> finished{ false };

            void start();
            void start_pull();
            void on_consumer(const NatsCompletion& completion);
            void on_pull(const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message);
            void delete_consumer();
            void finish_keys();
            void finish_history();
            void finish_error(const std::string& code, const std::string& message);
            void finish(NatsKvResultEvent event);
            void release(lua_State* L);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsKvOpBox
        {
            std::shared_ptr<NatsKvOp> op;
        };

        struct NatsConsumeOp : std::enable_shared_from_this<NatsConsumeOp>, EventTargetBase
        {
            std::shared_ptr<NatsClientState> client;
            std::shared_ptr<Runtime> runtime;
            std::string stream;
            std::string consumer;
            std::string queue;
            std::string deliver_subject;
            long timeout_ms = k_nats_default_request_timeout_ms;
            bool create_consumer = false;
            json config;
            int on_message_ref = LUA_NOREF;
            int self_ref = LUA_NOREF;
            int resume_ref = LUA_NOREF;
            std::shared_ptr<NatsRequest> request;
            std::atomic<bool> finished{ false };

            void start();
            void on_request(const NatsCompletion& completion);
            void finish(bool ok, const std::string& subject, const std::string& code, const std::string& message);
            void release(lua_State* L);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsConsumeOpBox
        {
            std::shared_ptr<NatsConsumeOp> op;
        };

        struct NatsObjectOp : std::enable_shared_from_this<NatsObjectOp>, EventTargetBase
        {
            enum class kind
            {
                create,
                put,
                get,
                info,
                delete_object,
                list
            };

            enum class stage
            {
                none,
                create,
                put_chunk,
                put_meta,
                meta_get_info,
                meta_get_get,
                meta_get_delete,
                delete_meta,
                delete_purge,
                get_consumer,
                get_pull,
                list_consumer,
                list_pull
            };

            std::shared_ptr<NatsClientState> client;
            std::shared_ptr<Runtime> runtime;
            kind type = kind::info;
            stage current = stage::none;
            std::string bucket;
            std::string stream;
            std::string name;
            std::string meta_subject;
            std::string chunk_subject;
            std::string nuid;
            std::string value;
            std::string consumer;
            long timeout_ms = k_nats_default_request_timeout_ms;
            std::size_t chunk_size = 128 * 1024;
            bool show_deleted = false;
            json config;
            json meta;
            std::size_t chunk_index = 0;
            std::size_t chunks_total = 0;
            std::size_t remaining_chunks = 0;
            std::size_t pull_batch = 0;
            std::size_t expected_size = 0;
            std::string expected_digest;
            std::shared_ptr<NatsRequest> request;
            std::shared_ptr<NatsPull> pull;
            int self_ref = LUA_NOREF;
            int resume_ref = LUA_NOREF;
            std::atomic<bool> finished{ false };

            void start();
            void send_request(
                const std::string& subject, const std::string& payload, const std::string& headers,
                std::function<void(const NatsCompletion&)> callback);
            void check_completion(const NatsCompletion& completion, bool& ok, std::string& code, std::string& message);
            void begin_meta_fetch(stage next_stage);
            void handle_meta_response(const NatsCompletion& completion);
            void cleanup_consumer();
            void send_next_chunk();
            void send_put_meta();
            void send_get_consumer();
            void start_get_pull();
            void on_get_pull(const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message);
            void send_list_consumer();
            void finish(
                kind result_type, bool ok, const std::string& value, const std::string& info_json, const std::string& code,
                const std::string& message);
            void release(lua_State* L);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsObjectOpBox
        {
            std::shared_ptr<NatsObjectOp> op;
        };

        struct NatsClientState : AuxHandle, std::enable_shared_from_this<NatsClientState>
        {
            explicit NatsClientState(asio::io_context& io)
                : tcp_socket(io)
                , connect_timer(io)
                , reconnect_timer(io)
            {
            }

            std::string host;
            int port = 4222;
            bool tls = false;
            bool verify_tls = true;
            std::string server_name;

            std::string name;
            bool has_name = false;
            std::string user;
            bool has_user = false;
            std::string pass;
            bool has_pass = false;
            std::string token;
            bool has_token = false;
            std::array<unsigned char, 32> auth_seed{};
            bool has_auth_seed = false;
            std::string auth_public_key;
            std::string auth_jwt;
            bool has_auth_jwt = false;
            std::string info_nonce;
            std::string inbox_prefix = "_INBOX";
            long connect_timeout_ms = k_nats_default_connect_timeout_ms;
            bool reconnect_enabled = true;
            long reconnect_delay_ms = 250;
            long max_reconnect_attempts = 0;
            long reconnect_jitter_ms = 0;
            long reconnect_attempts = 0;
            bool reconnecting = false;
            bool ever_connected = false;
            std::atomic<std::size_t> max_payload{ 1048576 };
            std::size_t max_incoming_bytes = k_nats_default_max_incoming_bytes;

            std::size_t inbound_payload_limit() const
            {
                std::size_t server = max_payload.load();
                if (server == 0)
                {
                    return max_incoming_bytes;
                }
                return server < max_incoming_bytes ? server : max_incoming_bytes;
            }

            int on_connect_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::atomic<std::uint64_t> next_sid{ 1 };
            std::atomic<bool> connected{ false };
            std::atomic<int> link_status{ 0 };
            std::atomic<bool> io_closed{ false };
            std::atomic<bool> terminating{ false };
            std::atomic<std::uint64_t> connect_generation{ 0 };
            bool connect_sent = false;

            std::unordered_map<std::uint64_t, std::shared_ptr<NatsSubscription>> subscriptions_by_sid;
            std::unordered_map<std::uint64_t, std::shared_ptr<NatsRequest>> requests_by_sid;

            asio::ip::tcp::socket tcp_socket;
            asio::steady_timer connect_timer;
            asio::steady_timer reconnect_timer;
            std::array<char, k_nats_read_buffer> read_buffer{};
            std::string incoming;
            std::deque<std::shared_ptr<std::string>> write_queue;
            bool writing = false;

            enum class PingKind
            {
                connect,
                flush,
                noop
            };

            struct PingMarker
            {
                PingKind kind = PingKind::noop;
                std::weak_ptr<NatsFlush> flush;
            };

            std::deque<PingMarker> ping_markers;
            std::unordered_map<std::uint64_t, NatsIoRoute> routes;

            bool has_pending_msg = false;
            bool pending_has_headers = false;
            std::uint64_t pending_sid = 0;
            std::string pending_subject;
            std::string pending_reply;
            std::size_t pending_size = 0;
            std::size_t pending_header_size = 0;

#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream;
#endif

            void start_connect();
            void after_tcp_connect();
            void begin_protocol();
            void start_read();
            void do_read();
            void process_incoming();
            bool handle_line(const std::string& line);
            bool parse_msg_line(const std::string& line);
            bool parse_hmsg_line(const std::string& line);
            void handle_info(const std::string& body);
            void send_connect();
            void on_pong();
            void deliver_message(
                std::uint64_t sid, const std::string& subject, const std::string& reply, const std::string& payload,
                const std::vector<std::pair<std::string, std::string>>& headers, int status);
            void dispatch_subscription_message(
                lua_State* L, std::uint64_t sid, const std::string& subject, const std::string& reply, const std::string& payload,
                const std::vector<std::pair<std::string, std::string>>& headers, int status);
            void queue_raw(std::shared_ptr<std::string> data);
            void do_write();
            void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            void async_write_all(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            void close_socket();
            void shutdown_on_io();
            void terminate(const char* code, const std::string& message, bool notify_disconnect);
            bool schedule_reconnect(const char* code);
            void start_reconnect();
            void post_reconnect();
            void fail_all_requests(const std::string& code, const std::string& message);
            void post_error(const std::string& code, const std::string& message);
            void post_disconnect(const std::string& code, const std::string& message);
            void post_connect();
            void cancel_request(const std::shared_ptr<NatsRequest>& request);
            void post_unsubscribe(std::uint64_t sid, long max_msgs);
            void forget_request(std::uint64_t sid, const std::shared_ptr<NatsRequest>& request);

            void stop_transport() override;
            void release_refs(lua_State* L) override;
            void clear_secrets();
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
            ~NatsClientState() override;
        };

        void invoke_client_self(lua_State* L, const std::shared_ptr<NatsClientState>& state, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (state->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || state->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!push_self_reference(L, state->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            int nargs = 1 + (push_args ? push_args(L) : 0);
            pcall_callback(L, nargs, 0, "nats callback");
            lua_settop(L, top);
        }

        struct NatsAuxGuard
        {
            std::weak_ptr<Runtime> runtime;
            std::uint64_t id = 0;

            ~NatsAuxGuard()
            {
                if (auto rt = runtime.lock())
                {
                    rt->remove_aux_handle(id);
                }
            }
        };

        void dispatch_request_completion(lua_State* L, const std::shared_ptr<NatsRequest>& request)
        {
            NatsAuxGuard aux_guard{ request->runtime, request->id };
            auto cleanup = [&]() {
                unref_ref(L, request->on_response_ref);
                unref_ref(L, request->on_error_ref);
            };
            if (auto client = request->client.lock())
            {
                client->forget_request(request->sid, request);
            }
            if (request->closed.load())
            {
                cleanup();
                return;
            }

            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                completion = request->completion;
            }
            if (completion.type == NatsCompletion::kind::none)
            {
                cleanup();
                return;
            }

            std::function<void(const NatsCompletion&)> native;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                native = std::move(request->native_completion);
                request->native_completion = nullptr;
            }
            if (native)
            {
                cleanup();
                native(completion);
                return;
            }

            if (completion.type == NatsCompletion::kind::response)
            {
                if (request->on_response_ref != LUA_NOREF && request->on_response_ref != LUA_REFNIL)
                {
                    int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                    push_nats_response(L, completion);
                    pcall_callback(L, 1, 0, "nats request response");
                    lua_settop(L, top);
                }
                cleanup();
                return;
            }

            if (request->on_error_ref != LUA_NOREF && request->on_error_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_error_ref);
                push_nats_error(L, completion.error_code, completion.error_message, request->id);
                pcall_callback(L, 1, 0, "nats request error");
                lua_settop(L, top);
            }
            else if (request->on_response_ref != LUA_NOREF && request->on_response_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, request->id);
                pcall_callback(L, 2, 0, "nats request");
                lua_settop(L, top);
            }
            cleanup();
        }

        void push_js_message_userdata(lua_State* L, const std::shared_ptr<NatsJsMessage>& message)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(NatsJsMessageBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(NatsJsMessageBox));
#endif
            new (memory) NatsJsMessageBox{ message };
            luaL_getmetatable(L, "selenite.nats.jsmsg");
            lua_setmetatable(L, -2);
        }

        void dispatch_pull_completion(lua_State* L, const std::shared_ptr<NatsPull>& pull)
        {
            NatsAuxGuard aux_guard{ pull->runtime, pull->id };
            if (pull->closed.load())
            {
                return;
            }
            std::vector<NatsPull::Message> messages;
            bool has_error = false;
            std::string error_code;
            std::string error_message;
            std::function<void(const std::vector<NatsPull::Message>&, bool, const std::string&, const std::string&)> native;
            {
                std::lock_guard<std::mutex> lock(pull->mutex);
                messages = std::move(pull->messages);
                pull->messages.clear();
                has_error = pull->has_error;
                error_code = pull->error_code;
                error_message = pull->error_message;
                native = std::move(pull->native_completion);
                pull->native_completion = nullptr;
            }
            if (native)
            {
                native(messages, has_error, error_code, error_message);
                return;
            }
            if (pull->on_done_ref == LUA_NOREF || pull->on_done_ref == LUA_REFNIL)
            {
                return;
            }

            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, pull->on_done_ref);
            if (has_error)
            {
                lua_pushnil(L);
                push_nats_error(L, error_code, error_message, pull->id);
                pcall_callback(L, 2, 0, "nats pull");
            }
            else
            {
                lua_createtable(L, static_cast<int>(messages.size()), 0);
                int table = lua_gettop(L);
                int position = 1;
                for (const auto& entry : messages)
                {
                    auto message = std::make_shared<NatsJsMessage>();
                    message->subject = entry.subject;
                    message->reply = entry.reply;
                    message->payload = entry.payload;
                    message->headers = entry.headers;
                    message->client = pull->client;
                    push_js_message_userdata(L, message);
                    lua_rawseti(L, table, position++);
                }
                pcall_callback(L, 1, 0, "nats pull response");
            }
            lua_settop(L, top);
            unref_ref(L, pull->on_done_ref);
        }

        bool NatsPull::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<NatsPullCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_pull_completion(L, std::static_pointer_cast<NatsPull>(self));
            return true;
        }

        void NatsRequest::settle_response(
            const std::string& subject, const std::string& reply, const std::string& payload,
            const std::vector<std::pair<std::string, std::string>>& headers, int status)
        {
            if (finished.exchange(true))
            {
                return;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::response;
                completion.subject = subject;
                completion.reply = reply;
                completion.payload = payload;
                completion.headers = headers;
                completion.status = status;
            }
            if (auto rt = runtime.lock())
            {
                NatsRequestCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsRequest::settle_error(const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::error;
                completion.error_code = code;
                completion.error_message = message;
            }
            if (auto rt = runtime.lock())
            {
                NatsRequestCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        bool NatsRequest::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<NatsRequestCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_request_completion(L, std::static_pointer_cast<NatsRequest>(self));
            return true;
        }

        void NatsRequest::stop_transport()
        {
            finished.store(true);
            if (auto owner = client.lock())
            {
                owner->cancel_request(shared_from_this());
            }
        }

        void NatsRequest::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_response_ref);
            unref_ref(L, on_error_ref);
        }

        void dispatch_flush_completion(lua_State* L, const std::shared_ptr<NatsFlush>& flush)
        {
            NatsAuxGuard aux_guard{ flush->runtime, flush->id };
            if (flush->closed.load())
            {
                return;
            }
            auto cleanup = [&]() {
                unref_ref(L, flush->on_response_ref);
                unref_ref(L, flush->on_error_ref);
            };
            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(flush->mutex);
                completion = flush->completion;
            }
            if (completion.type == NatsCompletion::kind::none)
            {
                cleanup();
                return;
            }

            if (completion.type == NatsCompletion::kind::response)
            {
                if (flush->on_response_ref != LUA_NOREF && flush->on_response_ref != LUA_REFNIL)
                {
                    int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, flush->on_response_ref);
                    lua_pushboolean(L, 1);
                    pcall_callback(L, 1, 0, "nats flush response");
                    lua_settop(L, top);
                }
                cleanup();
                return;
            }

            if (flush->on_error_ref != LUA_NOREF && flush->on_error_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, flush->on_error_ref);
                push_nats_error(L, completion.error_code, completion.error_message, flush->id);
                pcall_callback(L, 1, 0, "nats flush error");
                lua_settop(L, top);
            }
            else if (flush->on_response_ref != LUA_NOREF && flush->on_response_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, flush->on_response_ref);
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, flush->id);
                pcall_callback(L, 2, 0, "nats flush");
                lua_settop(L, top);
            }
            cleanup();
        }

        void NatsFlush::settle_ok()
        {
            if (finished.exchange(true))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::response;
            }
            if (auto rt = runtime.lock())
            {
                NatsFlushCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsFlush::settle_error(const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::error;
                completion.error_code = code;
                completion.error_message = message;
            }
            if (auto rt = runtime.lock())
            {
                NatsFlushCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        bool NatsFlush::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<NatsFlushCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_flush_completion(L, std::static_pointer_cast<NatsFlush>(self));
            return true;
        }

        void NatsFlush::stop_transport()
        {
            finished.store(true);
        }

        void NatsFlush::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_response_ref);
            unref_ref(L, on_error_ref);
        }

        void NatsPull::add_message(const Message& message)
        {
            bool complete = false;
            bool is_timeout = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (finished.load())
                {
                    return;
                }
                if (message.status == 408)
                {
                    complete = true;
                    is_timeout = true;
                }
                else if (message.status >= 300 && message.status != 0)
                {
                    complete = true;
                }
                else
                {
                    messages.push_back(message);
                    if (messages.size() >= batch)
                    {
                        complete = true;
                    }
                }
            }
            if (complete)
            {
                settle_done(is_timeout);
            }
        }

        void NatsPull::settle_done(bool from_timeout)
        {
            if (finished.exchange(true))
            {
                return;
            }
            timed_out = from_timeout;
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            if (auto owner = client.lock())
            {
                owner->routes.erase(sid);
                if (!owner->io_closed.load())
                {
                    std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                    owner->queue_raw(std::make_shared<std::string>(std::move(line)));
                }
            }
            if (auto rt = runtime.lock())
            {
                NatsPullCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsPull::settle_error(const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                has_error = true;
                error_code = code;
                error_message = message;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            if (auto owner = client.lock())
            {
                owner->routes.erase(sid);
                if (!owner->io_closed.load())
                {
                    std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                    owner->queue_raw(std::make_shared<std::string>(std::move(line)));
                }
            }
            if (auto rt = runtime.lock())
            {
                NatsPullCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsPull::stop_transport()
        {
            finished.store(true);
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (rt)
            {
                if (rt->io.stopped())
                {
                    if (timer)
                    {
                        timer->cancel();
                        timer.reset();
                    }
                    if (auto owner = client.lock())
                    {
                        owner->routes.erase(sid);
                    }
                    return;
                }
                auto self = shared_from_this();
                asio::post(rt->io, [self]() {
                    if (self->timer)
                    {
                        self->timer->cancel();
                        self->timer.reset();
                    }
                    if (auto owner = self->client.lock())
                    {
                        owner->routes.erase(self->sid);
                        if (!owner->io_closed.load())
                        {
                            std::string line = "UNSUB " + std::to_string(self->sid) + "\r\n";
                            owner->queue_raw(std::make_shared<std::string>(std::move(line)));
                        }
                    }
                });
                return;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
        }

        void NatsPull::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_done_ref);
        }

        void NatsJsState::stop_transport()
        {
        }

        void NatsJsState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
        }

        void NatsKvState::stop_transport()
        {
        }

        void NatsKvState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
        }

        void NatsObjectState::stop_transport()
        {
        }

        void NatsObjectState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
        }

        bool NatsClientState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<NatsClientState> client = std::static_pointer_cast<NatsClientState>(self);
            if (auto* event = std::get_if<NatsClientErrorEvent>(&payload))
            {
                if (client->on_error_ref == LUA_NOREF || client->on_error_ref == LUA_REFNIL || client->self_ref == LUA_NOREF)
                {
                    return true;
                }
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, client->on_error_ref);
                if (!push_self_reference(L, client->self_ref))
                {
                    lua_settop(L, top);
                    return true;
                }
                push_nats_error(L, event->code, event->message, client->id);
                pcall_callback(L, 2, 0, "nats error callback");
                lua_settop(L, top);
                return true;
            }
            if (auto* event = std::get_if<NatsClientDisconnectEvent>(&payload))
            {
                invoke_client_self(L, client, client->on_disconnect_ref, [&](lua_State* L) {
                    push_nats_error(L, event->code, event->message, client->id);
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<NatsClientConnectEvent>(&payload))
            {
                if (event->reconnect)
                {
                    std::vector<std::pair<std::uint64_t, std::string>> lines;
                    for (const auto& entry : client->subscriptions_by_sid)
                    {
                        const std::shared_ptr<NatsSubscription>& sub = entry.second;
                        if (!sub || !sub->active)
                        {
                            continue;
                        }
                        std::string line = "SUB " + sub->subject;
                        if (!sub->queue.empty())
                        {
                            line += " " + sub->queue;
                        }
                        line += " " + std::to_string(sub->sid) + "\r\n";
                        lines.emplace_back(sub->sid, std::move(line));
                    }
                    if (!lines.empty())
                    {
                        if (std::shared_ptr<Runtime> rt = client->runtime.lock())
                        {
                            asio::post(rt->io, [client, lines = std::move(lines)]() mutable {
                                if (client->io_closed.load())
                                {
                                    return;
                                }
                                for (auto& entry : lines)
                                {
                                    NatsIoRoute route;
                                    route.is_request = false;
                                    client->routes[entry.first] = route;
                                    client->queue_raw(std::make_shared<std::string>(std::move(entry.second)));
                                }
                            });
                        }
                    }
                    invoke_client_self(L, client, client->on_reconnect_ref, nullptr);
                }
                else
                {
                    invoke_client_self(L, client, client->on_connect_ref, nullptr);
                }
                return true;
            }
            if (auto* event = std::get_if<NatsMessageEvent>(&payload))
            {
                client->dispatch_subscription_message(L, event->sid, event->subject, event->reply, event->payload, event->headers, event->status);
                return true;
            }
            return false;
        }

        void NatsClientState::post_error(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientErrorEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::post_disconnect(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientDisconnectEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::post_reconnect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = true;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::post_connect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = false;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                tls_stream->async_read_some(buffer, std::move(handler));
                return;
            }
#endif
            tcp_socket.async_read_some(buffer, std::move(handler));
        }

        void NatsClientState::async_write_all(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                asio::async_write(*tls_stream, buffer, std::move(handler));
                return;
            }
#endif
            asio::async_write(tcp_socket, buffer, std::move(handler));
        }

        void NatsClientState::close_socket()
        {
            connect_generation.fetch_add(1, std::memory_order_relaxed);
            connect_timer.cancel();
            reconnect_timer.cancel();
            asio::error_code ec;
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                asio::error_code stream_ec;
                tls_stream->lowest_layer().close(stream_ec);
            }
#endif
            if (tcp_socket.is_open())
            {
                tcp_socket.close(ec);
            }
        }

        void NatsClientState::queue_raw(std::shared_ptr<std::string> data)
        {
            if (io_closed.load() || !data || data->empty())
            {
                return;
            }
            bool idle = !writing;
            writing = true;
            write_queue.push_back(std::move(data));
            if (idle)
            {
                do_write();
            }
        }

        void NatsClientState::do_write()
        {
            if (write_queue.empty())
            {
                writing = false;
                return;
            }
            auto self = shared_from_this();
            auto buffer = write_queue.front();
            async_write_all(asio::buffer(*buffer), [self, buffer](const asio::error_code& ec, std::size_t) {
                if (ec)
                {
                    if (ec == asio::error::operation_aborted)
                    {
                        return;
                    }
                    self->terminate("io_error", ec.message(), self->connected.load());
                    return;
                }
                if (!self->write_queue.empty())
                {
                    self->write_queue.pop_front();
                }
                if (self->write_queue.empty())
                {
                    self->writing = false;
                    return;
                }
                self->do_write();
            });
        }

        void NatsClientState::fail_all_requests(const std::string& code, const std::string& message)
        {
            std::vector<NatsIoRoute> pending;
            pending.reserve(routes.size());
            for (auto& entry : routes)
            {
                pending.push_back(entry.second);
            }
            routes.clear();
            for (auto& route : pending)
            {
                if (route.is_request)
                {
                    if (auto request = route.request.lock())
                    {
                        request->settle_error(code, message);
                    }
                }
                else if (auto pull = route.pull.lock())
                {
                    pull->settle_error(code, message);
                }
            }
        }

        void NatsClientState::terminate(const char* code, const std::string& message, bool notify_disconnect)
        {
            bool expected = false;
            if (!terminating.compare_exchange_strong(expected, true))
            {
                return;
            }
            bool was_connected = connected.load();
            io_closed.store(true);
            connected.store(false);
            close_socket();
            fail_all_requests("connection_closed", message.empty() ? "connection closed" : message);
            if (closed.load())
            {
                link_status.store(2);
                return;
            }
            if (code != nullptr)
            {
                post_error(code, message);
            }
            if (notify_disconnect && was_connected)
            {
                post_disconnect(code != nullptr ? code : "connection_closed", message);
            }
            if (!schedule_reconnect(code))
            {
                link_status.store(2);
            }
        }

        bool NatsClientState::schedule_reconnect(const char* code)
        {
            if (!reconnect_enabled || closed.load())
            {
                return false;
            }
            if (code != nullptr)
            {
                const std::string name(code);
                if (name == "tls_unavailable" || name == "tls_config" || name == "tls_error" || name == "protocol_error" || name == "internal")
                {
                    return false;
                }
            }
            if (max_reconnect_attempts > 0 && reconnect_attempts >= max_reconnect_attempts)
            {
                post_error("reconnect_exhausted", "reconnect attempts exhausted");
                return false;
            }
            long base = reconnect_delay_ms > 0 ? reconnect_delay_ms : 1;
            long shift = reconnect_attempts > 20 ? 20 : reconnect_attempts;
            long long delay = static_cast<long long>(base) << shift;
            if (delay > 30000)
            {
                delay = 30000;
            }
            if (reconnect_jitter_ms > 0)
            {
                unsigned char bytes[4] = {};
                if (fill_secure_random(bytes, sizeof(bytes)))
                {
                    unsigned int value = static_cast<unsigned int>(bytes[0]) | (static_cast<unsigned int>(bytes[1]) << 8)
                        | (static_cast<unsigned int>(bytes[2]) << 16) | (static_cast<unsigned int>(bytes[3]) << 24);
                    delay += static_cast<long long>(value % static_cast<unsigned int>(reconnect_jitter_ms));
                }
            }
            ++reconnect_attempts;
            reconnecting = true;
            link_status.store(0);
            auto self = shared_from_this();
            reconnect_timer.expires_after(std::chrono::milliseconds(delay));
            reconnect_timer.async_wait([self](const asio::error_code& ec) {
                if (ec || self->closed.load())
                {
                    return;
                }
                self->start_reconnect();
            });
            return true;
        }

        void NatsClientState::start_reconnect()
        {
            if (closed.load())
            {
                return;
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                link_status.store(2);
                return;
            }
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            connect_sent = false;
            incoming.clear();
            has_pending_msg = false;
            pending_sid = 0;
            pending_subject.clear();
            pending_reply.clear();
            pending_size = 0;
            pending_header_size = 0;
            pending_has_headers = false;
            write_queue.clear();
            writing = false;
            ping_markers.clear();
            asio::error_code ec;
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                tls_stream->lowest_layer().close(ec);
                tls_stream.reset();
            }
#endif
            if (tcp_socket.is_open())
            {
                tcp_socket.close(ec);
            }
            tcp_socket = asio::ip::tcp::socket(rt->io);
            start_connect();
        }

        void NatsClientState::shutdown_on_io()
        {
            io_closed.store(true);
            connected.store(false);
            link_status.store(2);
            close_socket();
            fail_all_requests("connection_closed", "client closed");
            clear_secrets();
        }

        void NatsClientState::stop_transport()
        {
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (rt)
            {
                if (rt->io.stopped())
                {
                    self->shutdown_on_io();
                    return;
                }
                asio::post(rt->io, [self]() { self->shutdown_on_io(); });
                return;
            }
            io_closed.store(true);
            close_socket();
        }

        void NatsClientState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_connect_ref);
            unref_ref(L, on_disconnect_ref);
            unref_ref(L, on_reconnect_ref);
            unref_ref(L, on_error_ref);
        }

        void NatsClientState::clear_secrets()
        {
            has_auth_seed = false;
            secure_zero_memory(auth_seed.data(), auth_seed.size());
            auth_seed.fill(0);
            auth_public_key.clear();
            has_auth_jwt = false;
            secure_zero_string(auth_jwt);
            has_pass = false;
            secure_zero_string(pass);
            has_token = false;
            secure_zero_string(token);
        }

        NatsClientState::~NatsClientState()
        {
            io_closed.store(true);
            close_socket();
            clear_secrets();
        }

        void NatsClientState::cancel_request(const std::shared_ptr<NatsRequest>& request)
        {
            request->finished.store(true);
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                return;
            }
            if (rt->io.stopped())
            {
                if (request->timer)
                {
                    request->timer->cancel();
                    request->timer.reset();
                }
                routes.erase(request->sid);
                return;
            }
            asio::post(rt->io, [self, request]() {
                if (request->timer)
                {
                    request->timer->cancel();
                    request->timer.reset();
                }
                self->routes.erase(request->sid);
                if (!self->io_closed.load())
                {
                    std::string line = "UNSUB " + std::to_string(request->sid) + "\r\n";
                    self->queue_raw(std::make_shared<std::string>(std::move(line)));
                }
            });
        }

        void NatsClientState::post_unsubscribe(std::uint64_t sid, long max_msgs)
        {
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                return;
            }
            asio::post(rt->io, [self, sid, max_msgs]() {
                self->routes.erase(sid);
                if (self->io_closed.load())
                {
                    return;
                }
                std::string line = "UNSUB " + std::to_string(sid);
                if (max_msgs > 0)
                {
                    line += " " + std::to_string(max_msgs);
                }
                line += "\r\n";
                self->queue_raw(std::make_shared<std::string>(std::move(line)));
            });
        }

        void NatsClientState::forget_request(std::uint64_t sid, const std::shared_ptr<NatsRequest>& request)
        {
            auto it = requests_by_sid.find(sid);
            if (it != requests_by_sid.end() && it->second == request)
            {
                requests_by_sid.erase(it);
            }
        }

        void NatsClientState::do_read()
        {
            if (io_closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            async_read_some(asio::buffer(read_buffer), [self](const asio::error_code& ec, std::size_t n) {
                if (ec)
                {
                    if (ec == asio::error::operation_aborted || self->io_closed.load())
                    {
                        return;
                    }
                    bool was_connected = self->connected.load();
                    self->terminate(was_connected ? "connection_closed" : "connect_error", ec.message(), was_connected);
                    return;
                }
                if (n > 0)
                {
                    self->incoming.append(self->read_buffer.data(), n);
                    self->process_incoming();
                }
                if (!self->io_closed.load())
                {
                    self->do_read();
                }
            });
        }

        void NatsClientState::start_read()
        {
            do_read();
        }

        bool NatsClientState::parse_msg_line(const std::string& line)
        {
            std::vector<std::string> tokens = split_spaces(line);
            if (tokens.size() < 4 || tokens.size() > 5)
            {
                terminate("protocol_error", "malformed MSG", connected.load());
                return false;
            }
            std::size_t size = 0;
            std::uint64_t sid = 0;
            unsigned long long parsed_size = 0;
            try
            {
                parsed_size = std::stoull(tokens.back());
                sid = static_cast<std::uint64_t>(std::stoull(tokens[2]));
            }
            catch (const std::exception&)
            {
                terminate("protocol_error", "malformed MSG", connected.load());
                return false;
            }
            if (parsed_size > inbound_payload_limit())
            {
                terminate("protocol_error", "message exceeds max_payload", connected.load());
                return false;
            }
            size = static_cast<std::size_t>(parsed_size);
            pending_subject = tokens[1];
            pending_sid = sid;
            pending_reply = tokens.size() == 5 ? tokens[3] : std::string();
            pending_size = size;
            pending_header_size = 0;
            pending_has_headers = false;
            has_pending_msg = true;
            return true;
        }

        bool NatsClientState::parse_hmsg_line(const std::string& line)
        {
            std::vector<std::string> tokens = split_spaces(line);
            if (tokens.size() < 5 || tokens.size() > 6)
            {
                terminate("protocol_error", "malformed HMSG", connected.load());
                return false;
            }
            std::size_t header_size = 0;
            std::size_t total_size = 0;
            std::uint64_t sid = 0;
            unsigned long long parsed_header = 0;
            unsigned long long parsed_total = 0;
            try
            {
                if (tokens.size() == 5)
                {
                    pending_reply.clear();
                    parsed_header = std::stoull(tokens[3]);
                    parsed_total = std::stoull(tokens[4]);
                }
                else
                {
                    pending_reply = tokens[3];
                    parsed_header = std::stoull(tokens[4]);
                    parsed_total = std::stoull(tokens[5]);
                }
                sid = static_cast<std::uint64_t>(std::stoull(tokens[2]));
            }
            catch (const std::exception&)
            {
                terminate("protocol_error", "malformed HMSG", connected.load());
                return false;
            }
            if (parsed_header > parsed_total)
            {
                terminate("protocol_error", "malformed HMSG", connected.load());
                return false;
            }
            if (parsed_total > inbound_payload_limit())
            {
                terminate("protocol_error", "message exceeds max_payload", connected.load());
                return false;
            }
            header_size = static_cast<std::size_t>(parsed_header);
            total_size = static_cast<std::size_t>(parsed_total);
            pending_subject = tokens[1];
            pending_sid = sid;
            pending_size = total_size;
            pending_header_size = header_size;
            pending_has_headers = true;
            has_pending_msg = true;
            return true;
        }

        bool NatsClientState::handle_line(const std::string& line)
        {
            if (line.rfind("HMSG ", 0) == 0)
            {
                return parse_hmsg_line(line);
            }
            if (line.rfind("MSG ", 0) == 0)
            {
                return parse_msg_line(line);
            }
            if (line == "PING")
            {
                queue_raw(std::make_shared<std::string>("PONG\r\n"));
                return true;
            }
            if (line == "PONG")
            {
                on_pong();
                return true;
            }
            if (line.rfind("-ERR", 0) == 0)
            {
                std::string message = line.size() > 5 ? line.substr(5) : std::string("server error");
                post_error("nats_error", message);
                return true;
            }
            if (line.rfind("+OK", 0) == 0)
            {
                return true;
            }
            if (line.rfind("INFO", 0) == 0)
            {
                handle_info(line.size() > 4 ? line.substr(5) : std::string());
                return true;
            }
            return true;
        }

        void NatsClientState::handle_info(const std::string& body)
        {
            try
            {
                if (!body.empty())
                {
                    json info = json::parse(body);
                    if (!tls && info.value("tls_required", false))
                    {
                        terminate("tls_error", "server requires TLS", false);
                        return;
                    }
                    if (info.contains("max_payload") && info["max_payload"].is_number())
                    {
                        max_payload = info["max_payload"].get<std::size_t>();
                    }
                    if (info.contains("nonce") && info["nonce"].is_string())
                    {
                        info_nonce = info["nonce"].get<std::string>();
                    }
                    else
                    {
                        info_nonce.clear();
                    }
                }
            }
            catch (const std::exception&)
            {
            }
            if (!connect_sent)
            {
                send_connect();
            }
        }

        void NatsClientState::send_connect()
        {
            connect_sent = true;
            json options;
            options["verbose"] = false;
            options["pedantic"] = false;
            options["lang"] = "lua";
            options["protocol"] = 1;
            options["headers"] = true;
            if (has_name)
            {
                options["name"] = name;
            }
            if (has_auth_jwt)
            {
                options["jwt"] = auth_jwt;
                if (!info_nonce.empty() && has_auth_seed)
                {
                    std::array<unsigned char, 64> signature{};
                    if (!ed25519_sign(auth_seed, info_nonce, signature))
                    {
                        terminate("internal", "could not sign server nonce", false);
                        return;
                    }
                    options["sig"] = base64url_encode_nopad(signature.data(), signature.size());
                }
            }
            else if (has_auth_seed)
            {
                options["nkey"] = auth_public_key;
                if (!info_nonce.empty())
                {
                    std::array<unsigned char, 64> signature{};
                    if (!ed25519_sign(auth_seed, info_nonce, signature))
                    {
                        terminate("internal", "could not sign server nonce", false);
                        return;
                    }
                    options["sig"] = base64url_encode_nopad(signature.data(), signature.size());
                }
            }
            else if (has_token)
            {
                options["auth_token"] = token;
            }
            else if (has_user)
            {
                options["user"] = user;
                if (has_pass)
                {
                    options["pass"] = pass;
                }
            }
            std::string line = "CONNECT " + options.dump() + "\r\n";
            queue_raw(std::make_shared<std::string>(std::move(line)));

            PingMarker marker;
            marker.kind = PingKind::connect;
            ping_markers.push_back(marker);
            queue_raw(std::make_shared<std::string>("PING\r\n"));
        }

        void NatsClientState::on_pong()
        {
            if (ping_markers.empty())
            {
                return;
            }
            PingMarker marker = ping_markers.front();
            ping_markers.pop_front();
            switch (marker.kind)
            {
                case PingKind::connect:
                    if (!connected.exchange(true))
                    {
                        connect_timer.cancel();
                        reconnect_attempts = 0;
                        link_status.store(1);
                        bool was_reconnect = reconnecting && ever_connected;
                        reconnecting = false;
                        ever_connected = true;
                        if (was_reconnect)
                        {
                            post_reconnect();
                        }
                        else
                        {
                            post_connect();
                        }
                    }
                    break;
                case PingKind::flush:
                    if (auto flush = marker.flush.lock())
                    {
                        flush->settle_ok();
                    }
                    break;
                default:
                    break;
            }
        }

        void NatsClientState::deliver_message(
            std::uint64_t sid, const std::string& subject, const std::string& reply, const std::string& payload,
            const std::vector<std::pair<std::string, std::string>>& headers, int status)
        {
            if (io_closed.load())
            {
                return;
            }
            auto it = routes.find(sid);
            if (it != routes.end() && it->second.is_request)
            {
                auto request = it->second.request.lock();
                routes.erase(it);
                if (request)
                {
                    request->settle_response(subject, reply, payload, headers, status);
                    if (!io_closed.load())
                    {
                        std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                        queue_raw(std::make_shared<std::string>(std::move(line)));
                    }
                }
                return;
            }
            if (it != routes.end())
            {
                auto pull = it->second.pull.lock();
                if (pull)
                {
                    NatsPull::Message message;
                    message.subject = subject;
                    message.reply = reply;
                    message.payload = payload;
                    message.headers = headers;
                    message.status = status;
                    pull->add_message(message);
                    return;
                }
            }

            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsMessageEvent event;
            event.target = make_event_target(*this);
            event.sid = sid;
            event.subject = subject;
            event.reply = reply;
            event.payload = payload;
            event.headers = headers;
            event.status = status;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::dispatch_subscription_message(
            lua_State* L, std::uint64_t sid, const std::string& subject, const std::string& reply, const std::string& payload,
            const std::vector<std::pair<std::string, std::string>>& headers, int status)
        {
            if (closed.load())
            {
                return;
            }
            auto it = subscriptions_by_sid.find(sid);
            if (it == subscriptions_by_sid.end())
            {
                return;
            }
            std::shared_ptr<NatsSubscription> sub = it->second;
            if (!sub || !sub->active)
            {
                return;
            }
            if (sub->on_message_ref == LUA_NOREF || sub->on_message_ref == LUA_REFNIL || sub->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, sub->on_message_ref);
            if (!push_self_reference(L, sub->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            if (!sub->kv_prefix.empty())
            {
                std::string key = subject;
                if (key.size() > sub->kv_prefix.size() && key.compare(0, sub->kv_prefix.size(), sub->kv_prefix) == 0)
                {
                    key = key.substr(sub->kv_prefix.size());
                }
                long long revision = std::strtoll(header_value(headers, "Nats-Sequence").c_str(), nullptr, 10);
                std::string operation = header_value(headers, "KV-Operation");
                if (operation.empty())
                {
                    operation = "PUT";
                }
                lua_createtable(L, 0, 4);
                push_string(L, key);
                lua_setfield(L, -2, "key");
                push_string(L, payload);
                lua_setfield(L, -2, "value");
                lua_pushinteger(L, static_cast<lua_Integer>(revision));
                lua_setfield(L, -2, "revision");
                push_string(L, operation);
                lua_setfield(L, -2, "operation");
            }
            else if (sub->jetstream)
            {
                auto message = std::make_shared<NatsJsMessage>();
                message->subject = subject;
                message->reply = reply;
                message->payload = payload;
                message->headers = headers;
                message->client = sub->client;
                push_js_message_userdata(L, message);
            }
            else
            {
                lua_createtable(L, 0, 5);
                push_string(L, subject);
                lua_setfield(L, -2, "subject");
                if (reply.empty())
                {
                    lua_pushnil(L);
                }
                else
                {
                    push_string(L, reply);
                }
                lua_setfield(L, -2, "reply");
                push_string(L, payload);
                lua_setfield(L, -2, "data");
                push_header_table(L, headers);
                lua_setfield(L, -2, "headers");
                lua_pushinteger(L, static_cast<lua_Integer>(status));
                lua_setfield(L, -2, "status");
            }
            pcall_callback(L, 2, 0, "nats on_message");
            lua_settop(L, top);
        }

        void NatsClientState::process_incoming()
        {
            std::size_t offset = 0;
            const std::size_t size = incoming.size();
            while (true)
            {
                if (has_pending_msg)
                {
                    std::size_t available = size - offset;
                    if (available < pending_size || available - pending_size < 2)
                    {
                        break;
                    }
                    std::vector<std::pair<std::string, std::string>> headers;
                    int status = 0;
                    std::size_t body_offset = offset;
                    std::size_t body_size = pending_size;
                    if (pending_has_headers && pending_header_size > 0)
                    {
                        if (!parse_raw_headers(incoming.substr(offset, pending_header_size), headers, status))
                        {
                            terminate("protocol_error", "malformed header block", connected.load());
                            return;
                        }
                        body_offset += pending_header_size;
                        body_size -= pending_header_size;
                    }
                    std::string payload = incoming.substr(body_offset, body_size);
                    offset += pending_size + 2;
                    has_pending_msg = false;
                    deliver_message(pending_sid, pending_subject, pending_reply, payload, headers, status);
                    if (io_closed.load())
                    {
                        return;
                    }
                    continue;
                }

                auto crlf = incoming.find("\r\n", offset);
                if (crlf == std::string::npos)
                {
                    if (size - offset > k_nats_max_line)
                    {
                        terminate("protocol_error", "control line too long", connected.load());
                        return;
                    }
                    break;
                }
                std::string line = incoming.substr(offset, crlf - offset);
                offset = crlf + 2;
                if (!handle_line(line))
                {
                    if (offset > 0)
                    {
                        incoming.erase(0, offset);
                    }
                    return;
                }
            }
            if (offset > 0)
            {
                incoming.erase(0, offset);
            }
        }

        void NatsClientState::after_tcp_connect()
        {
            if (io_closed.load())
            {
                return;
            }
#if SELENITE_ENABLE_TLS
            if (tls)
            {
                try
                {
                    auto stream = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(tcp_socket), *tls_context);
                    if (!server_name.empty())
                    {
                        SSL_set_tlsext_host_name(stream->native_handle(), server_name.c_str());
                    }
                    if (verify_tls)
                    {
                        stream->set_verify_mode(asio::ssl::verify_peer);
                        stream->set_verify_callback(asio::ssl::host_name_verification(server_name));
                    }
                    else
                    {
                        stream->set_verify_mode(asio::ssl::verify_none);
                    }
                    tls_stream = std::move(stream);
                    auto self = shared_from_this();
                    tls_stream->async_handshake(asio::ssl::stream_base::client, [self](const asio::error_code& ec) {
                        if (ec)
                        {
                            self->terminate("tls_error", ec.message(), false);
                            return;
                        }
                        self->begin_protocol();
                    });
                    return;
                }
                catch (const std::exception& e)
                {
                    terminate("tls_error", e.what(), false);
                    return;
                }
            }
#else
            if (tls)
            {
                terminate("tls_unavailable", "tls:// requires a build with TLS support", false);
                return;
            }
#endif
            begin_protocol();
        }

        void NatsClientState::begin_protocol()
        {
            if (io_closed.load())
            {
                return;
            }
            start_read();
        }

        void NatsClientState::start_connect()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                terminate("internal", "no runtime", false);
                return;
            }
            const std::uint64_t generation = connect_generation.fetch_add(1, std::memory_order_relaxed) + 1;
            if (connect_timeout_ms > 0)
            {
                connect_timer.expires_after(std::chrono::milliseconds(connect_timeout_ms));
                connect_timer.async_wait([self, generation](const asio::error_code& ec) {
                    if (ec || self->connected.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                    {
                        return;
                    }
                    self->terminate("timeout", "connect timeout", false);
                });
            }
            auto resolver = std::make_shared<asio::ip::tcp::resolver>(rt->io);
            std::string host_value = host;
            std::string service = std::to_string(port);
            resolver->async_resolve(
                host_value, service, [self, resolver, generation](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                    if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                    {
                        return;
                    }
                    if (ec)
                    {
                        self->terminate("dns_error", ec.message(), false);
                        return;
                    }
                    asio::async_connect(
                        self->tcp_socket, results, [self, generation](const asio::error_code& connect_ec, const asio::ip::tcp::endpoint&) {
                            if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                            {
                                return;
                            }
                            if (connect_ec)
                            {
                                self->terminate("connect_error", connect_ec.message(), false);
                                return;
                            }
                            self->after_tcp_connect();
                        });
                });
        }

        int nats_client_publish(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!state->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }

            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);
            std::string payload(payload_value, payload_len);

            std::string reply;
            std::string header_block;
            bool has_headers = false;
            bool flush = false;
            if (lua_istable(L, 4))
            {
                table_string(L, 4, "reply", reply);
                flush = table_bool(L, 4, "flush", false);
                lua_getfield(L, 4, "headers");
                if (lua_istable(L, -1))
                {
                    bool ok = false;
                    header_block = build_header_block(L, lua_gettop(L), ok);
                    if (!ok)
                    {
                        lua_pop(L, 1);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    has_headers = !header_block.empty();
                }
                lua_pop(L, 1);
            }
            if (!reply.empty() && !valid_subject_token(reply))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t max_payload = state->max_payload.load();
            if (payload.size() > max_payload || header_block.size() > max_payload - payload.size())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string message;
            if (has_headers)
            {
                std::size_t total = header_block.size() + payload.size();
                message = "HPUB " + subject;
                if (!reply.empty())
                {
                    message += " " + reply;
                }
                message += " " + std::to_string(header_block.size()) + " " + std::to_string(total) + "\r\n";
                message += header_block;
                message += payload;
                message += "\r\n";
            }
            else
            {
                message = "PUB " + subject;
                if (!reply.empty())
                {
                    message += " " + reply;
                }
                message += " " + std::to_string(payload.size()) + "\r\n";
                message += payload;
                message += "\r\n";
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto self = state;
            asio::post(rt->io, [self, message = std::move(message), flush]() mutable {
                self->queue_raw(std::make_shared<std::string>(std::move(message)));
                if (flush)
                {
                    NatsClientState::PingMarker marker;
                    marker.kind = NatsClientState::PingKind::noop;
                    self->ping_markers.push_back(marker);
                    self->queue_raw(std::make_shared<std::string>("PING\r\n"));
                }
            });
            lua_pushboolean(L, 1);
            return 1;
        }

        std::shared_ptr<NatsSubscription> nats_subscribe_internal(
            const std::shared_ptr<NatsClientState>& state, const std::shared_ptr<Runtime>& rt, const std::string& subject, const std::string& queue,
            int on_message_ref, bool jetstream, const std::string& kv_prefix = std::string())
        {
            auto sub = std::make_shared<NatsSubscription>();
            sub->id = rt->next_id.fetch_add(1);
            sub->sid = state->next_sid.fetch_add(1);
            sub->subject = subject;
            sub->queue = queue;
            sub->on_message_ref = on_message_ref;
            sub->jetstream = jetstream;
            sub->kv_prefix = kv_prefix;
            sub->client = state;
            sub->active = true;
            state->subscriptions_by_sid[sub->sid] = sub;

            std::string line = "SUB " + subject;
            if (!queue.empty())
            {
                line += " " + queue;
            }
            line += " " + std::to_string(sub->sid) + "\r\n";
            auto self = state;
            std::uint64_t sid = sub->sid;
            asio::post(rt->io, [self, sid, line = std::move(line)]() mutable {
                NatsIoRoute route;
                route.is_request = false;
                self->routes[sid] = route;
                self->queue_raw(std::make_shared<std::string>(std::move(line)));
            });
            return sub;
        }

        int nats_client_subscribe(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!state->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }

            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string queue;
            int on_message_ref = LUA_NOREF;
            if (lua_istable(L, 3))
            {
                table_string(L, 3, "queue", queue);
                on_message_ref = take_handler(L, 3, "on_message");
            }
            if (!queue.empty() && !valid_subject_token(queue))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto sub = nats_subscribe_internal(state, rt, subject, queue, on_message_ref, false);
            push_subscription_userdata(L, sub);
            return 1;
        }

        std::shared_ptr<NatsRequest> nats_start_request(
            const std::shared_ptr<NatsClientState>& state, const std::shared_ptr<Runtime>& rt, const std::string& subject, const std::string& payload,
            long timeout_ms, const std::string& header_block)
        {
            auto request = std::make_shared<NatsRequest>();
            request->id = rt->next_id.fetch_add(1);
            request->sid = state->next_sid.fetch_add(1);
            request->inbox = state->inbox_prefix + "." + random_token();
            request->runtime = rt;
            request->client = state;
            rt->add_aux_handle(request);
            state->requests_by_sid[request->sid] = request;

            std::size_t max_payload = state->max_payload.load();
            if (payload.size() > max_payload || header_block.size() > max_payload - payload.size())
            {
                state->requests_by_sid.erase(request->sid);
                request->settle_error("invalid_argument", "payload exceeds max_payload");
                return request;
            }
            if (request->inbox.size() <= state->inbox_prefix.size() + 1)
            {
                state->requests_by_sid.erase(request->sid);
                request->settle_error("internal_error", "could not generate an inbox token");
                return request;
            }

            std::string sub_line = "SUB " + request->inbox + " " + std::to_string(request->sid) + "\r\n";
            std::string pub_line;
            if (header_block.empty())
            {
                pub_line = "PUB " + subject + " " + request->inbox + " " + std::to_string(payload.size()) + "\r\n" + payload + "\r\n";
            }
            else
            {
                std::size_t total = header_block.size() + payload.size();
                pub_line = "HPUB " + subject + " " + request->inbox + " " + std::to_string(header_block.size()) + " " + std::to_string(total) + "\r\n"
                    + header_block + payload + "\r\n";
            }
            auto self = state;
            std::uint64_t sid = request->sid;
            asio::post(rt->io, [self, request, sid, timeout_ms, sub_line = std::move(sub_line), pub_line = std::move(pub_line)]() mutable {
                if (self->io_closed.load())
                {
                    request->settle_error("connection_closed", "connection closed");
                    return;
                }
                NatsIoRoute route;
                route.is_request = true;
                route.request = request;
                self->routes[sid] = route;
                self->queue_raw(std::make_shared<std::string>(std::move(sub_line)));
                self->queue_raw(std::make_shared<std::string>(std::move(pub_line)));
                if (timeout_ms > 0)
                {
                    auto timer = std::make_shared<asio::steady_timer>(self->tcp_socket.get_executor());
                    timer->expires_after(std::chrono::milliseconds(timeout_ms));
                    std::weak_ptr<NatsRequest> weak_request = request;
                    timer->async_wait([self, weak_request, sid](const asio::error_code& ec) {
                        if (ec || self->io_closed.load())
                        {
                            return;
                        }
                        auto active = weak_request.lock();
                        if (!active)
                        {
                            return;
                        }
                        active->settle_error("timeout", "request timed out");
                        self->routes.erase(sid);
                        if (!self->io_closed.load())
                        {
                            std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                            self->queue_raw(std::make_shared<std::string>(std::move(line)));
                        }
                    });
                    request->timer = timer;
                }
            });
            return request;
        }

        void NatsConsumeOp::start()
        {
            if (!client || client->closed.load() || client->io_closed.load())
            {
                finish(false, std::string(), "closed", "client is closed");
                return;
            }
            if (!client->connected.load())
            {
                finish(false, std::string(), "not_connected", "client is not connected");
                return;
            }
            if (!create_consumer && !deliver_subject.empty())
            {
                finish(true, deliver_subject, std::string(), std::string());
                return;
            }
            std::string subject;
            std::string payload;
            if (create_consumer)
            {
                if (deliver_subject.empty())
                {
                    deliver_subject = client->inbox_prefix + "." + random_token();
                    if (deliver_subject.size() <= client->inbox_prefix.size() + 1)
                    {
                        finish(false, std::string(), "internal", "could not generate a deliver subject");
                        return;
                    }
                }
                if (!valid_literal_subject(deliver_subject))
                {
                    finish(false, std::string(), "invalid_argument", "invalid deliver_subject");
                    return;
                }
                config["deliver_subject"] = deliver_subject;
                subject = "$JS.API.CONSUMER.CREATE." + stream + "." + consumer;
                payload = config.dump();
            }
            else
            {
                if (!deliver_subject.empty() && !valid_literal_subject(deliver_subject))
                {
                    finish(false, std::string(), "invalid_argument", "invalid deliver_subject");
                    return;
                }
                subject = "$JS.API.CONSUMER.INFO." + stream + "." + consumer;
            }
            request = nats_start_request(client, runtime, subject, payload, timeout_ms, std::string());
            request->internal = true;
            auto self = shared_from_this();
            request->native_completion = [self](const NatsCompletion& completion) { self->on_request(completion); };
        }

        void NatsConsumeOp::on_request(const NatsCompletion& completion)
        {
            if (completion.type != NatsCompletion::kind::response)
            {
                finish(false, std::string(), completion.error_code.empty() ? "connection_closed" : completion.error_code, completion.error_message);
                return;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (completion.status >= 300)
            {
                std::string message = "jetstream api status " + std::to_string(completion.status);
                if (parsed.is_object())
                {
                    auto error = parsed.find("error");
                    if (error != parsed.end() && error->is_object())
                    {
                        auto description = error->find("description");
                        if (description != error->end() && description->is_string())
                        {
                            message = description->get<std::string>();
                        }
                    }
                }
                finish(false, std::string(), "api_error", message);
                return;
            }
            if (parsed.is_discarded() || !parsed.is_object())
            {
                finish(false, std::string(), "invalid_response", "jetstream response is not valid json");
                return;
            }
            auto error = parsed.find("error");
            if (error != parsed.end() && !error->is_null())
            {
                std::string message = "jetstream api error";
                if (error->is_object())
                {
                    auto description = error->find("description");
                    if (description != error->end() && description->is_string())
                    {
                        message = description->get<std::string>();
                    }
                }
                finish(false, std::string(), "api_error", message);
                return;
            }
            std::string subject;
            if (create_consumer)
            {
                auto config_it = parsed.find("config");
                if (config_it != parsed.end() && config_it->is_object())
                {
                    auto deliver = config_it->find("deliver_subject");
                    if (deliver != config_it->end() && deliver->is_string())
                    {
                        subject = deliver->get<std::string>();
                    }
                }
                if (subject.empty())
                {
                    subject = deliver_subject;
                }
            }
            else
            {
                auto config_it = parsed.find("config");
                if (config_it != parsed.end() && config_it->is_object())
                {
                    auto deliver = config_it->find("deliver_subject");
                    if (deliver != config_it->end() && deliver->is_string())
                    {
                        subject = deliver->get<std::string>();
                    }
                }
            }
            if (subject.empty() || !valid_literal_subject(subject))
            {
                finish(false, std::string(), "invalid_argument", "consumer has no deliver_subject");
                return;
            }
            finish(true, subject, std::string(), std::string());
        }

        void NatsConsumeOp::finish(bool ok, const std::string& subject, const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            std::shared_ptr<Runtime> rt = runtime;
            if (!rt || rt->closed.load())
            {
                return;
            }
            NatsConsumeResultEvent event;
            event.target = make_event_target(*this);
            event.ok = ok;
            event.deliver_subject = subject;
            event.error_code = code;
            event.error_message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsConsumeOp::release(lua_State* L)
        {
            finished.store(true);
            if (runtime)
            {
                if (auto self = weak_from_this().lock())
                {
                    runtime->retire_event_target(self);
                }
            }
            else
            {
                closed.store(true);
            }
            unref_ref(L, resume_ref);
            unref_ref(L, on_message_ref);
            unref_self_reference(L, self_ref);
        }

        bool NatsConsumeOp::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<NatsConsumeResultEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<NatsConsumeOp> op = std::static_pointer_cast<NatsConsumeOp>(self);
            int resume = op->resume_ref;
            op->resume_ref = LUA_NOREF;
            if (resume != LUA_NOREF && resume != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, resume);
                if (event->ok)
                {
                    auto sub = nats_subscribe_internal(op->client, op->runtime, event->deliver_subject, op->queue, op->on_message_ref, true);
                    op->on_message_ref = LUA_NOREF;
                    push_subscription_userdata(L, sub);
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, event->error_code, event->error_message, 0);
                }
                pcall_callback(L, event->ok ? 1 : 2, 0, "nats consume");
                lua_settop(L, top);
                luaL_unref(L, LUA_REGISTRYINDEX, resume);
            }
            unref_ref(L, op->on_message_ref);
            unref_self_reference(L, op->self_ref);
            if (auto rt = op->runtime)
            {
                rt->retire_event_target(op);
            }
            return true;
        }

        bool nats_publish_raw(const std::shared_ptr<NatsClientState>& state, const std::string& subject, const std::string& payload)
        {
            if (!state || state->closed.load() || !state->connected.load() || !valid_subject_token(subject))
            {
                return false;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                return false;
            }
            std::string message = "PUB " + subject + " " + std::to_string(payload.size()) + "\r\n" + payload + "\r\n";
            auto self = state;
            asio::post(
                rt->io, [self, message = std::move(message)]() mutable { self->queue_raw(std::make_shared<std::string>(std::move(message))); });
            return true;
        }

        int nats_client_request(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!state->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }

            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);
            std::string payload(payload_value, payload_len);
            if (payload.size() > state->max_payload.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            long timeout_ms = k_nats_default_request_timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", k_nats_default_request_timeout_ms);
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto request = nats_start_request(state, rt, subject, payload, timeout_ms, std::string());
            push_state_userdata(L, request, "selenite.nats.request");
            return 1;
        }

        int nats_client_flush(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!state->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto flush = std::make_shared<NatsFlush>();
            flush->id = rt->next_id.fetch_add(1);
            flush->runtime = rt;
            flush->client = state;
            rt->add_aux_handle(flush);
            if (lua_istable(L, 2))
            {
                flush->on_response_ref = take_handler(L, 2, "on_response");
                flush->on_error_ref = take_handler(L, 2, "on_error");
            }

            auto self = state;
            asio::post(rt->io, [self, flush]() {
                if (self->io_closed.load())
                {
                    flush->settle_error("closed", "client closed");
                    return;
                }
                NatsClientState::PingMarker marker;
                marker.kind = NatsClientState::PingKind::flush;
                marker.flush = flush;
                self->ping_markers.push_back(marker);
                self->queue_raw(std::make_shared<std::string>("PING\r\n"));
            });

            push_state_userdata(L, flush, "selenite.nats.flush");
            return 1;
        }

        int nats_client_close(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->link_status.store(2);
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int js_handle_new(lua_State* L);
        int kv_handle_new(lua_State* L);
        int object_handle_new(lua_State* L);
        bool valid_bucket_name(const std::string& bucket);

        int nats_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "publish") == 0)
                {
                    fn = &nats_client_publish;
                }
                else if (std::strcmp(key, "subscribe") == 0)
                {
                    fn = &nats_client_subscribe;
                }
                else if (std::strcmp(key, "request") == 0)
                {
                    fn = &nats_client_request;
                }
                else if (std::strcmp(key, "flush") == 0)
                {
                    fn = &nats_client_flush;
                }
                else if (std::strcmp(key, "jetstream") == 0)
                {
                    fn = &js_handle_new;
                }
                else if (std::strcmp(key, "kv") == 0)
                {
                    fn = &kv_handle_new;
                }
                else if (std::strcmp(key, "object_store") == 0)
                {
                    fn = &object_handle_new;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &nats_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_connected") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
                        lua_pushboolean(L, (!state->closed.load() && state->connected.load()) ? 1 : 0);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
                        int status = state->link_status.load();
                        if (state->closed.load() || status == 2)
                        {
                            lua_pushstring(L, "closed");
                        }
                        else if (status == 1 && state->connected.load())
                        {
                            lua_pushstring(L, "connected");
                        }
                        else
                        {
                            lua_pushstring(L, "connecting");
                        }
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

        int nats_client_gc(lua_State* L)
        {
            return state_gc<NatsClientState>(L);
        }

        std::shared_ptr<NatsJsState> check_js(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsJsState>*>(luaL_checkudata(L, index, "selenite.nats.jetstream"))->state;
        }

        std::shared_ptr<NatsKvState> check_kv(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsKvState>*>(luaL_checkudata(L, index, "selenite.nats.kv"))->state;
        }

        std::shared_ptr<NatsPull> check_pull(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsPull>*>(luaL_checkudata(L, index, "selenite.nats.pull"))->state;
        }

        std::shared_ptr<NatsRequest> request_from_upvalue(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsRequest>*>(lua_touserdata(L, index))->state;
        }

        bool client_ready(lua_State* L, const std::shared_ptr<NatsClientState>& client)
        {
            if (!client || client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return false;
            }
            if (!client->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return false;
            }
            return true;
        }

        bool claim_completion(NatsRequest& request, NatsCompletion& completion)
        {
            std::lock_guard<std::mutex> lock(request.mutex);
            if (request.completion.type == NatsCompletion::kind::none || request.completion.resumed)
            {
                return false;
            }
            request.completion.resumed = true;
            completion = request.completion;
            return true;
        }

        int kv_get_response(lua_State* L);
        int kv_revision_response(lua_State* L);
        int kv_revision_only_response(lua_State* L);
        int js_stream_names_response(lua_State* L);
        int js_consumer_names_response(lua_State* L);

        int js_await_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            if (completion.status >= 300)
            {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "api_error");
                lua_setfield(L, -2, "code");
                lua_pushfstring(L, "jetstream api status %d", completion.status);
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
                return 0;
            }
            json parsed = json::object();
            if (!completion.payload.empty())
            {
                parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_discarded())
                {
                    lua_pushnil(L);
                    push_nats_error(L, "invalid_response", "jetstream response is not valid json", request->id);
                    lua_call(L, 2, 0);
                    return 0;
                }
            }
            if (parsed.is_object())
            {
                auto found = parsed.find("error");
                if (found != parsed.end() && !found->is_null())
                {
                    lua_pushnil(L);
                    push_api_error(L, *found);
                    lua_call(L, 2, 0);
                    return 0;
                }
            }
            std::string error;
            if (!json_to_lua_value(L, parsed, 0, error))
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", error, request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            lua_call(L, 1, 0);
            return 0;
        }

        int js_await_error(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushnil(L);
            lua_pushvalue(L, 1);
            lua_call(L, 2, 0);
            return 0;
        }

        int js_await_thunk(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(1));
            int mode = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
            if (!request)
            {
                return 0;
            }
            lua_CFunction response_fn = &js_await_response;
            if (mode == 2)
            {
                response_fn = &kv_get_response;
            }
            else if (mode == 3)
            {
                response_fn = &kv_revision_response;
            }
            else if (mode == 4)
            {
                response_fn = &kv_revision_only_response;
            }
            else if (mode == 5)
            {
                response_fn = &js_stream_names_response;
            }
            else if (mode == 6)
            {
                response_fn = &js_consumer_names_response;
            }

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, response_fn, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, request->on_response_ref);
            request->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &js_await_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, request->on_error_ref);
            request->on_error_ref = error_ref;

            NatsCompletion completion;
            bool ready = false;
            bool is_response = false;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                completion = request->completion;
                ready = completion.type != NatsCompletion::kind::none && !completion.resumed;
                is_response = completion.type == NatsCompletion::kind::response;
            }
            if (ready)
            {
                if (is_response)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                    lua_pushnil(L);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_error_ref);
                    lua_pushnil(L);
                    push_nats_error(L, completion.error_code, completion.error_message, request->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int js_queue_request(
            lua_State* L, const std::shared_ptr<NatsJsState>& js, const std::string& subject, const std::string& payload, long timeout_ms, int mode,
            const std::string& header_block)
        {
            auto client = js->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::shared_ptr<Runtime> rt = js->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            auto request = nats_start_request(client, rt, subject, payload, timeout_ms, header_block);
            push_state_userdata(L, request, "selenite.nats.request");
            request->internal = true;
            unref_self_reference(L, request->self_ref);
            lua_pushinteger(L, mode);
            lua_pushcclosure(L, &js_await_thunk, 2);
            return lua_yield(L, 1);
        }

        int kv_queue_request(
            lua_State* L, const std::shared_ptr<NatsKvState>& kv, const std::string& subject, const std::string& payload, int mode,
            const std::string& header_block)
        {
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            long timeout_ms = kv->timeout_ms;
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            auto request = nats_start_request(client, rt, subject, payload, timeout_ms, header_block);
            push_state_userdata(L, request, "selenite.nats.request");
            request->internal = true;
            unref_self_reference(L, request->self_ref);
            lua_pushinteger(L, mode);
            lua_pushcclosure(L, &js_await_thunk, 2);
            return lua_yield(L, 1);
        }

        bool read_table_json(lua_State* L, int index, json& out)
        {
            std::string error;
            return json_lua_to_json(L, index, out, 0, error);
        }

        int js_stream_create(lua_State* L)
        {
            auto js = check_js(L, 1);
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config;
            if (!read_table_json(L, 2, config) || !config.is_object())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto name = config.find("name");
            if (name == config.end() || !name->is_string() || !valid_literal_token(name->get<std::string>()))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string subject = "$JS.API.STREAM.CREATE." + name->get<std::string>();
            return js_queue_request(L, js, subject, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_stream_info(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t length = 0;
            const char* value = luaL_checklstring(L, 2, &length);
            std::string name(value, length);
            if (!valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.STREAM.INFO." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_stream_delete(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t length = 0;
            const char* value = luaL_checklstring(L, 2, &length);
            std::string name(value, length);
            if (!valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.STREAM.DELETE." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_stream_list(lua_State* L)
        {
            auto js = check_js(L, 1);
            return js_queue_request(L, js, "$JS.API.STREAM.LIST", "{}", js->timeout_ms, 1, std::string());
        }

        int js_stream_update(lua_State* L)
        {
            auto js = check_js(L, 1);
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config;
            if (!read_table_json(L, 2, config) || !config.is_object())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto name = config.find("name");
            if (name == config.end() || !name->is_string() || !valid_literal_token(name->get<std::string>()))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string subject = "$JS.API.STREAM.UPDATE." + name->get<std::string>();
            return js_queue_request(L, js, subject, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_stream_names(lua_State* L)
        {
            auto js = check_js(L, 1);
            return js_queue_request(L, js, "$JS.API.STREAM.NAMES", "{}", js->timeout_ms, 5, std::string());
        }

        int js_consumer_names(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.NAMES." + stream, std::string(), js->timeout_ms, 6, std::string());
        }

        int js_stream_purge(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string payload = "{}";
            if (lua_istable(L, 3))
            {
                json options;
                if (!read_table_json(L, 3, options) || !options.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                payload = options.dump();
            }
            return js_queue_request(L, js, "$JS.API.STREAM.PURGE." + name, payload, js->timeout_ms, 1, std::string());
        }

        int js_publish(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);
            std::string payload(payload_value, payload_len);
            long timeout_ms = js->timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
            }
            return js_queue_request(L, js, subject, payload, timeout_ms, 1, std::string());
        }

        int js_consumer_create(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream) || !lua_istable(L, 3))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config;
            if (!read_table_json(L, 3, config) || !config.is_object())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string name;
            auto name_it = config.find("name");
            if (name_it != config.end() && name_it->is_string())
            {
                name = name_it->get<std::string>();
            }
            if (name.empty())
            {
                auto durable = config.find("durable_name");
                if (durable != config.end() && durable->is_string())
                {
                    name = durable->get<std::string>();
                }
            }
            std::string subject = "$JS.API.CONSUMER.CREATE." + stream;
            if (!name.empty())
            {
                if (!valid_literal_token(name))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                subject += "." + name;
            }
            return js_queue_request(L, js, subject, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_consumer_info(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 3, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(stream) || !valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.INFO." + stream + "." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_consumer_delete(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 3, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(stream) || !valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.DELETE." + stream + "." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_consumer_list(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.LIST." + stream, "{}", js->timeout_ms, 1, std::string());
        }

        int js_stream_get_message(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json payload = json::object();
            if (lua_type(L, 3) == LUA_TNUMBER)
            {
                payload["seq"] = static_cast<long long>(lua_tointeger(L, 3));
            }
            else if (lua_istable(L, 3))
            {
                if (!read_table_json(L, 3, payload) || !payload.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            else
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (payload.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long timeout_ms = js->timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
            }
            return js_queue_request(L, js, "$JS.API.STREAM.MSG.GET." + stream, payload.dump(), timeout_ms, 1, std::string());
        }

        int js_stream_delete_message(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream) || lua_type(L, 3) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long long seq = static_cast<long long>(lua_tointeger(L, 3));
            if (seq < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json payload = json::object();
            payload["seq"] = seq;
            if (lua_istable(L, 4))
            {
                payload["no_erase"] = table_bool(L, 4, "no_erase", false);
            }
            return js_queue_request(L, js, "$JS.API.STREAM.MSG.DELETE." + stream, payload.dump(), js->timeout_ms, 1, std::string());
        }

        int js_durable(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 3, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(stream) || !valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config = json::object();
            if (lua_istable(L, 4))
            {
                if (!read_table_json(L, 4, config) || !config.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            config["durable_name"] = name;
            config["name"] = name;
            return js_queue_request(L, js, "$JS.API.CONSUMER.CREATE." + stream + "." + name, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_request(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_literal_subject(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string payload;
            if (lua_type(L, 3) == LUA_TTABLE)
            {
                json value;
                if (!read_table_json(L, 3, value))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                payload = value.dump();
            }
            else if (lua_type(L, 3) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, 3, &length);
                payload.assign(value != nullptr ? value : "", length);
            }
            else if (!lua_isnoneornil(L, 3))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long timeout_ms = js->timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
            }
            return js_queue_request(L, js, subject, payload, timeout_ms, 1, std::string());
        }

        int js_pull_await_on_done(lua_State* L)
        {
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            if (lua_isnil(L, 1))
            {
                lua_pushvalue(L, 2);
                lua_call(L, 2, 0);
            }
            else
            {
                lua_call(L, 1, 0);
            }
            return 0;
        }

        int js_pull_await_thunk(lua_State* L)
        {
            auto pull = check_pull(L, lua_upvalueindex(1));
            if (!pull)
            {
                return 0;
            }
            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &js_pull_await_on_done, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, pull->on_done_ref);
            pull->on_done_ref = ref;
            if (pull->finished.load())
            {
                dispatch_pull_completion(L, pull);
            }
            return 0;
        }

        std::shared_ptr<NatsPull> nats_start_pull(
            const std::shared_ptr<NatsClientState>& client, const std::shared_ptr<Runtime>& rt, const std::string& stream,
            const std::string& consumer, std::size_t batch, long timeout_ms, long expires_ms, bool no_wait)
        {
            auto pull = std::make_shared<NatsPull>();
            pull->runtime = rt;
            pull->client = client;
            if (!client || !rt)
            {
                return pull;
            }
            pull->id = rt->next_id.fetch_add(1);
            pull->sid = client->next_sid.fetch_add(1);
            pull->inbox = client->inbox_prefix + "." + random_token();
            rt->add_aux_handle(pull);
            pull->batch = batch;
            if (!valid_literal_token(stream) || !valid_literal_token(consumer))
            {
                if (rt->io.stopped())
                {
                    pull->settle_error("invalid_argument", "invalid stream or consumer");
                }
                else
                {
                    asio::post(rt->io, [pull]() { pull->settle_error("invalid_argument", "invalid stream or consumer"); });
                }
                return pull;
            }
            if (client->closed.load() || !client->connected.load() || client->io_closed.load()
                || pull->inbox.size() <= client->inbox_prefix.size() + 1)
            {
                if (rt->io.stopped())
                {
                    pull->settle_error("not_connected", "client is not connected");
                }
                else
                {
                    asio::post(rt->io, [pull]() { pull->settle_error("not_connected", "client is not connected"); });
                }
                return pull;
            }

            long long batch_value = static_cast<long long>(batch);
            json request_json;
            request_json["batch"] = batch_value;
            if (expires_ms > 0)
            {
                request_json["expires"] = static_cast<long long>(expires_ms) * 1000000LL;
            }
            if (no_wait)
            {
                request_json["no_wait"] = true;
            }
            std::string payload = request_json.dump();
            std::string api_subject = "$JS.API.CONSUMER.MSG.NEXT." + stream + "." + consumer;
            std::string sub_line = "SUB " + pull->inbox + " " + std::to_string(pull->sid) + "\r\n";
            std::string pub_line = "PUB " + api_subject + " " + pull->inbox + " " + std::to_string(payload.size()) + "\r\n" + payload + "\r\n";

            auto self = client;
            asio::post(rt->io, [self, pull, timeout_ms, sub_line = std::move(sub_line), pub_line = std::move(pub_line)]() mutable {
                if (self->io_closed.load())
                {
                    pull->settle_error("connection_closed", "connection closed");
                    return;
                }
                NatsIoRoute route;
                route.is_request = false;
                route.pull = pull;
                self->routes[pull->sid] = route;
                self->queue_raw(std::make_shared<std::string>(std::move(sub_line)));
                self->queue_raw(std::make_shared<std::string>(std::move(pub_line)));
                if (timeout_ms > 0)
                {
                    auto timer = std::make_shared<asio::steady_timer>(self->tcp_socket.get_executor());
                    timer->expires_after(std::chrono::milliseconds(timeout_ms));
                    std::weak_ptr<NatsPull> weak_pull = pull;
                    timer->async_wait([self, weak_pull](const asio::error_code& ec) {
                        if (ec || self->io_closed.load())
                        {
                            return;
                        }
                        if (auto active = weak_pull.lock())
                        {
                            active->settle_done(true);
                        }
                    });
                    pull->timer = timer;
                }
            });
            return pull;
        }

        void NatsObjectOp::send_request(
            const std::string& subject, const std::string& payload, const std::string& headers, std::function<void(const NatsCompletion&)> callback)
        {
            request = nats_start_request(client, runtime, subject, payload, timeout_ms, headers);
            request->internal = true;
            request->native_completion = std::move(callback);
        }

        void NatsObjectOp::check_completion(const NatsCompletion& completion, bool& ok, std::string& code, std::string& message)
        {
            ok = false;
            if (completion.type != NatsCompletion::kind::response)
            {
                code = completion.error_code.empty() ? "connection_closed" : completion.error_code;
                message = completion.error_message;
                return;
            }
            if (completion.status >= 300)
            {
                code = "api_error";
                message = "jetstream api status " + std::to_string(completion.status);
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object())
                {
                    auto error = parsed.find("error");
                    if (error != parsed.end() && error->is_object())
                    {
                        auto description = error->find("description");
                        if (description != error->end() && description->is_string())
                        {
                            message = description->get<std::string>();
                        }
                    }
                }
                return;
            }
            if (!completion.payload.empty())
            {
                json parsed = json::parse(completion.payload, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object())
                {
                    auto error = parsed.find("error");
                    if (error != parsed.end() && !error->is_null())
                    {
                        code = "api_error";
                        message = "jetstream api error";
                        if (error->is_object())
                        {
                            auto description = error->find("description");
                            if (description != error->end() && description->is_string())
                            {
                                message = description->get<std::string>();
                            }
                        }
                        return;
                    }
                }
            }
            ok = true;
        }

        void NatsObjectOp::start()
        {
            if (!client || client->closed.load() || client->io_closed.load())
            {
                finish(type, false, std::string(), std::string(), "closed", "client is closed");
                return;
            }
            if (!client->connected.load())
            {
                finish(type, false, std::string(), std::string(), "not_connected", "client is not connected");
                return;
            }
            if (type == kind::create)
            {
                auto self = shared_from_this();
                send_request("$JS.API.STREAM.CREATE." + stream, config.dump(), std::string(), [self](const NatsCompletion& completion) {
                    bool ok = false;
                    std::string code;
                    std::string message;
                    self->check_completion(completion, ok, code, message);
                    if (!ok)
                    {
                        self->finish(kind::create, false, std::string(), std::string(), code, message);
                        return;
                    }
                    self->finish(kind::create, true, std::string(), completion.payload, std::string(), std::string());
                });
                return;
            }
            if (type == kind::put)
            {
                if (chunks_total == 0)
                {
                    send_put_meta();
                }
                else
                {
                    chunk_index = 0;
                    send_next_chunk();
                }
                return;
            }
            if (type == kind::list)
            {
                send_list_consumer();
                return;
            }
            begin_meta_fetch(type == kind::get ? stage::meta_get_get : (type == kind::delete_object ? stage::meta_get_delete : stage::meta_get_info));
        }

        void NatsObjectOp::begin_meta_fetch(stage next_stage)
        {
            current = next_stage;
            json payload;
            payload["last_by_subj"] = meta_subject;
            auto self = shared_from_this();
            send_request("$JS.API.STREAM.MSG.GET." + stream, payload.dump(), std::string(), [self](const NatsCompletion& completion) {
                self->handle_meta_response(completion);
            });
        }

        void NatsObjectOp::handle_meta_response(const NatsCompletion& completion)
        {
            if (completion.type != NatsCompletion::kind::response)
            {
                finish(
                    type, false, std::string(), std::string(), completion.error_code.empty() ? "connection_closed" : completion.error_code,
                    completion.error_message);
                return;
            }
            if (completion.status == 404)
            {
                finish(type, false, std::string(), std::string(), "not_found", "object not found");
                return;
            }
            if (completion.status >= 300)
            {
                finish(type, false, std::string(), std::string(), "api_error", "jetstream api status " + std::to_string(completion.status));
                return;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                finish(type, false, std::string(), std::string(), "invalid_response", "object metadata response is not valid json");
                return;
            }
            auto error = parsed.find("error");
            if (error != parsed.end() && !error->is_null())
            {
                long long api_code = 0;
                std::string description = "object not found";
                if (error->is_object())
                {
                    auto code = error->find("code");
                    if (code != error->end() && code->is_number())
                    {
                        api_code = code->get<long long>();
                    }
                    auto text = error->find("description");
                    if (text != error->end() && text->is_string())
                    {
                        description = text->get<std::string>();
                    }
                }
                if (api_code == 404 || api_code == 10037 || api_code == 10059 || description.find("not found") != std::string::npos)
                {
                    finish(type, false, std::string(), std::string(), "not_found", description);
                }
                else
                {
                    finish(type, false, std::string(), std::string(), "api_error", description);
                }
                return;
            }
            auto message = parsed.find("message");
            if (message == parsed.end() || !message->is_object())
            {
                finish(type, false, std::string(), std::string(), "not_found", "object not found");
                return;
            }
            std::string encoded_data;
            auto data = message->find("data");
            if (data != message->end() && data->is_string())
            {
                encoded_data = data->get<std::string>();
            }
            std::string metadata_text;
            if (!base64_decode_any(encoded_data, metadata_text))
            {
                finish(type, false, std::string(), std::string(), "invalid_response", "object metadata is not valid base64");
                return;
            }
            json parsed_meta = json::parse(metadata_text, nullptr, false);
            if (parsed_meta.is_discarded() || !parsed_meta.is_object())
            {
                finish(type, false, std::string(), std::string(), "invalid_response", "object metadata is not valid json");
                return;
            }
            meta = std::move(parsed_meta);
            auto time = message->find("time");
            if (time != message->end() && time->is_string())
            {
                meta["mtime"] = time->get<std::string>();
            }
            bool deleted = false;
            auto deleted_it = meta.find("deleted");
            if (deleted_it != meta.end())
            {
                if (!deleted_it->is_boolean())
                {
                    finish(type, false, std::string(), std::string(), "invalid_response", "object metadata deleted field is invalid");
                    return;
                }
                deleted = deleted_it->get<bool>();
            }
            if (deleted && !show_deleted && type != kind::delete_object)
            {
                finish(type, false, std::string(), std::string(), "not_found", "object not found");
                return;
            }
            if (type == kind::info)
            {
                finish(kind::info, true, std::string(), meta.dump(), std::string(), std::string());
                return;
            }
            constexpr std::size_t k_max_object_chunks = 100000;
            constexpr std::size_t k_max_object_size = 512ULL * 1024 * 1024;
            auto read_size_field = [&](const char* field, std::size_t& out) -> bool {
                auto it = meta.find(field);
                if (it == meta.end())
                {
                    return false;
                }
                if (it->is_number_unsigned())
                {
                    unsigned long long value = it->get<unsigned long long>();
                    if (value > static_cast<unsigned long long>(k_max_object_size))
                    {
                        return false;
                    }
                    out = static_cast<std::size_t>(value);
                    return true;
                }
                if (it->is_number_integer())
                {
                    long long value = it->get<long long>();
                    if (value < 0 || static_cast<unsigned long long>(value) > static_cast<unsigned long long>(k_max_object_size))
                    {
                        return false;
                    }
                    out = static_cast<std::size_t>(value);
                    return true;
                }
                return false;
            };
            auto read_nuid = [&](std::string& out) -> bool {
                auto it = meta.find("nuid");
                if (it == meta.end())
                {
                    out.clear();
                    return true;
                }
                if (!it->is_string() || !valid_literal_token(it->get<std::string>()))
                {
                    return false;
                }
                out = it->get<std::string>();
                return true;
            };
            if (type == kind::get)
            {
                if (!read_nuid(nuid))
                {
                    finish(kind::get, false, std::string(), std::string(), "invalid_response", "object metadata nuid is invalid");
                    return;
                }
                if (!read_size_field("size", expected_size) || !read_size_field("chunks", chunks_total) || chunks_total > k_max_object_chunks)
                {
                    finish(kind::get, false, std::string(), std::string(), "invalid_response", "object metadata size is invalid");
                    return;
                }
                value.clear();
                remaining_chunks = chunks_total;
                if (chunks_total == 0 || expected_size == 0)
                {
                    finish(kind::get, true, std::string(), meta.dump(), std::string(), std::string());
                    return;
                }
                auto digest_it = meta.find("digest");
                if (nuid.empty() || digest_it == meta.end() || !digest_it->is_string())
                {
                    finish(kind::get, false, std::string(), std::string(), "invalid_response", "object metadata digest is invalid");
                    return;
                }
                expected_digest = digest_it->get<std::string>();
                chunk_subject = "$O." + bucket + ".C." + nuid;
                send_get_consumer();
                return;
            }
            if (type == kind::delete_object)
            {
                if (!read_nuid(nuid))
                {
                    finish(kind::delete_object, false, std::string(), std::string(), "invalid_response", "object metadata nuid is invalid");
                    return;
                }
                chunk_subject = nuid.empty() ? std::string() : "$O." + bucket + ".C." + nuid;
                meta["deleted"] = true;
                meta["size"] = 0;
                meta["chunks"] = 0;
                meta["digest"] = "";
                auto self = shared_from_this();
                send_request(meta_subject, meta.dump(), "NATS/1.0\r\nNats-Rollup: sub\r\n\r\n", [self](const NatsCompletion& ack) {
                    bool ok = false;
                    std::string code;
                    std::string message;
                    self->check_completion(ack, ok, code, message);
                    if (!ok)
                    {
                        self->finish(kind::delete_object, false, std::string(), std::string(), code, message);
                        return;
                    }
                    if (self->chunk_subject.empty())
                    {
                        self->finish(kind::delete_object, true, std::string(), self->meta.dump(), std::string(), std::string());
                        return;
                    }
                    json purge;
                    purge["subject"] = self->chunk_subject;
                    self->send_request("$JS.API.STREAM.PURGE." + self->stream, purge.dump(), std::string(), [self](const NatsCompletion& purge_ack) {
                        bool purge_ok = false;
                        std::string purge_code;
                        std::string purge_message;
                        self->check_completion(purge_ack, purge_ok, purge_code, purge_message);
                        if (!purge_ok)
                        {
                            self->finish(kind::delete_object, false, std::string(), std::string(), purge_code, purge_message);
                            return;
                        }
                        self->finish(kind::delete_object, true, std::string(), self->meta.dump(), std::string(), std::string());
                    });
                });
            }
        }

        void NatsObjectOp::send_next_chunk()
        {
            std::size_t start = chunk_index * chunk_size;
            std::size_t length = start < value.size() ? std::min(chunk_size, value.size() - start) : 0;
            std::string chunk = value.substr(start, length);
            auto self = shared_from_this();
            send_request(chunk_subject, chunk, std::string(), [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::put, false, std::string(), std::string(), code, message);
                    return;
                }
                ++self->chunk_index;
                if (self->chunk_index >= self->chunks_total)
                {
                    self->send_put_meta();
                }
                else
                {
                    self->send_next_chunk();
                }
            });
        }

        void NatsObjectOp::send_put_meta()
        {
            auto self = shared_from_this();
            send_request(meta_subject, meta.dump(), "NATS/1.0\r\nNats-Rollup: sub\r\n\r\n", [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::put, false, std::string(), std::string(), code, message);
                    return;
                }
                self->value.clear();
                self->value.shrink_to_fit();
                self->finish(kind::put, true, std::string(), self->meta.dump(), std::string(), std::string());
            });
        }

        void NatsObjectOp::send_get_consumer()
        {
            json consumer_config;
            consumer_config["ack_policy"] = "none";
            consumer_config["deliver_policy"] = "all";
            consumer_config["filter_subject"] = chunk_subject;
            auto self = shared_from_this();
            send_request("$JS.API.CONSUMER.CREATE." + stream, consumer_config.dump(), std::string(), [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::get, false, std::string(), std::string(), code, message);
                    return;
                }
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object() && parsed.contains("name") && parsed["name"].is_string())
                {
                    self->consumer = parsed["name"].get<std::string>();
                }
                if (self->consumer.empty())
                {
                    self->finish(kind::get, false, std::string(), std::string(), "invalid_response", "consumer response has no name");
                    return;
                }
                self->current = stage::get_pull;
                self->start_get_pull();
            });
        }

        void NatsObjectOp::start_get_pull()
        {
            std::size_t next_batch = std::min<std::size_t>(remaining_chunks, 1000);
            pull_batch = std::max<std::size_t>(next_batch, 1);
            pull = nats_start_pull(client, runtime, stream, consumer, pull_batch, timeout_ms, 0, true);
            auto self = shared_from_this();
            pull->native_completion =
                [self](const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message) {
                    self->on_get_pull(result, has_error, code, message);
                };
        }

        void NatsObjectOp::on_get_pull(
            const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message)
        {
            if (has_error)
            {
                finish(kind::get, false, std::string(), std::string(), code.empty() ? "connection_closed" : code, message);
                return;
            }
            if (result.size() < pull_batch)
            {
                finish(kind::get, false, std::string(), std::string(), "timeout", "object chunks incomplete");
                return;
            }
            for (const auto& entry : result)
            {
                value += entry.payload;
            }
            remaining_chunks -= pull_batch;
            if (remaining_chunks > 0)
            {
                start_get_pull();
                return;
            }
            auto digest = sha256_digest(reinterpret_cast<const unsigned char*>(value.data()), value.size());
            const std::string actual_digest = "SHA-256=" + base64url_encode_padded(digest.data(), digest.size());
            if (value.size() != expected_size || actual_digest != expected_digest)
            {
                finish(kind::get, false, std::string(), std::string(), "invalid_response", "object size or digest mismatch");
                return;
            }
            finish(kind::get, true, value, meta.dump(), std::string(), std::string());
        }

        void NatsObjectOp::send_list_consumer()
        {
            json consumer_config;
            consumer_config["ack_policy"] = "none";
            consumer_config["deliver_policy"] = "last_per_subject";
            consumer_config["filter_subject"] = "$O." + bucket + ".M.>";
            auto self = shared_from_this();
            send_request("$JS.API.CONSUMER.CREATE." + stream, consumer_config.dump(), std::string(), [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::list, false, std::string(), std::string(), code, message);
                    return;
                }
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object() && parsed.contains("name") && parsed["name"].is_string())
                {
                    self->consumer = parsed["name"].get<std::string>();
                }
                if (self->consumer.empty())
                {
                    self->finish(kind::list, false, std::string(), std::string(), "invalid_response", "consumer response has no name");
                    return;
                }
                self->current = stage::list_pull;
                self->pull = nats_start_pull(self->client, self->runtime, self->stream, self->consumer, 1000, self->timeout_ms, 0, true);
                auto op = self;
                self->pull->native_completion = [op](
                                                    const std::vector<NatsPull::Message>& result, bool has_error, const std::string& pull_code,
                                                    const std::string& pull_message) {
                    if (has_error)
                    {
                        op->finish(
                            kind::list, false, std::string(), std::string(), pull_code.empty() ? "connection_closed" : pull_code, pull_message);
                        return;
                    }
                    json list = json::array();
                    for (const auto& entry : result)
                    {
                        json info = json::parse(entry.payload, nullptr, false);
                        if (info.is_discarded() || !info.is_object())
                        {
                            continue;
                        }
                        bool deleted = false;
                        auto deleted_it = info.find("deleted");
                        if (deleted_it != info.end())
                        {
                            if (!deleted_it->is_boolean())
                            {
                                continue;
                            }
                            deleted = deleted_it->get<bool>();
                        }
                        if (deleted && !op->show_deleted)
                        {
                            continue;
                        }
                        list.push_back(std::move(info));
                    }
                    op->finish(kind::list, true, std::string(), list.dump(), std::string(), std::string());
                };
            });
        }

        void NatsObjectOp::cleanup_consumer()
        {
            if (consumer.empty())
            {
                return;
            }
            std::string name = std::move(consumer);
            consumer.clear();
            if (!client || client->closed.load() || !client->connected.load() || !runtime)
            {
                return;
            }
            auto cleanup = nats_start_request(
                client, runtime, "$JS.API.CONSUMER.DELETE." + stream + "." + name, std::string(), timeout_ms, std::string());
            cleanup->internal = true;
            cleanup->native_completion = [](const NatsCompletion&) {};
        }

        void NatsObjectOp::finish(
            kind result_type, bool ok, const std::string& result_value, const std::string& result_info, const std::string& code,
            const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            cleanup_consumer();
            std::shared_ptr<Runtime> rt = runtime;
            if (!rt || rt->closed.load())
            {
                return;
            }
            NatsObjectResultEvent event;
            event.target = make_event_target(*this);
            event.type = result_type == kind::put    ? NatsObjectResultEvent::kind::put
                : result_type == kind::get           ? NatsObjectResultEvent::kind::get
                : result_type == kind::info          ? NatsObjectResultEvent::kind::info
                : result_type == kind::delete_object ? NatsObjectResultEvent::kind::delete_object
                : result_type == kind::list          ? NatsObjectResultEvent::kind::list
                : result_type == kind::create        ? NatsObjectResultEvent::kind::create
                                                     : NatsObjectResultEvent::kind::error;
            event.ok = ok;
            event.value = result_value;
            event.info_json = result_info;
            event.error_code = code;
            event.error_message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsObjectOp::release(lua_State* L)
        {
            finished.store(true);
            if (runtime)
            {
                if (auto self = weak_from_this().lock())
                {
                    runtime->retire_event_target(self);
                }
            }
            else
            {
                closed.store(true);
            }
            unref_ref(L, resume_ref);
            unref_self_reference(L, self_ref);
        }

        bool NatsObjectOp::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<NatsObjectResultEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<NatsObjectOp> op = std::static_pointer_cast<NatsObjectOp>(self);
            int resume = op->resume_ref;
            op->resume_ref = LUA_NOREF;
            if (resume != LUA_NOREF && resume != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, resume);
                int nargs = 0;
                if (event->ok)
                {
                    json parsed = json::parse(event->info_json, nullptr, false);
                    if (event->type == NatsObjectResultEvent::kind::get)
                    {
                        push_string(L, event->value);
                        std::string error;
                        if (parsed.is_discarded() || !json_to_lua_value(L, parsed, 0, error))
                        {
                            lua_pop(L, 1);
                            lua_pushnil(L);
                            push_nats_error(L, "invalid_response", error.empty() ? "invalid object metadata" : error, 0);
                            nargs = 2;
                        }
                        else
                        {
                            nargs = 2;
                        }
                    }
                    else
                    {
                        std::string error;
                        if (parsed.is_discarded() || !json_to_lua_value(L, parsed, 0, error))
                        {
                            lua_pushnil(L);
                            push_nats_error(L, "invalid_response", error.empty() ? "invalid object response" : error, 0);
                            nargs = 2;
                        }
                        else if (event->type == NatsObjectResultEvent::kind::list && !parsed.is_array())
                        {
                            lua_pop(L, 1);
                            lua_createtable(L, 0, 0);
                            nargs = 1;
                        }
                        else
                        {
                            nargs = 1;
                        }
                    }
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, event->error_code, event->error_message, 0);
                    nargs = 2;
                }
                pcall_callback(L, nargs, 0, "nats object store");
                lua_settop(L, top);
                luaL_unref(L, LUA_REGISTRYINDEX, resume);
            }
            op->value.clear();
            op->value.shrink_to_fit();
            unref_self_reference(L, op->self_ref);
            if (auto rt = op->runtime)
            {
                rt->retire_event_target(op);
            }
            return true;
        }

        void NatsKvOp::start()
        {
            auto c = client;
            if (!c || c->closed.load() || c->io_closed.load())
            {
                finish_error("closed", "client is closed");
                return;
            }
            json config;
            config["ack_policy"] = "none";
            if (type == kind::keys)
            {
                config["deliver_policy"] = "last_per_subject";
                std::string pattern = filter.empty() ? std::string(">") : filter;
                config["filter_subject"] = "$KV." + bucket + "." + pattern;
            }
            else
            {
                config["deliver_policy"] = "all";
                config["filter_subject"] = "$KV." + bucket + "." + key;
            }
            create_request = nats_start_request(c, runtime, "$JS.API.CONSUMER.CREATE." + stream, config.dump(), timeout_ms, std::string());
            create_request->internal = true;
            auto self = shared_from_this();
            create_request->native_completion = [self](const NatsCompletion& completion) { self->on_consumer(completion); };
        }

        void NatsKvOp::on_consumer(const NatsCompletion& completion)
        {
            if (completion.type != NatsCompletion::kind::response)
            {
                finish_error(completion.error_code.empty() ? "connection_closed" : completion.error_code, completion.error_message);
                return;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_object())
            {
                auto error = parsed.find("error");
                if (error != parsed.end() && !error->is_null())
                {
                    std::string description = "jetstream api error";
                    if (error->is_object())
                    {
                        auto found = error->find("description");
                        if (found != error->end() && found->is_string())
                        {
                            description = found->get<std::string>();
                        }
                    }
                    finish_error("api_error", description);
                    return;
                }
            }
            if (completion.status >= 300)
            {
                finish_error("api_error", "jetstream api status " + std::to_string(completion.status));
                return;
            }
            std::string name;
            if (parsed.is_object())
            {
                auto found = parsed.find("name");
                if (found != parsed.end() && found->is_string())
                {
                    name = found->get<std::string>();
                }
            }
            if (name.empty())
            {
                finish_error("invalid_response", "consumer response has no name");
                return;
            }
            consumer = name;
            start_pull();
        }

        void NatsKvOp::start_pull()
        {
            auto c = client;
            if (!c || c->closed.load() || c->io_closed.load())
            {
                finish_error("closed", "client is closed");
                return;
            }
            pull = nats_start_pull(c, runtime, stream, consumer, 1000, timeout_ms, 0, true);
            auto self = shared_from_this();
            pull->native_completion =
                [self](const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message) {
                    self->on_pull(result, has_error, code, message);
                };
        }

        void NatsKvOp::on_pull(const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message)
        {
            if (has_error)
            {
                finish_error(code.empty() ? "connection_closed" : code, message);
                return;
            }
            messages = result;
            delete_consumer();
            if (type == kind::keys)
            {
                finish_keys();
            }
            else
            {
                finish_history();
            }
        }

        void NatsKvOp::delete_consumer()
        {
            auto c = client;
            if (!c || c->closed.load() || consumer.empty())
            {
                return;
            }
            auto request = nats_start_request(
                c, runtime, "$JS.API.CONSUMER.DELETE." + stream + "." + consumer, std::string(), timeout_ms, std::string());
            request->internal = true;
            request->native_completion = [](const NatsCompletion&) {};
        }

        void NatsKvOp::finish_keys()
        {
            std::string prefix = "$KV." + bucket + ".";
            std::vector<std::string> keys;
            keys.reserve(messages.size());
            for (const auto& message : messages)
            {
                if (message.subject.size() <= prefix.size() || message.subject.compare(0, prefix.size(), prefix) != 0)
                {
                    continue;
                }
                std::string op = ascii_lower(header_value(message.headers, "KV-Operation"));
                if (op == "del" || op == "purge")
                {
                    continue;
                }
                keys.push_back(message.subject.substr(prefix.size()));
            }
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
            NatsKvResultEvent event;
            event.type = NatsKvResultEvent::kind::keys;
            event.keys = std::move(keys);
            finish(std::move(event));
        }

        void NatsKvOp::finish_history()
        {
            if (messages.empty())
            {
                finish_error("not_found", "key not found");
                return;
            }
            NatsKvResultEvent event;
            event.type = NatsKvResultEvent::kind::history;
            finish(std::move(event));
        }

        void NatsKvOp::finish_error(const std::string& code, const std::string& message)
        {
            NatsKvResultEvent event;
            event.type = NatsKvResultEvent::kind::error;
            event.error_code = code;
            event.error_message = message;
            finish(std::move(event));
        }

        void NatsKvOp::finish(NatsKvResultEvent event)
        {
            if (finished.exchange(true))
            {
                return;
            }
            std::shared_ptr<Runtime> rt = runtime;
            if (!rt || rt->closed.load())
            {
                return;
            }
            event.target = make_event_target(*this);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        bool NatsKvOp::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<NatsKvResultEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<NatsKvOp> op = std::static_pointer_cast<NatsKvOp>(self);
            int resume = op->resume_ref;
            op->resume_ref = LUA_NOREF;
            int keep = op->self_ref;
            op->self_ref = LUA_NOREF;
            if (resume != LUA_NOREF && resume != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, resume);
                int nargs = 0;
                if (event->type == NatsKvResultEvent::kind::keys)
                {
                    lua_createtable(L, static_cast<int>(event->keys.size()), 0);
                    int position = 1;
                    for (const auto& key : event->keys)
                    {
                        push_string(L, key);
                        lua_rawseti(L, -2, position++);
                    }
                    nargs = 1;
                }
                else if (event->type == NatsKvResultEvent::kind::history)
                {
                    std::string prefix = "$KV." + op->bucket + ".";
                    lua_createtable(L, static_cast<int>(op->messages.size()), 0);
                    int position = 1;
                    for (const auto& message : op->messages)
                    {
                        std::string entry_key = message.subject;
                        if (entry_key.size() > prefix.size() && entry_key.compare(0, prefix.size(), prefix) == 0)
                        {
                            entry_key = entry_key.substr(prefix.size());
                        }
                        lua_createtable(L, 0, 4);
                        push_string(L, entry_key);
                        lua_setfield(L, -2, "key");
                        push_string(L, message.payload);
                        lua_setfield(L, -2, "value");
                        long long revision = std::strtoll(header_value(message.headers, "Nats-Sequence").c_str(), nullptr, 10);
                        lua_pushinteger(L, static_cast<lua_Integer>(revision));
                        lua_setfield(L, -2, "revision");
                        std::string operation = header_value(message.headers, "KV-Operation");
                        if (operation.empty())
                        {
                            operation = "PUT";
                        }
                        push_string(L, operation);
                        lua_setfield(L, -2, "operation");
                        lua_rawseti(L, -2, position++);
                    }
                    nargs = 1;
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, event->error_code, event->error_message, 0);
                    nargs = 2;
                }
                pcall_callback(L, nargs, 0, "nats kv operation");
                lua_settop(L, top);
                luaL_unref(L, LUA_REGISTRYINDEX, resume);
            }
            if (keep != LUA_NOREF && keep != LUA_REFNIL)
            {
                int token = keep;
                unref_self_reference(L, token);
            }
            if (auto rt = op->runtime)
            {
                rt->retire_event_target(op);
            }
            return true;
        }

        void NatsKvOp::release(lua_State* L)
        {
            finished.store(true);
            if (runtime)
            {
                if (auto self = weak_from_this().lock())
                {
                    runtime->retire_event_target(self);
                }
            }
            else
            {
                closed.store(true);
            }
            unref_ref(L, resume_ref);
            unref_self_reference(L, self_ref);
        }

        void push_kvop_userdata(lua_State* L, const std::shared_ptr<NatsKvOp>& op)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(NatsKvOpBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(NatsKvOpBox));
#endif
            new (memory) NatsKvOpBox{ op };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.kvop");
            lua_setmetatable(L, -2);
            op->self_ref = register_self_reference(L, -1, true);
        }

        int nats_kvop_gc(lua_State* L)
        {
            NatsKvOpBox* box = static_cast<NatsKvOpBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->op)
                {
                    box->op->release(L);
                }
                box->~NatsKvOpBox();
            }
            return 0;
        }

        int nats_kvop_await_thunk(lua_State* L)
        {
            NatsKvOpBox* box = static_cast<NatsKvOpBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.kvop"));
            if (!box->op || box->op->finished.load())
            {
                return 0;
            }
            luaL_checktype(L, 1, LUA_TFUNCTION);
            lua_pushvalue(L, 1);
            box->op->resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            box->op->start();
            return 0;
        }

        void push_consumeop_userdata(lua_State* L, const std::shared_ptr<NatsConsumeOp>& op)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(NatsConsumeOpBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(NatsConsumeOpBox));
#endif
            new (memory) NatsConsumeOpBox{ op };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.consumeop");
            lua_setmetatable(L, -2);
            op->self_ref = register_self_reference(L, -1, true);
        }

        int nats_consumeop_gc(lua_State* L)
        {
            NatsConsumeOpBox* box = static_cast<NatsConsumeOpBox*>(luaL_checkudata(L, 1, "selenite.nats.consumeop"));
            if (box != nullptr)
            {
                if (box->op)
                {
                    box->op->release(L);
                }
                box->~NatsConsumeOpBox();
            }
            return 0;
        }

        int nats_consumeop_await_thunk(lua_State* L)
        {
            NatsConsumeOpBox* box = static_cast<NatsConsumeOpBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.consumeop"));
            if (!box->op || box->op->finished.load())
            {
                return 0;
            }
            luaL_checktype(L, 1, LUA_TFUNCTION);
            lua_pushvalue(L, 1);
            box->op->resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            box->op->start();
            return 0;
        }

        int js_consume(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t consumer_len = 0;
            const char* consumer_value = luaL_checklstring(L, 3, &consumer_len);
            std::string consumer(consumer_value, consumer_len);
            if (!valid_literal_token(stream) || !valid_literal_token(consumer))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!lua_isnoneornil(L, 4) && !lua_istable(L, 4))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string queue;
            std::string deliver_subject;
            int on_message_ref = LUA_NOREF;
            long timeout_ms = js->timeout_ms;
            bool create_consumer = false;
            json config = json::object();
            if (lua_istable(L, 4))
            {
                table_string(L, 4, "queue", queue);
                table_string(L, 4, "deliver_subject", deliver_subject);
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
                on_message_ref = take_handler(L, 4, "on_message");
                lua_getfield(L, 4, "config");
                if (!lua_isnil(L, -1))
                {
                    if (!lua_istable(L, -1) || !read_table_json(L, -1, config) || !config.is_object())
                    {
                        lua_pop(L, 1);
                        unref_ref(L, on_message_ref);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    create_consumer = true;
                }
                lua_pop(L, 1);
            }
            if (!queue.empty() && !valid_subject_token(queue))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (create_consumer)
            {
                if (config.contains("name") && config["name"].is_string() && config["name"].get<std::string>() != consumer)
                {
                    unref_ref(L, on_message_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (config.contains("durable_name") && config["durable_name"].is_string() && config["durable_name"].get<std::string>() != consumer)
                {
                    unref_ref(L, on_message_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                config["name"] = consumer;
                if (deliver_subject.empty() && config.contains("deliver_subject"))
                {
                    if (!config["deliver_subject"].is_string())
                    {
                        unref_ref(L, on_message_ref);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    deliver_subject = config["deliver_subject"].get<std::string>();
                }
            }
            if (!deliver_subject.empty() && !valid_literal_subject(deliver_subject))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            auto client = js->client.lock();
            if (!client_ready(L, client))
            {
                unref_ref(L, on_message_ref);
                return 2;
            }
            std::shared_ptr<Runtime> rt = js->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsConsumeOp>();
            op->runtime = rt;
            op->client = client;
            op->stream = stream;
            op->consumer = consumer;
            op->queue = queue;
            op->deliver_subject = deliver_subject;
            op->timeout_ms = timeout_ms;
            op->create_consumer = create_consumer;
            op->config = std::move(config);
            op->on_message_ref = on_message_ref;
            if (!rt->add_event_target(op))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_consumeop_userdata(L, op);
            lua_pushcclosure(L, &nats_consumeop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int js_pull(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t consumer_len = 0;
            const char* consumer_value = luaL_checklstring(L, 3, &consumer_len);
            std::string consumer(consumer_value, consumer_len);
            if (!valid_literal_token(stream) || !valid_literal_token(consumer))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            long long batch_value = 1;
            long timeout_ms = js->timeout_ms;
            long expires_ms = js->timeout_ms;
            bool no_wait = false;
            if (lua_istable(L, 4))
            {
                batch_value = static_cast<long long>(table_integer(L, 4, "batch", 1));
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
                expires_ms = table_integer(L, 4, "expires_ms", timeout_ms);
                no_wait = table_bool(L, 4, "no_wait", false);
            }
            if (batch_value < 1)
            {
                batch_value = 1;
            }
            if (batch_value > 1000)
            {
                batch_value = 1000;
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            if (expires_ms < 0)
            {
                expires_ms = 0;
            }

            auto client = js->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = js->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto pull = nats_start_pull(client, rt, stream, consumer, static_cast<std::size_t>(batch_value), timeout_ms, expires_ms, no_wait);

            push_state_userdata(L, pull, "selenite.nats.pull");
            unref_self_reference(L, pull->self_ref);
            lua_pushvalue(L, -1);
            lua_pushcclosure(L, &js_pull_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int kv_watch(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::string pattern = ">";
            if (!lua_isnoneornil(L, 2))
            {
                std::size_t length = 0;
                const char* value = luaL_checklstring(L, 2, &length);
                pattern.assign(value, length);
            }
            if (pattern.empty() || !valid_subject_token(pattern))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string queue;
            int on_message_ref = LUA_NOREF;
            if (lua_istable(L, 3))
            {
                table_string(L, 3, "queue", queue);
                on_message_ref = take_handler(L, 3, "on_message");
            }
            if (!queue.empty() && !valid_subject_token(queue))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                unref_ref(L, on_message_ref);
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            std::string prefix = "$KV." + kv->bucket + ".";
            auto sub = nats_subscribe_internal(client, rt, prefix + pattern, queue, on_message_ref, false, prefix);
            push_subscription_userdata(L, sub);
            return 1;
        }

        int kv_put(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            std::size_t value_len = 0;
            const char* value_value = luaL_checklstring(L, 3, &value_len);
            std::string value(value_value, value_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, value, 3, std::string());
        }

        int kv_get(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json request_json;
            request_json["last_by_subj"] = "$KV." + kv->bucket + "." + key;
            return kv_queue_request(L, kv, "$JS.API.DIRECT.GET." + kv->stream, request_json.dump(), 2, std::string());
        }

        int kv_delete(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string headers = "NATS/1.0\r\nKV-Operation: DEL\r\n\r\n";
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, std::string(), 3, headers);
        }

        int kv_revision(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json request_json;
            request_json["last_by_subj"] = "$KV." + kv->bucket + "." + key;
            return kv_queue_request(L, kv, "$JS.API.DIRECT.GET." + kv->stream, request_json.dump(), 4, std::string());
        }

        int kv_cas(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            std::size_t value_len = 0;
            const char* value_value = luaL_checklstring(L, 3, &value_len);
            std::string value(value_value, value_len);
            if (key.empty() || !valid_subject_token(key) || lua_type(L, 4) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long long revision = static_cast<long long>(lua_tointeger(L, 4));
            if (revision < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string headers = "NATS/1.0\r\nNats-Expected-Last-Subject-Sequence: " + std::to_string(revision) + "\r\n\r\n";
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, value, 3, headers);
        }

        int kv_purge(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string headers = "NATS/1.0\r\nKV-Operation: PURGE\r\nNats-Rollup: sub\r\n\r\n";
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, std::string(), 3, headers);
        }

        int kv_keys(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::string filter = ">";
            if (!lua_isnoneornil(L, 2))
            {
                std::size_t filter_len = 0;
                const char* filter_value = luaL_checklstring(L, 2, &filter_len);
                filter.assign(filter_value, filter_len);
            }
            if (filter.empty() || !valid_subject_token(filter))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsKvOp>();
            op->type = NatsKvOp::kind::keys;
            op->client = client;
            op->runtime = rt;
            op->bucket = kv->bucket;
            op->stream = kv->stream;
            op->filter = filter;
            op->timeout_ms = kv->timeout_ms;
            if (!rt->add_event_target(op))
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_kvop_userdata(L, op);
            lua_pushcclosure(L, &nats_kvop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int kv_history(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsKvOp>();
            op->type = NatsKvOp::kind::history;
            op->client = client;
            op->runtime = rt;
            op->bucket = kv->bucket;
            op->stream = kv->stream;
            op->key = key;
            op->timeout_ms = kv->timeout_ms;
            if (!rt->add_event_target(op))
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_kvop_userdata(L, op);
            lua_pushcclosure(L, &nats_kvop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int kv_get_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            auto not_found = [&]() {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "not_found");
                lua_setfield(L, -2, "code");
                lua_pushstring(L, "key not found");
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
            };
            if (completion.status == 404 || completion.status >= 400)
            {
                not_found();
                return 0;
            }
            if (completion.payload.empty() && header_value(completion.headers, "Nats-Sequence").empty())
            {
                not_found();
                return 0;
            }
            if (completion.payload[0] == '{')
            {
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object())
                {
                    auto found = parsed.find("error");
                    if (found != parsed.end() && found->is_object())
                    {
                        lua_pushnil(L);
                        push_api_error(L, *found);
                        lua_call(L, 2, 0);
                        return 0;
                    }
                }
            }
            std::string kv_op = ascii_lower(header_value(completion.headers, "KV-Operation"));
            if (kv_op == "del" || kv_op == "purge")
            {
                not_found();
                return 0;
            }
            long long revision = 0;
            std::string sequence = header_value(completion.headers, "Nats-Sequence");
            if (!sequence.empty())
            {
                revision = std::strtoll(sequence.c_str(), nullptr, 10);
            }
            push_string(L, completion.payload);
            lua_pushinteger(L, static_cast<lua_Integer>(revision));
            lua_call(L, 2, 0);
            return 0;
        }

        int kv_revision_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_object())
            {
                auto found = parsed.find("error");
                if (found != parsed.end() && !found->is_null())
                {
                    lua_pushnil(L);
                    push_api_error(L, *found);
                    lua_call(L, 2, 0);
                    return 0;
                }
            }
            if (completion.status >= 300)
            {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "api_error");
                lua_setfield(L, -2, "code");
                lua_pushfstring(L, "jetstream api status %d", completion.status);
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
                return 0;
            }
            if (parsed.is_discarded() || !parsed.is_object())
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", "jetstream response is not valid json", request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            long long seq = 0;
            auto sequence = parsed.find("seq");
            if (sequence != parsed.end() && sequence->is_number())
            {
                seq = sequence->get<long long>();
            }
            lua_pushinteger(L, static_cast<lua_Integer>(seq));
            lua_call(L, 1, 0);
            return 0;
        }

        int kv_revision_only_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            auto not_found = [&]() {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "not_found");
                lua_setfield(L, -2, "code");
                lua_pushstring(L, "key not found");
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
            };
            if (completion.status == 404 || completion.status >= 400)
            {
                not_found();
                return 0;
            }
            std::string op = ascii_lower(header_value(completion.headers, "KV-Operation"));
            if (op == "del" || op == "purge")
            {
                not_found();
                return 0;
            }
            std::string sequence = header_value(completion.headers, "Nats-Sequence");
            if (sequence.empty())
            {
                not_found();
                return 0;
            }
            long long revision = std::strtoll(sequence.c_str(), nullptr, 10);
            lua_pushinteger(L, static_cast<lua_Integer>(revision));
            lua_call(L, 1, 0);
            return 0;
        }

        int js_names_response(lua_State* L, const char* field)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            if (completion.status >= 300)
            {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "api_error");
                lua_setfield(L, -2, "code");
                lua_pushfstring(L, "jetstream api status %d", completion.status);
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
                return 0;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", "jetstream response is not valid json", request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            auto error = parsed.find("error");
            if (error != parsed.end() && !error->is_null())
            {
                lua_pushnil(L);
                push_api_error(L, *error);
                lua_call(L, 2, 0);
                return 0;
            }
            auto names = parsed.find(field);
            if (names == parsed.end() || !names->is_array())
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", "jetstream response has no name list", request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            lua_createtable(L, static_cast<int>(names->size()), 0);
            int position = 1;
            for (const auto& name : *names)
            {
                if (name.is_string())
                {
                    push_string(L, name.get<std::string>());
                    lua_rawseti(L, -2, position++);
                }
            }
            lua_call(L, 1, 0);
            return 0;
        }

        int js_stream_names_response(lua_State* L)
        {
            return js_names_response(L, "streams");
        }

        int js_consumer_names_response(lua_State* L)
        {
            return js_names_response(L, "consumers");
        }

        int js_handle_new(lua_State* L)
        {
            auto client = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = client->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto js = std::make_shared<NatsJsState>();
            js->id = rt->next_id.fetch_add(1);
            js->runtime = rt;
            js->client = client;
            if (lua_istable(L, 2))
            {
                js->timeout_ms = table_integer(L, 2, "timeout_ms", k_nats_default_request_timeout_ms);
            }
            push_state_userdata(L, js, "selenite.nats.jetstream");
            unref_self_reference(L, js->self_ref);
            return 1;
        }

        bool valid_bucket_name(const std::string& bucket)
        {
            return valid_literal_token(bucket);
        }

        int kv_handle_new(lua_State* L)
        {
            auto client = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            std::size_t bucket_len = 0;
            const char* bucket_value = luaL_checklstring(L, 2, &bucket_len);
            std::string bucket(bucket_value, bucket_len);
            if (!valid_bucket_name(bucket))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = client->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto kv = std::make_shared<NatsKvState>();
            kv->id = rt->next_id.fetch_add(1);
            kv->runtime = rt;
            kv->client = client;
            kv->bucket = bucket;
            kv->stream = "KV_" + bucket;
            if (lua_istable(L, 3))
            {
                kv->timeout_ms = table_integer(L, 3, "timeout_ms", k_nats_default_request_timeout_ms);
            }
            push_state_userdata(L, kv, "selenite.nats.kv");
            unref_self_reference(L, kv->self_ref);
            return 1;
        }

        int nats_js_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "stream_create") == 0)
                {
                    fn = &js_stream_create;
                }
                else if (std::strcmp(key, "stream_info") == 0)
                {
                    fn = &js_stream_info;
                }
                else if (std::strcmp(key, "stream_delete") == 0)
                {
                    fn = &js_stream_delete;
                }
                else if (std::strcmp(key, "stream_list") == 0)
                {
                    fn = &js_stream_list;
                }
                else if (std::strcmp(key, "stream_update") == 0)
                {
                    fn = &js_stream_update;
                }
                else if (std::strcmp(key, "stream_names") == 0)
                {
                    fn = &js_stream_names;
                }
                else if (std::strcmp(key, "stream_purge") == 0)
                {
                    fn = &js_stream_purge;
                }
                else if (std::strcmp(key, "consumer_names") == 0)
                {
                    fn = &js_consumer_names;
                }
                else if (std::strcmp(key, "publish") == 0)
                {
                    fn = &js_publish;
                }
                else if (std::strcmp(key, "consumer_create") == 0)
                {
                    fn = &js_consumer_create;
                }
                else if (std::strcmp(key, "consumer_info") == 0)
                {
                    fn = &js_consumer_info;
                }
                else if (std::strcmp(key, "consumer_delete") == 0)
                {
                    fn = &js_consumer_delete;
                }
                else if (std::strcmp(key, "consumer_list") == 0)
                {
                    fn = &js_consumer_list;
                }
                else if (std::strcmp(key, "stream_get_message") == 0)
                {
                    fn = &js_stream_get_message;
                }
                else if (std::strcmp(key, "stream_delete_message") == 0)
                {
                    fn = &js_stream_delete_message;
                }
                else if (std::strcmp(key, "durable") == 0)
                {
                    fn = &js_durable;
                }
                else if (std::strcmp(key, "request") == 0)
                {
                    fn = &js_request;
                }
                else if (std::strcmp(key, "consume") == 0)
                {
                    fn = &js_consume;
                }
                else if (std::strcmp(key, "pull") == 0)
                {
                    fn = &js_pull;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto js = check_js(L, 1);
                        lua_pushinteger(L, static_cast<lua_Integer>(js->id));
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

        int nats_kv_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "put") == 0)
                {
                    fn = &kv_put;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = &kv_get;
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = &kv_delete;
                }
                else if (std::strcmp(key, "keys") == 0)
                {
                    fn = &kv_keys;
                }
                else if (std::strcmp(key, "revision") == 0)
                {
                    fn = &kv_revision;
                }
                else if (std::strcmp(key, "cas") == 0)
                {
                    fn = &kv_cas;
                }
                else if (std::strcmp(key, "purge") == 0)
                {
                    fn = &kv_purge;
                }
                else if (std::strcmp(key, "history") == 0)
                {
                    fn = &kv_history;
                }
                else if (std::strcmp(key, "watch") == 0)
                {
                    fn = &kv_watch;
                }
                else if (std::strcmp(key, "bucket") == 0)
                {
                    fn = [](lua_State* L) {
                        auto kv = check_kv(L, 1);
                        push_string(L, kv->bucket);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto kv = check_kv(L, 1);
                        lua_pushinteger(L, static_cast<lua_Integer>(kv->id));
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

        std::shared_ptr<NatsObjectState> check_object(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsObjectState>*>(luaL_checkudata(L, index, "selenite.nats.object_store"))->state;
        }

        void push_objectop_userdata(lua_State* L, const std::shared_ptr<NatsObjectOp>& op)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(NatsObjectOpBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(NatsObjectOpBox));
#endif
            new (memory) NatsObjectOpBox{ op };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.objectop");
            lua_setmetatable(L, -2);
            op->self_ref = register_self_reference(L, -1, true);
        }

        int nats_objectop_gc(lua_State* L)
        {
            NatsObjectOpBox* box = static_cast<NatsObjectOpBox*>(luaL_checkudata(L, 1, "selenite.nats.objectop"));
            if (box != nullptr)
            {
                if (box->op)
                {
                    box->op->release(L);
                }
                box->~NatsObjectOpBox();
            }
            return 0;
        }

        int nats_objectop_await_thunk(lua_State* L)
        {
            NatsObjectOpBox* box = static_cast<NatsObjectOpBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.objectop"));
            if (!box->op || box->op->finished.load())
            {
                return 0;
            }
            luaL_checktype(L, 1, LUA_TFUNCTION);
            lua_pushvalue(L, 1);
            box->op->resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            box->op->start();
            return 0;
        }

        int object_yield(lua_State* L, const std::shared_ptr<NatsObjectOp>& op)
        {
            std::shared_ptr<Runtime> rt = op->runtime;
            if (!rt || !rt->add_event_target(op))
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_objectop_userdata(L, op);
            lua_pushcclosure(L, &nats_objectop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int object_create(lua_State* L)
        {
            auto obj = check_object(L, 1);
            json config = json::object();
            if (!lua_isnoneornil(L, 2))
            {
                if (!lua_istable(L, 2) || !read_table_json(L, 2, config) || !config.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            config["name"] = obj->stream;
            if (!config.contains("subjects"))
            {
                config["subjects"] = json::array({ "$O." + obj->bucket + ".C.>", "$O." + obj->bucket + ".M.>" });
            }
            if (!config.contains("allow_rollup_hdrs"))
            {
                config["allow_rollup_hdrs"] = true;
            }
            if (!config.contains("allow_direct"))
            {
                config["allow_direct"] = true;
            }
            if (!config.contains("discard"))
            {
                config["discard"] = "new";
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::create;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->timeout_ms = obj->timeout_ms;
            op->config = std::move(config);
            return object_yield(L, op);
        }

        int object_put(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t data_len = 0;
            const char* data_value = luaL_checklstring(L, 3, &data_len);
            std::string data(data_value, data_len);
            std::size_t chunk_size = obj->chunk_size;
            json meta = json::object();
            bool options_ok = true;
            if (!lua_isnoneornil(L, 4) && !lua_istable(L, 4))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (lua_istable(L, 4))
            {
                long configured = table_integer(L, 4, "chunk_size", static_cast<long>(obj->chunk_size));
                if (configured > 0)
                {
                    chunk_size = static_cast<std::size_t>(configured);
                }
                std::string description;
                if (table_string(L, 4, "description", description))
                {
                    meta["description"] = description;
                }
                lua_getfield(L, 4, "headers");
                if (!lua_isnil(L, -1))
                {
                    if (!lua_istable(L, -1))
                    {
                        options_ok = false;
                        lua_pop(L, 1);
                    }
                    else
                    {
                        json headers = json::object();
                        bool headers_ok = true;
                        lua_pushnil(L);
                        while (lua_next(L, -2) != 0)
                        {
                            if (lua_type(L, -2) != LUA_TSTRING)
                            {
                                headers_ok = false;
                                lua_pop(L, 2);
                                break;
                            }
                            std::size_t key_len = 0;
                            const char* key_value = lua_tolstring(L, -2, &key_len);
                            if (key_value == nullptr || !valid_header_name(key_value, key_len))
                            {
                                headers_ok = false;
                                lua_pop(L, 2);
                                break;
                            }
                            json values = json::array();
                            if (lua_type(L, -1) == LUA_TSTRING)
                            {
                                std::size_t value_len = 0;
                                const char* value_text = lua_tolstring(L, -1, &value_len);
                                values.push_back(std::string(value_text != nullptr ? value_text : "", value_len));
                            }
                            else if (lua_istable(L, -1))
                            {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
                                int count = static_cast<int>(lua_rawlen(L, -1));
#else
                                int count = static_cast<int>(lua_objlen(L, -1));
#endif
                                for (int index = 1; index <= count; ++index)
                                {
                                    lua_rawgeti(L, -1, index);
                                    if (lua_type(L, -1) != LUA_TSTRING)
                                    {
                                        headers_ok = false;
                                        lua_pop(L, 1);
                                        break;
                                    }
                                    std::size_t value_len = 0;
                                    const char* value_text = lua_tolstring(L, -1, &value_len);
                                    values.push_back(std::string(value_text != nullptr ? value_text : "", value_len));
                                    lua_pop(L, 1);
                                }
                            }
                            else
                            {
                                headers_ok = false;
                            }
                            if (!headers_ok)
                            {
                                lua_pop(L, 2);
                                break;
                            }
                            headers[std::string(key_value, key_len)] = std::move(values);
                            lua_pop(L, 1);
                        }
                        lua_pop(L, 1);
                        if (!headers_ok)
                        {
                            options_ok = false;
                        }
                        else
                        {
                            meta["headers"] = std::move(headers);
                        }
                    }
                }
                else
                {
                    lua_pop(L, 1);
                }
                lua_getfield(L, 4, "metadata");
                if (lua_istable(L, -1))
                {
                    json value;
                    std::string error;
                    if (!json_lua_to_json(L, -1, value, 0, error))
                    {
                        options_ok = false;
                    }
                    else
                    {
                        meta["metadata"] = std::move(value);
                    }
                }
                lua_pop(L, 1);
            }
            if (!options_ok || chunk_size == 0 || data.size() > 512ULL * 1024 * 1024)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::put;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->chunk_size = chunk_size;
            op->value = std::move(data);
            op->nuid = random_token();
            if (op->nuid.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "internal");
                return 2;
            }
            op->chunks_total = op->value.empty() ? 0 : op->value.size() / chunk_size + (op->value.size() % chunk_size != 0 ? 1 : 0);
            if (op->chunks_total > 100000)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            op->chunk_subject = "$O." + obj->bucket + ".C." + op->nuid;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            auto digest = sha256_digest(reinterpret_cast<const unsigned char*>(op->value.data()), op->value.size());
            op->meta = std::move(meta);
            op->meta["name"] = name;
            op->meta["bucket"] = obj->bucket;
            op->meta["nuid"] = op->nuid;
            op->meta["size"] = static_cast<unsigned long long>(op->value.size());
            op->meta["chunks"] = static_cast<unsigned long long>(op->chunks_total);
            op->meta["digest"] = "SHA-256=" + base64url_encode_padded(digest.data(), digest.size());
            return object_yield(L, op);
        }

        int object_get(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::get;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            if (lua_istable(L, 3))
            {
                op->show_deleted = table_bool(L, 3, "show_deleted", false);
            }
            return object_yield(L, op);
        }

        int object_info(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::info;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            if (lua_istable(L, 3))
            {
                op->show_deleted = table_bool(L, 3, "show_deleted", false);
            }
            return object_yield(L, op);
        }

        int object_delete(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::delete_object;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            return object_yield(L, op);
        }

        int object_list(lua_State* L)
        {
            auto obj = check_object(L, 1);
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::list;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->timeout_ms = obj->timeout_ms;
            if (lua_istable(L, 2))
            {
                op->show_deleted = table_bool(L, 2, "show_deleted", false);
            }
            return object_yield(L, op);
        }

        int object_handle_new(lua_State* L)
        {
            auto client = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            std::size_t bucket_len = 0;
            const char* bucket_value = luaL_checklstring(L, 2, &bucket_len);
            std::string bucket(bucket_value, bucket_len);
            if (!valid_bucket_name(bucket))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = client->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto obj = std::make_shared<NatsObjectState>();
            obj->id = rt->next_id.fetch_add(1);
            obj->runtime = rt;
            obj->client = client;
            obj->bucket = bucket;
            obj->stream = "OBJ_" + bucket;
            if (lua_istable(L, 3))
            {
                obj->timeout_ms = table_integer(L, 3, "timeout_ms", k_nats_default_request_timeout_ms);
                long configured_chunk = table_integer(L, 3, "chunk_size", 128 * 1024);
                if (configured_chunk > 0)
                {
                    obj->chunk_size = static_cast<std::size_t>(configured_chunk);
                }
            }
            push_state_userdata(L, obj, "selenite.nats.object_store");
            unref_self_reference(L, obj->self_ref);
            return 1;
        }

        int nats_object_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "create") == 0)
                {
                    fn = &object_create;
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = &object_put;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = &object_get;
                }
                else if (std::strcmp(key, "info") == 0)
                {
                    fn = &object_info;
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = &object_delete;
                }
                else if (std::strcmp(key, "list") == 0)
                {
                    fn = &object_list;
                }
                else if (std::strcmp(key, "bucket") == 0)
                {
                    fn = [](lua_State* L) {
                        auto obj = check_object(L, 1);
                        push_string(L, obj->bucket);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto obj = check_object(L, 1);
                        lua_pushinteger(L, static_cast<lua_Integer>(obj->id));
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

        int nats_object_gc(lua_State* L)
        {
            return state_gc<NatsObjectState>(L);
        }

        int nats_js_gc(lua_State* L)
        {
            return state_gc<NatsJsState>(L);
        }

        int nats_kv_gc(lua_State* L)
        {
            return state_gc<NatsKvState>(L);
        }

        int nats_pull_gc(lua_State* L)
        {
            return state_gc<NatsPull>(L);
        }

        int nats_pull_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr && std::strcmp(key, "id") == 0)
            {
                fn = [](lua_State* L) {
                    auto pull = check_pull(L, 1);
                    lua_pushinteger(L, static_cast<lua_Integer>(pull->id));
                    return 1;
                };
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

        int nats_js_message_ack(lua_State* L)
        {
            auto box = static_cast<NatsJsMessageBox*>(luaL_checkudata(L, 1, "selenite.nats.jsmsg"));
            if (!box->message)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (box->message->reply.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "no_reply");
                return 2;
            }
            auto client = box->message->client.lock();
            bool ok = nats_publish_raw(client, box->message->reply, "+ACK");
            if (!ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_js_message_nack(lua_State* L)
        {
            auto box = static_cast<NatsJsMessageBox*>(luaL_checkudata(L, 1, "selenite.nats.jsmsg"));
            if (!box->message)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (box->message->reply.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "no_reply");
                return 2;
            }
            auto client = box->message->client.lock();
            bool ok = nats_publish_raw(client, box->message->reply, "-NAK");
            if (!ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_js_message_index(lua_State* L)
        {
            auto box = static_cast<NatsJsMessageBox*>(luaL_checkudata(L, 1, "selenite.nats.jsmsg"));
            if (!box->message)
            {
                lua_pushnil(L);
                return 1;
            }
            const char* key = lua_tolstring(L, 2, nullptr);
            if (key != nullptr)
            {
                if (std::strcmp(key, "subject") == 0)
                {
                    push_string(L, box->message->subject);
                    return 1;
                }
                if (std::strcmp(key, "payload") == 0)
                {
                    push_string(L, box->message->payload);
                    return 1;
                }
                if (std::strcmp(key, "reply") == 0)
                {
                    push_string(L, box->message->reply);
                    return 1;
                }
                if (std::strcmp(key, "headers") == 0)
                {
                    push_header_table(L, box->message->headers);
                    return 1;
                }
                if (std::strcmp(key, "ack") == 0)
                {
                    lua_pushcclosure(L, &nats_js_message_ack, 0);
                    return 1;
                }
                if (std::strcmp(key, "nack") == 0)
                {
                    lua_pushcclosure(L, &nats_js_message_nack, 0);
                    return 1;
                }
            }
            lua_pushnil(L);
            return 1;
        }

        int nats_js_message_gc(lua_State* L)
        {
            NatsJsMessageBox* box = static_cast<NatsJsMessageBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~NatsJsMessageBox();
            }
            return 0;
        }

        int nats_subscription_set_on_message(lua_State* L)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.nats.subscription"));
            if (!box->sub || !box->sub->active)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, box->sub->on_message_ref);
            box->sub->on_message_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int nats_subscription_unsubscribe(lua_State* L)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.nats.subscription"));
            if (!box->sub || !box->sub->active)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            long max_msgs = 0;
            if (lua_gettop(L) >= 2 && lua_type(L, 2) == LUA_TNUMBER)
            {
                max_msgs = static_cast<long>(lua_tointeger(L, 2));
            }
            auto client = box->sub->client.lock();
            if (!client || client->closed.load())
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            if (max_msgs > 0)
            {
                client->post_unsubscribe(box->sub->sid, max_msgs);
                lua_pushboolean(L, 1);
                return 1;
            }
            box->sub->active = false;
            client->subscriptions_by_sid.erase(box->sub->sid);
            client->post_unsubscribe(box->sub->sid, 0);
            unref_ref(L, box->sub->on_message_ref);
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_subscription_close(lua_State* L)
        {
            return nats_subscription_unsubscribe(L);
        }

        int nats_subscription_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_message") == 0)
                {
                    fn = &nats_subscription_set_on_message;
                }
                else if (std::strcmp(key, "unsubscribe") == 0)
                {
                    fn = &nats_subscription_unsubscribe;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &nats_subscription_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.nats.subscription"));
                        lua_pushinteger(L, box->sub ? static_cast<lua_Integer>(box->sub->id) : 0);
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

        int nats_subscription_gc(lua_State* L)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<NatsSubscription> sub = box->sub;
                if (sub && sub->active)
                {
                    sub->active = false;
                    if (auto client = sub->client.lock())
                    {
                        client->subscriptions_by_sid.erase(sub->sid);
                        client->post_unsubscribe(sub->sid, 0);
                    }
                    unref_ref(L, sub->on_message_ref);
                    unref_self_reference(L, sub->self_ref);
                }
                box->~NatsSubscriptionBox();
            }
            return 0;
        }

        int nats_request_set_handler(lua_State* L, int NatsRequest::* slot)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state.get()->*slot);
            state.get()->*slot = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int nats_request_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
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

        int nats_request_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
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

        int nats_request_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.request"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_request_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_request_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->completion.type != NatsCompletion::kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.type == NatsCompletion::kind::response;
                    completion = state->completion;
                }
            }
            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    push_nats_response(L, completion);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, completion.error_code, completion.error_message, state->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int nats_request_await(lua_State* L)
        {
            bool completed = false;
            bool is_response = false;
            bool closed = false;
            NatsCompletion completion;
            {
                auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
                if (state->closed.load())
                {
                    closed = true;
                }
                else
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->completion.type != NatsCompletion::kind::none)
                    {
                        completed = true;
                        is_response = state->completion.type == NatsCompletion::kind::response;
                        completion = state->completion;
                    }
                }
            }

            if (closed)
            {
                lua_pushnil(L);
                push_nats_error(L, "closed", "request is closed", 0);
                return 2;
            }
            if (completed)
            {
                if (is_response)
                {
                    push_nats_response(L, completion);
                    return 1;
                }
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, 0);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &nats_request_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int nats_request_cancel(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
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

        int nats_request_gc(lua_State* L)
        {
            return state_gc<NatsRequest>(L);
        }

        int nats_request_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return nats_request_set_handler(L, &NatsRequest::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return nats_request_set_handler(L, &NatsRequest::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &nats_request_await;
                }
                else if (std::strcmp(key, "cancel") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &nats_request_cancel;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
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

        int nats_flush_set_handler(lua_State* L, int NatsFlush::* slot)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state.get()->*slot);
            state.get()->*slot = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int nats_flush_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.flush"))->state;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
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

        int nats_flush_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.flush"))->state;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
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

        int nats_flush_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.flush"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_flush_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_flush_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->completion.type != NatsCompletion::kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.type == NatsCompletion::kind::response;
                    completion = state->completion;
                }
            }
            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    lua_pushboolean(L, 1);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, completion.error_code, completion.error_message, state->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int nats_flush_await(lua_State* L)
        {
            bool completed = false;
            bool is_response = false;
            bool closed = false;
            NatsCompletion completion;
            {
                auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
                if (state->closed.load())
                {
                    closed = true;
                }
                else
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->completion.type != NatsCompletion::kind::none)
                    {
                        completed = true;
                        is_response = state->completion.type == NatsCompletion::kind::response;
                        completion = state->completion;
                    }
                }
            }

            if (closed)
            {
                lua_pushnil(L);
                push_nats_error(L, "closed", "flush is closed", 0);
                return 2;
            }
            if (completed)
            {
                if (is_response)
                {
                    lua_pushboolean(L, 1);
                    return 1;
                }
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, 0);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &nats_flush_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int nats_flush_close(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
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

        int nats_flush_gc(lua_State* L)
        {
            return state_gc<NatsFlush>(L);
        }

        int nats_flush_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return nats_flush_set_handler(L, &NatsFlush::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return nats_flush_set_handler(L, &NatsFlush::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &nats_flush_await;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "cancel") == 0)
                {
                    fn = &nats_flush_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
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

#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> make_nats_client_context(
            bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem)
        {
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            if (cert_pem.empty() != key_pem.empty())
            {
                throw std::runtime_error("cert_pem and key_pem must be provided together");
            }
            if (!cert_pem.empty())
            {
                context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
                context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            }
            if (verify_tls)
            {
                std::string trust_error;
                configure_client_tls_trust(*context, ca_pem, trust_error);
                if (!trust_error.empty())
                {
                    throw std::runtime_error("could not configure tls trust");
                }
            }
            return context;
        }
#endif
    } // namespace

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

        auto state = std::make_shared<NatsClientState>(rt->io);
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
            try
            {
                state->tls_context = make_nats_client_context(state->verify_tls, ca_pem, cert_pem, key_pem);
            }
            catch (const std::exception&)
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
        asio::post(rt->io, [state]() { state->start_connect(); });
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
