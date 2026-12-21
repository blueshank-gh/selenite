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
#include <string_view>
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

        void push_nats_error(lua_State* L, const std::string& code, const std::string& message, std::uint64_t handle)
        {
            lua_createtable(L, 0, 4);
            push_string(L, code);
            lua_setfield(L, -2, "code");
            push_string(L, message);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "nats");
            lua_setfield(L, -2, "module");
            push_lua_unsigned(L, static_cast<unsigned long long>(handle));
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

        namespace
        {
            bool equals_ascii_lower(std::string_view left, std::string_view right)
            {
                if (left.size() != right.size())
                {
                    return false;
                }
                for (std::size_t i = 0; i < left.size(); ++i)
                {
                    char a = left[i];
                    char b = right[i];
                    if (a >= 'A' && a <= 'Z')
                    {
                        a = static_cast<char>(a - 'A' + 'a');
                    }
                    if (b >= 'A' && b <= 'Z')
                    {
                        b = static_cast<char>(b - 'A' + 'a');
                    }
                    if (a != b)
                    {
                        return false;
                    }
                }
                return true;
            }
        } // namespace

        std::string header_value(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name)
        {
            for (const auto& entry : headers)
            {
                if (equals_ascii_lower(entry.first, name))
                {
                    return entry.second;
                }
            }
            return std::string();
        }

        bool header_present(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name)
        {
            for (const auto& entry : headers)
            {
                if (equals_ascii_lower(entry.first, name))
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
                    push_lua_integer(L, static_cast<long long>(number));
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
                    push_lua_integer(L, number);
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
                    push_lua_integer(L, code->get<long long>());
                    lua_setfield(L, -2, "api_code");
                }
                auto err_code = error.find("err_code");
                if (err_code != error.end() && err_code->is_number())
                {
                    push_lua_integer(L, err_code->get<long long>());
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
            static const char* hex = "0123456789ABCDEF";
            static std::atomic<std::uint64_t> counter{ 0 };
            thread_local std::uint64_t state = 0;
            if (state == 0)
            {
                std::uint64_t seed = 0;
                if (!fill_secure_random(reinterpret_cast<unsigned char*>(&seed), sizeof(seed)) || seed == 0)
                {
                    return std::string();
                }
                state = seed;
            }
            auto next = [&]() {
                state += 0x9E3779B97F4A7C15ull;
                std::uint64_t value = state;
                value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
                value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
                return value ^ (value >> 31);
            };
            const std::uint64_t high = next() ^ counter.fetch_add(1, std::memory_order_relaxed);
            const std::uint64_t low = next();
            unsigned char bytes[16];
            std::memcpy(bytes, &high, 8);
            std::memcpy(bytes + 8, &low, 8);
            std::string out(32, '\0');
            for (std::size_t i = 0; i < sizeof(bytes); ++i)
            {
                out[i * 2] = hex[bytes[i] >> 4];
                out[i * 2 + 1] = hex[bytes[i] & 0x0F];
            }
            return out;
        }

    } // namespace nats_detail

} // namespace selenite
