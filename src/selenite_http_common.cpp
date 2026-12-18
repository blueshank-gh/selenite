#include "selenite_http_internal.hpp"
#include "selenite_io_pool.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstring>
#include <limits>
#include <map>
#include <utility>

#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
    #define SELENITE_HTTP_HAS_ZLIB 1
    #include <zlib.h>
#else
    #define SELENITE_HTTP_HAS_ZLIB 0
#endif

namespace selenite
{
    namespace http_detail
    {
        std::string to_lower(std::string value)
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

        std::vector<std::string> split_tokens(const std::string& value)
        {
            std::vector<std::string> out;
            std::size_t start = 0;
            while (start <= value.size())
            {
                std::size_t comma = value.find(',', start);
                std::string piece = trim_ows(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (!piece.empty())
                {
                    out.push_back(std::move(piece));
                }
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            return out;
        }

        bool has_token(const std::string& value, const char* wanted)
        {
            const std::size_t wanted_len = std::strlen(wanted);
            std::size_t start = 0;
            while (start <= value.size())
            {
                std::size_t comma = value.find(',', start);
                std::size_t end = comma == std::string::npos ? value.size() : comma;
                while (start < end && (value[start] == ' ' || value[start] == '\t'))
                {
                    ++start;
                }
                while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t'))
                {
                    --end;
                }
                if (end - start == wanted_len)
                {
                    bool match = true;
                    for (std::size_t i = 0; i < wanted_len; ++i)
                    {
                        char c = value[start + i];
                        if (c >= 'A' && c <= 'Z')
                        {
                            c = static_cast<char>(c - 'A' + 'a');
                        }
                        if (c != wanted[i])
                        {
                            match = false;
                            break;
                        }
                    }
                    if (match)
                    {
                        return true;
                    }
                }
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            return false;
        }

        const char* reason_phrase(int status)
        {
            switch (status)
            {
                case 100:
                    return "Continue";
                case 101:
                    return "Switching Protocols";
                case 200:
                    return "OK";
                case 201:
                    return "Created";
                case 202:
                    return "Accepted";
                case 204:
                    return "No Content";
                case 206:
                    return "Partial Content";
                case 301:
                    return "Moved Permanently";
                case 302:
                    return "Found";
                case 303:
                    return "See Other";
                case 304:
                    return "Not Modified";
                case 307:
                    return "Temporary Redirect";
                case 308:
                    return "Permanent Redirect";
                case 400:
                    return "Bad Request";
                case 401:
                    return "Unauthorized";
                case 403:
                    return "Forbidden";
                case 404:
                    return "Not Found";
                case 408:
                    return "Request Timeout";
                case 409:
                    return "Conflict";
                case 411:
                    return "Length Required";
                case 413:
                    return "Payload Too Large";
                case 414:
                    return "URI Too Long";
                case 417:
                    return "Expectation Failed";
                case 426:
                    return "Upgrade Required";
                case 431:
                    return "Request Header Fields Too Large";
                case 500:
                    return "Internal Server Error";
                case 501:
                    return "Not Implemented";
                case 502:
                    return "Bad Gateway";
                case 503:
                    return "Service Unavailable";
                case 504:
                    return "Gateway Timeout";
                case 505:
                    return "HTTP Version Not Supported";
                default:
                    return "OK";
            }
        }

        bool hex_value(char c, int& out)
        {
            if (c >= '0' && c <= '9')
            {
                out = c - '0';
                return true;
            }
            if (c >= 'a' && c <= 'f')
            {
                out = c - 'a' + 10;
                return true;
            }
            if (c >= 'A' && c <= 'F')
            {
                out = c - 'A' + 10;
                return true;
            }
            return false;
        }

        bool decode_path(const std::string& raw, std::string& out)
        {
            out.clear();
            out.reserve(raw.size());
            for (std::size_t i = 0; i < raw.size(); ++i)
            {
                char c = raw[i];
                if (c == '%' && i + 2 < raw.size())
                {
                    int hi = 0;
                    int lo = 0;
                    if (hex_value(raw[i + 1], hi) && hex_value(raw[i + 2], lo))
                    {
                        char decoded = static_cast<char>((hi << 4) | lo);
                        if (decoded == 0 || decoded == '\r' || decoded == '\n')
                        {
                            return false;
                        }
                        out.push_back(decoded);
                        i += 2;
                        continue;
                    }
                }
                if (c == 0 || c == '\r' || c == '\n')
                {
                    return false;
                }
                out.push_back(c);
            }
            return true;
        }

        bool valid_host_header(const std::string& value)
        {
            if (value.empty())
            {
                return false;
            }
            for (char c : value)
            {
                unsigned char uc = static_cast<unsigned char>(c);
                if (uc <= 0x20 || uc == 0x7F || c == '/' || c == '\\' || c == '@' || c == '#' || c == '?')
                {
                    return false;
                }
            }
            if (value.front() == '[')
            {
                std::size_t close = value.find(']');
                if (close == std::string::npos || close == 1)
                {
                    return false;
                }
                if (close + 1 == value.size())
                {
                    return true;
                }
                if (value[close + 1] != ':')
                {
                    return false;
                }
                if (close + 2 >= value.size())
                {
                    return false;
                }
                for (std::size_t i = close + 2; i < value.size(); ++i)
                {
                    if (value[i] < '0' || value[i] > '9')
                    {
                        return false;
                    }
                }
                return true;
            }
            std::size_t colon = value.rfind(':');
            if (colon != std::string::npos)
            {
                if (colon == 0 || colon + 1 >= value.size())
                {
                    return false;
                }
                if (value.find(':') != colon)
                {
                    return false;
                }
                for (std::size_t i = colon + 1; i < value.size(); ++i)
                {
                    if (value[i] < '0' || value[i] > '9')
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        bool parse_content_length(const std::string& value, std::uint64_t& out)
        {
            std::string trimmed = trim_ows(value);
            if (trimmed.empty())
            {
                return false;
            }
            std::uint64_t parsed = 0;
            const char* begin = trimmed.data();
            const char* end = trimmed.data() + trimmed.size();
            auto result = std::from_chars(begin, end, parsed);
            if (result.ec != std::errc() || result.ptr != end)
            {
                return false;
            }
            out = parsed;
            return true;
        }

        bool header_name_is(const std::string& name, const char* lower)
        {
            if (name.size() != std::strlen(lower))
            {
                return false;
            }
            for (std::size_t i = 0; i < name.size(); ++i)
            {
                char c = name[i];
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
                if (c != lower[i])
                {
                    return false;
                }
            }
            return true;
        }
    } // namespace http_detail
} // namespace selenite
