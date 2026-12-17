#include "selenite_util.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#if SELENITE_ENABLE_SODIUM
    #include <sodium.h>
#endif

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
    #include <bcrypt.h>
#else
    #include <arpa/inet.h>
    #include <netdb.h>
    #include <sys/socket.h>
#endif

namespace selenite
{
    namespace
    {
        int util_fail(lua_State* L, const char* code, const std::string& message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, code);
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "util");
            lua_setfield(L, -2, "module");
            return 2;
        }

        std::size_t table_array_length(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            return static_cast<std::size_t>(lua_rawlen(L, index));
#else
            return static_cast<std::size_t>(lua_objlen(L, index));
#endif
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
            std::ifstream source("/dev/urandom", std::ios::binary);
            if (!source)
            {
                return false;
            }
            source.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(length));
            return static_cast<std::size_t>(source.gcount()) == length;
#endif
        }

        bool hex_digit(unsigned char value, int& out)
        {
            if (value >= '0' && value <= '9')
            {
                out = value - '0';
                return true;
            }
            if (value >= 'a' && value <= 'f')
            {
                out = value - 'a' + 10;
                return true;
            }
            if (value >= 'A' && value <= 'F')
            {
                out = value - 'A' + 10;
                return true;
            }
            return false;
        }

        bool percent_decode(const std::string& input, std::string& output, bool plus_as_space, bool strict)
        {
            output.clear();
            output.reserve(input.size());
            for (std::size_t i = 0; i < input.size(); ++i)
            {
                const unsigned char c = static_cast<unsigned char>(input[i]);
                if (c == '%')
                {
                    if (i + 2 >= input.size())
                    {
                        if (strict)
                        {
                            return false;
                        }
                        output.push_back('%');
                        continue;
                    }
                    int high = 0;
                    int low = 0;
                    if (!hex_digit(static_cast<unsigned char>(input[i + 1]), high) || !hex_digit(static_cast<unsigned char>(input[i + 2]), low))
                    {
                        if (strict)
                        {
                            return false;
                        }
                        output.push_back('%');
                        continue;
                    }
                    output.push_back(static_cast<char>((high << 4) | low));
                    i += 2;
                }
                else if (c == '+' && plus_as_space)
                {
                    output.push_back(' ');
                }
                else
                {
                    output.push_back(static_cast<char>(c));
                }
            }
            return true;
        }

        void lowercase_ascii(std::string& value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
        }

        bool valid_scheme(const std::string& scheme)
        {
            if (scheme.empty() || !((scheme[0] >= 'a' && scheme[0] <= 'z') || (scheme[0] >= 'A' && scheme[0] <= 'Z')))
            {
                return false;
            }
            for (char c : scheme)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
                if (!ok)
                {
                    return false;
                }
            }
            return true;
        }

        struct ParsedUrl
        {
            std::string scheme;
            std::string host;
            std::string userinfo;
            std::string path;
            std::string query;
            std::string fragment;
            bool has_userinfo = false;
            bool has_port = false;
            bool has_query = false;
            bool has_fragment = false;
            int port = 0;
        };

        bool parse_url(const std::string& url, ParsedUrl& out, std::string& error)
        {
            const std::size_t scheme_end = url.find("://");
            if (scheme_end == std::string::npos || scheme_end == 0)
            {
                error = "url is missing a scheme";
                return false;
            }
            out.scheme = url.substr(0, scheme_end);
            if (!valid_scheme(out.scheme))
            {
                error = "url has an invalid scheme";
                return false;
            }
            lowercase_ascii(out.scheme);

            const std::size_t authority_start = scheme_end + 3;
            const std::size_t authority_end = url.find_first_of("/?#", authority_start);
            std::string authority = authority_end == std::string::npos ? url.substr(authority_start)
                                                                       : url.substr(authority_start, authority_end - authority_start);
            if (authority.empty())
            {
                error = "url is missing an authority";
                return false;
            }

            const std::size_t at = authority.rfind('@');
            if (at != std::string::npos)
            {
                out.userinfo = authority.substr(0, at);
                out.has_userinfo = true;
                authority.erase(0, at + 1);
            }
            if (authority.empty())
            {
                error = "url is missing a host";
                return false;
            }

            std::string port_text;
            if (authority.front() == '[')
            {
                const std::size_t close = authority.find(']');
                if (close == std::string::npos)
                {
                    error = "url has an invalid IPv6 host";
                    return false;
                }
                out.host = authority.substr(1, close - 1);
                if (close + 1 < authority.size())
                {
                    if (authority[close + 1] != ':')
                    {
                        error = "url has an invalid authority";
                        return false;
                    }
                    port_text = authority.substr(close + 2);
                    out.has_port = true;
                }
            }
            else
            {
                const std::size_t colon = authority.find(':');
                if (colon != std::string::npos)
                {
                    if (authority.find(':', colon + 1) != std::string::npos)
                    {
                        error = "url has an unbracketed IPv6 host";
                        return false;
                    }
                    out.host = authority.substr(0, colon);
                    port_text = authority.substr(colon + 1);
                    out.has_port = true;
                }
                else
                {
                    out.host = authority;
                }
            }
            if (out.host.empty())
            {
                error = "url is missing a host";
                return false;
            }

            if (out.has_port)
            {
                if (port_text.empty())
                {
                    error = "url has an empty port";
                    return false;
                }
                long value = 0;
                for (char c : port_text)
                {
                    if (c < '0' || c > '9')
                    {
                        error = "url has an invalid port";
                        return false;
                    }
                    value = value * 10 + (c - '0');
                    if (value > 65535)
                    {
                        error = "url port is out of range";
                        return false;
                    }
                }
                out.port = static_cast<int>(value);
            }

            std::string rest = authority_end == std::string::npos ? std::string() : url.substr(authority_end);
            const std::size_t hash = rest.find('#');
            if (hash != std::string::npos)
            {
                out.fragment = rest.substr(hash + 1);
                out.has_fragment = true;
                rest.erase(hash);
            }
            const std::size_t question = rest.find('?');
            if (question != std::string::npos)
            {
                out.query = rest.substr(question + 1);
                out.has_query = true;
                rest.erase(question);
            }
            out.path = rest.empty() ? std::string("/") : rest;
            return true;
        }

        void push_parameters(lua_State* L, const std::string& query)
        {
            lua_createtable(L, 0, 4);
            const int parameters = lua_gettop(L);
            std::size_t start = 0;
            while (start <= query.size())
            {
                const std::size_t amp = query.find('&', start);
                const std::string pair = query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
                if (!pair.empty())
                {
                    const std::size_t equals = pair.find('=');
                    const std::string raw_key = equals == std::string::npos ? pair : pair.substr(0, equals);
                    const std::string raw_value = equals == std::string::npos ? std::string() : pair.substr(equals + 1);
                    std::string key;
                    std::string value;
                    percent_decode(raw_key, key, true, false);
                    percent_decode(raw_value, value, true, false);
                    if (!key.empty())
                    {
                        lua_getfield(L, parameters, key.c_str());
                        const int existing = lua_type(L, -1);
                        if (existing == LUA_TNIL)
                        {
                            lua_pop(L, 1);
                            lua_pushlstring(L, value.data(), value.size());
                            lua_setfield(L, parameters, key.c_str());
                        }
                        else if (existing == LUA_TSTRING)
                        {
                            lua_createtable(L, 2, 0);
                            lua_pushvalue(L, -2);
                            lua_rawseti(L, -2, 1);
                            lua_pushlstring(L, value.data(), value.size());
                            lua_rawseti(L, -2, 2);
                            lua_pushstring(L, key.c_str());
                            lua_pushvalue(L, -2);
                            lua_settable(L, parameters);
                            lua_pop(L, 2);
                        }
                        else if (existing == LUA_TTABLE)
                        {
                            const std::size_t length = table_array_length(L, -1);
                            lua_pushlstring(L, value.data(), value.size());
                            lua_rawseti(L, -2, static_cast<int>(length + 1));
                            lua_pop(L, 1);
                        }
                        else
                        {
                            lua_pop(L, 1);
                            lua_pushlstring(L, value.data(), value.size());
                            lua_setfield(L, parameters, key.c_str());
                        }
                    }
                }
                if (amp == std::string::npos || start == query.size())
                {
                    break;
                }
                start = amp + 1;
            }
        }

        bool is_unreserved(unsigned char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        }

        const char k_lower_hex_digits[] = "0123456789abcdef";
        const char k_upper_hex_digits[] = "0123456789ABCDEF";

        bool ensure_winsock()
        {
#if defined(_WIN32)
            static std::once_flag init_flag;
            static bool ready = false;
            std::call_once(init_flag, []() {
                WSADATA data;
                ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
            });
            return ready;
#else
            return true;
#endif
        }

        int family_from_option(const std::string& value, int& out)
        {
            std::string family = value;
            lowercase_ascii(family);
            if (family.empty() || family == "any")
            {
                out = AF_UNSPEC;
                return 0;
            }
            if (family == "inet")
            {
                out = AF_INET;
                return 0;
            }
            if (family == "inet6")
            {
                out = AF_INET6;
                return 0;
            }
            return -1;
        }
    } // namespace

    int util_uuid(lua_State* L)
    {
        unsigned char bytes[16] = {};
        if (!fill_secure_random(bytes, sizeof(bytes)))
        {
            return util_fail(L, "internal", "random source unavailable");
        }
        bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
        bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);

        char text[37] = {};
        int position = 0;
        for (int i = 0; i < 16; ++i)
        {
            if (i == 4 || i == 6 || i == 8 || i == 10)
            {
                text[position++] = '-';
            }
            text[position++] = k_lower_hex_digits[(bytes[i] >> 4) & 0x0F];
            text[position++] = k_lower_hex_digits[bytes[i] & 0x0F];
        }
        lua_pushlstring(L, text, 36);
        return 1;
    }

    int util_url_parse(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return util_fail(L, "invalid_argument", "url must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        std::string url(data != nullptr ? data : "", length);

        ParsedUrl parsed;
        std::string error;
        if (!parse_url(url, parsed, error))
        {
            return util_fail(L, "invalid_argument", error);
        }

        lua_createtable(L, 0, 9);
        lua_pushlstring(L, parsed.scheme.data(), parsed.scheme.size());
        lua_setfield(L, -2, "scheme");
        lua_pushlstring(L, parsed.host.data(), parsed.host.size());
        lua_setfield(L, -2, "host");
        if (parsed.has_port)
        {
            lua_pushinteger(L, static_cast<lua_Integer>(parsed.port));
        }
        else
        {
            lua_pushnil(L);
        }
        lua_setfield(L, -2, "port");
        lua_pushlstring(L, parsed.path.data(), parsed.path.size());
        lua_setfield(L, -2, "path");
        if (parsed.has_query)
        {
            lua_pushlstring(L, parsed.query.data(), parsed.query.size());
        }
        else
        {
            lua_pushnil(L);
        }
        lua_setfield(L, -2, "query");
        if (parsed.has_fragment)
        {
            lua_pushlstring(L, parsed.fragment.data(), parsed.fragment.size());
        }
        else
        {
            lua_pushnil(L);
        }
        lua_setfield(L, -2, "fragment");
        if (parsed.has_userinfo)
        {
            lua_pushlstring(L, parsed.userinfo.data(), parsed.userinfo.size());
            lua_setfield(L, -2, "userinfo");
        }

        push_parameters(L, parsed.has_query ? parsed.query : std::string());
        lua_setfield(L, -2, "parameters");
        return 1;
    }

    int util_url_encode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return util_fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        std::string encoded;
        encoded.reserve(length * 3);
        for (std::size_t i = 0; i < length; ++i)
        {
            const unsigned char c = static_cast<unsigned char>(data[i]);
            if (is_unreserved(c))
            {
                encoded.push_back(static_cast<char>(c));
            }
            else
            {
                encoded.push_back('%');
                encoded.push_back(k_upper_hex_digits[(c >> 4) & 0x0F]);
                encoded.push_back(k_upper_hex_digits[c & 0x0F]);
            }
        }
        lua_pushlstring(L, encoded.data(), encoded.size());
        return 1;
    }

    int util_url_decode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return util_fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        std::string input(data != nullptr ? data : "", length);
        std::string decoded;
        if (!percent_decode(input, decoded, false, true))
        {
            return util_fail(L, "invalid_argument", "value contains an invalid percent escape");
        }
        lua_pushlstring(L, decoded.data(), decoded.size());
        return 1;
    }

    int util_address_resolve(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return util_fail(L, "invalid_argument", "host must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        std::string host(data != nullptr ? data : "", length);
        if (host.empty())
        {
            return util_fail(L, "invalid_argument", "host must not be empty");
        }

        int family = AF_UNSPEC;
        if (!lua_isnoneornil(L, 2))
        {
            if (!lua_istable(L, 2))
            {
                return util_fail(L, "invalid_argument", "options must be a table");
            }
            lua_getfield(L, 2, "family");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t family_length = 0;
                const char* family_data = lua_tolstring(L, -1, &family_length);
                if (family_from_option(std::string(family_data != nullptr ? family_data : "", family_length), family) != 0)
                {
                    lua_pop(L, 1);
                    return util_fail(L, "invalid_argument", "family must be inet, inet6, or any");
                }
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return util_fail(L, "invalid_argument", "family must be a string");
            }
            lua_pop(L, 1);
        }

        if (!ensure_winsock())
        {
            return util_fail(L, "internal", "could not start the socket subsystem");
        }

        addrinfo hints{};
        hints.ai_family = family;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* result = nullptr;
        const int status = getaddrinfo(host.c_str(), nullptr, &hints, &result);
        if (status != 0)
        {
#if defined(_WIN32)
            const char* message = gai_strerrorA(status);
#else
            const char* message = gai_strerror(status);
#endif
            return util_fail(L, "dns_error", message != nullptr ? message : "host resolution failed");
        }

        std::vector<std::string> addresses;
        std::set<std::string> seen;
        for (addrinfo* entry = result; entry != nullptr; entry = entry->ai_next)
        {
            if (entry->ai_family != AF_INET && entry->ai_family != AF_INET6)
            {
                continue;
            }
            char buffer[NI_MAXHOST] = {};
#if defined(_WIN32)
            const DWORD buffer_length = static_cast<DWORD>(sizeof(buffer));
#else
            const socklen_t buffer_length = static_cast<socklen_t>(sizeof(buffer));
#endif
            if (getnameinfo(entry->ai_addr, static_cast<socklen_t>(entry->ai_addrlen), buffer, buffer_length, nullptr, 0, NI_NUMERICHOST) != 0)
            {
                continue;
            }
            std::string address(buffer);
            if (address.empty() || !seen.insert(address).second)
            {
                continue;
            }
            addresses.push_back(std::move(address));
        }
        freeaddrinfo(result);

        if (addresses.empty())
        {
            return util_fail(L, "dns_error", "host has no matching addresses");
        }

        lua_createtable(L, static_cast<int>(addresses.size()), 0);
        int index = 1;
        for (const auto& address : addresses)
        {
            lua_pushlstring(L, address.data(), address.size());
            lua_rawseti(L, -2, index++);
        }
        return 1;
    }
} // namespace selenite
