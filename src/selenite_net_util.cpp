#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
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
    } // namespace net_detail

    namespace net_detail
    {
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

    } // namespace net_detail

    namespace net_detail
    {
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
    } // namespace net_detail

    namespace net_detail
    {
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

    } // namespace net_detail

    namespace net_detail
    {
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

        namespace
        {
            struct RoutePatternSegment
            {
                enum class Kind
                {
                    Literal,
                    Param,
                    Wildcard
                };

                Kind kind = Kind::Literal;
                std::string text;
                bool optional = false;
            };

            bool strip_optional_trailing_slash(const std::string& pattern, std::string& out)
            {
                if (pattern == "/?" || pattern == "?")
                {
                    out = "/";
                    return true;
                }
                if (pattern.size() >= 2 && pattern[pattern.size() - 2] == '/' && pattern.back() == '?')
                {
                    out = pattern.substr(0, pattern.size() - 2);
                    if (out.empty())
                    {
                        out = "/";
                    }
                    return true;
                }
                out = pattern;
                return false;
            }

            std::vector<RoutePatternSegment> parse_route_pattern(const std::string& pattern, bool& optional_trailing_slash)
            {
                std::string stripped;
                optional_trailing_slash = strip_optional_trailing_slash(pattern, stripped);
                std::vector<std::string> raw_segments = split_path_segments(stripped);
                std::vector<RoutePatternSegment> segments;
                segments.reserve(raw_segments.size());
                for (std::size_t index = 0; index < raw_segments.size(); ++index)
                {
                    const std::string& segment = raw_segments[index];
                    RoutePatternSegment parsed;
                    if (segment == "*" && index + 1 == raw_segments.size())
                    {
                        parsed.kind = RoutePatternSegment::Kind::Wildcard;
                        parsed.text = segment;
                    }
                    else if (segment.size() > 1 && segment.front() == ':')
                    {
                        parsed.kind = RoutePatternSegment::Kind::Param;
                        if (segment.size() > 2 && segment.back() == '?')
                        {
                            parsed.optional = true;
                            parsed.text = segment.substr(1, segment.size() - 2);
                        }
                        else
                        {
                            parsed.text = segment.substr(1);
                        }
                    }
                    else
                    {
                        parsed.kind = RoutePatternSegment::Kind::Literal;
                        parsed.text = segment;
                    }
                    segments.push_back(std::move(parsed));
                }
                return segments;
            }
        } // namespace

        PathParamMatch match_route_path(const std::string& pattern, const std::string& path)
        {
            PathParamMatch result;
            bool optional_trailing_slash = false;
            std::vector<RoutePatternSegment> pattern_segments = parse_route_pattern(pattern, optional_trailing_slash);
            std::vector<std::string> path_segments = split_path_segments(path);
            if (optional_trailing_slash && path_segments.size() > 1 && path_segments.back().empty())
            {
                path_segments.pop_back();
            }
            auto match_from = [&](auto&& self, std::size_t pattern_index, std::size_t path_index) -> bool {
                if (pattern_index == pattern_segments.size())
                {
                    return path_index == path_segments.size();
                }
                const RoutePatternSegment& segment = pattern_segments[pattern_index];
                if (segment.kind == RoutePatternSegment::Kind::Wildcard)
                {
                    std::string rest;
                    for (std::size_t tail = path_index; tail < path_segments.size(); ++tail)
                    {
                        if (tail > path_index)
                        {
                            rest.push_back('/');
                        }
                        rest += path_segments[tail];
                    }
                    result.params.emplace_back("rest", std::move(rest));
                    return true;
                }
                if (segment.kind == RoutePatternSegment::Kind::Literal)
                {
                    if (path_index >= path_segments.size() || path_segments[path_index] != segment.text)
                    {
                        return false;
                    }
                    return self(self, pattern_index + 1, path_index + 1);
                }
                if (path_index < path_segments.size())
                {
                    result.params.emplace_back(segment.text, path_segments[path_index]);
                    if (self(self, pattern_index + 1, path_index + 1))
                    {
                        return true;
                    }
                    result.params.pop_back();
                }
                if (!segment.optional)
                {
                    return false;
                }
                return self(self, pattern_index + 1, path_index);
            };
            if (match_from(match_from, 0, 0))
            {
                result.matched = true;
            }
            else
            {
                result.params.clear();
            }
            return result;
        }

        bool route_method_match(const std::string& route, const std::string& method)
        {
            return route == "*" || route == method;
        }

        std::vector<int> route_specificity(const std::string& pattern)
        {
            bool optional_trailing_slash = false;
            std::vector<int> specificity;
            for (const RoutePatternSegment& segment : parse_route_pattern(pattern, optional_trailing_slash))
            {
                if (segment.kind == RoutePatternSegment::Kind::Wildcard)
                {
                    specificity.push_back(1);
                }
                else if (segment.kind == RoutePatternSegment::Kind::Param)
                {
                    specificity.push_back(segment.optional ? 2 : 3);
                }
                else
                {
                    specificity.push_back(4);
                }
            }
            return specificity;
        }

        bool route_more_specific(const std::vector<int>& candidate, const std::vector<int>& current)
        {
            const std::size_t count = std::max(candidate.size(), current.size());
            for (std::size_t index = 0; index < count; ++index)
            {
                const int candidate_rank = index < candidate.size() ? candidate[index] : 3;
                const int current_rank = index < current.size() ? current[index] : 3;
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
    } // namespace net_detail

    namespace net_detail
    {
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

    } // namespace net_detail

} // namespace selenite
