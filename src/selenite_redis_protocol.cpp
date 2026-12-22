#include "selenite_redis_internal.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace selenite
{
    using namespace lua_util;

    namespace redis_detail
    {
        namespace
        {
            std::string lower_ascii(std::string value)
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

            bool contains_cr_or_lf(std::string_view value)
            {
                return value.find('\r') != std::string_view::npos || value.find('\n') != std::string_view::npos;
            }

            bool parse_strict_int64_view(std::string_view text, long long& out)
            {
                if (text.empty())
                {
                    return false;
                }
                std::size_t pos = 0;
                bool negative = false;
                if (text[0] == '-')
                {
                    negative = true;
                    pos = 1;
                }
                if (pos >= text.size())
                {
                    return false;
                }
                const unsigned long long limit = negative ? 9223372036854775808ULL : 9223372036854775807ULL;
                unsigned long long value = 0;
                for (; pos < text.size(); ++pos)
                {
                    const char c = text[pos];
                    if (c < '0' || c > '9')
                    {
                        return false;
                    }
                    const unsigned long long digit = static_cast<unsigned long long>(c - '0');
                    if (value > (limit - digit) / 10)
                    {
                        return false;
                    }
                    value = value * 10 + digit;
                }
                if (negative)
                {
                    if (value == 9223372036854775808ULL)
                    {
                        out = std::numeric_limits<long long>::min();
                    }
                    else
                    {
                        out = -static_cast<long long>(value);
                    }
                }
                else
                {
                    out = static_cast<long long>(value);
                }
                return true;
            }

            RespParseStatus read_line(std::string_view data, std::size_t& pos, std::size_t max_line, std::string& line, std::string& error)
            {
                auto crlf = data.find("\r\n", pos);
                if (crlf == std::string_view::npos)
                {
                    if (data.size() - pos > max_line)
                    {
                        error = "line too long";
                        return RespParseStatus::error;
                    }
                    return RespParseStatus::incomplete;
                }
                const std::size_t length = crlf - pos;
                if (length > max_line)
                {
                    error = "line too long";
                    return RespParseStatus::error;
                }
                line.assign(data.data() + pos, length);
                pos = crlf + 2;
                return RespParseStatus::ok;
            }

            RespParseStatus scan_resp_value(
                std::string_view data, const RespParseLimits& limits, RespFrameScanner& scanner, std::size_t& consumed, std::string& error)
            {
                constexpr std::uint8_t kPhaseType = 0;
                constexpr std::uint8_t kPhaseLine = 1;
                constexpr std::uint8_t kPhaseBulk = 2;
                if (scanner.phase == kPhaseType && scanner.pos == 0 && scanner.nodes == 0 && scanner.stack.empty())
                {
                    scanner.phase = kPhaseType;
                }
                for (;;)
                {
                    auto complete_leaf = [&]() -> bool {
                        while (!scanner.stack.empty())
                        {
                            if (--scanner.stack.back().remaining != 0)
                            {
                                break;
                            }
                            scanner.stack.pop_back();
                        }
                        if (scanner.stack.empty())
                        {
                            consumed = scanner.pos;
                            return true;
                        }
                        scanner.phase = kPhaseType;
                        scanner.prefix = 0;
                        scanner.line_start = scanner.pos;
                        scanner.line_scan = scanner.pos;
                        return false;
                    };

                    if (scanner.phase == kPhaseType)
                    {
                        if (scanner.stack.size() > static_cast<std::size_t>(limits.max_depth))
                        {
                            error = "reply nesting too deep";
                            return RespParseStatus::error;
                        }
                        if (scanner.pos >= data.size())
                        {
                            return RespParseStatus::incomplete;
                        }
                        if (++scanner.nodes > limits.max_array_length)
                        {
                            error = "reply has too many elements";
                            return RespParseStatus::error;
                        }
                        scanner.prefix = data[scanner.pos++];
                        switch (scanner.prefix)
                        {
                            case '+':
                            case '-':
                            case ':':
                            case '_':
                            case '#':
                            case ',':
                            case '(':
                            case '$':
                            case '!':
                            case '=':
                            case '*':
                            case '~':
                            case '>':
                            case '%':
                            case '|':
                                scanner.phase = kPhaseLine;
                                scanner.line_start = scanner.pos;
                                scanner.line_scan = scanner.pos;
                                break;
                            default:
                                error = "unknown RESP type";
                                return RespParseStatus::error;
                        }
                        continue;
                    }

                    if (scanner.phase == kPhaseLine)
                    {
                        const std::size_t search_start = std::max(scanner.line_start, scanner.line_scan);
                        const std::size_t crlf = data.find("\r\n", search_start);
                        if (crlf == std::string_view::npos)
                        {
                            if (data.size() - scanner.line_start > limits.max_bulk_bytes)
                            {
                                error = "line too long";
                                return RespParseStatus::error;
                            }
                            scanner.line_scan = data.size() > scanner.line_start ? data.size() - 1 : scanner.line_start;
                            return RespParseStatus::incomplete;
                        }
                        const std::size_t length = crlf - scanner.line_start;
                        if (length > limits.max_bulk_bytes)
                        {
                            error = "line too long";
                            return RespParseStatus::error;
                        }
                        const std::string_view line = data.substr(scanner.line_start, length);
                        scanner.pos = crlf + 2;
                        const char prefix = scanner.prefix;
                        if (prefix == '+' || prefix == '-' || prefix == ':' || prefix == '_' || prefix == '#' || prefix == ',' || prefix == '(')
                        {
                            if (complete_leaf())
                            {
                                return RespParseStatus::ok;
                            }
                            continue;
                        }
                        if (prefix == '$' || prefix == '!' || prefix == '=')
                        {
                            if (prefix == '$' && line == "?")
                            {
                                error = "streamed strings are not supported";
                                return RespParseStatus::error;
                            }
                            long long bulk_length = 0;
                            if (prefix == '$')
                            {
                                if (!parse_strict_int64_view(line, bulk_length) || bulk_length < -1)
                                {
                                    error = "invalid bulk length";
                                    return RespParseStatus::error;
                                }
                                if (bulk_length == -1)
                                {
                                    if (complete_leaf())
                                    {
                                        return RespParseStatus::ok;
                                    }
                                    continue;
                                }
                                if (static_cast<unsigned long long>(bulk_length) > static_cast<unsigned long long>(limits.max_bulk_bytes))
                                {
                                    error = "bulk reply exceeds max_bulk_bytes";
                                    return RespParseStatus::error;
                                }
                            }
                            else if (prefix == '!')
                            {
                                if (!parse_strict_int64_view(line, bulk_length) || bulk_length < 0)
                                {
                                    error = "invalid blob error length";
                                    return RespParseStatus::error;
                                }
                                if (static_cast<unsigned long long>(bulk_length) > static_cast<unsigned long long>(limits.max_bulk_bytes))
                                {
                                    error = "blob error exceeds max_bulk_bytes";
                                    return RespParseStatus::error;
                                }
                            }
                            else
                            {
                                if (!parse_strict_int64_view(line, bulk_length) || bulk_length < 4)
                                {
                                    error = "invalid verbatim length";
                                    return RespParseStatus::error;
                                }
                                if (static_cast<unsigned long long>(bulk_length) > static_cast<unsigned long long>(limits.max_bulk_bytes))
                                {
                                    error = "verbatim string exceeds max_bulk_bytes";
                                    return RespParseStatus::error;
                                }
                            }
                            if (static_cast<std::size_t>(bulk_length) > std::numeric_limits<std::size_t>::max() - 2)
                            {
                                error = "bulk reply exceeds max_bulk_bytes";
                                return RespParseStatus::error;
                            }
                            scanner.bulk_length = static_cast<std::size_t>(bulk_length);
                            scanner.bulk_remaining = scanner.bulk_length + 2;
                            scanner.phase = kPhaseBulk;
                            continue;
                        }
                        if (prefix == '*' || prefix == '~' || prefix == '>')
                        {
                            if (line == "?")
                            {
                                error = "streamed aggregates are not supported";
                                return RespParseStatus::error;
                            }
                            long long count = 0;
                            if (!parse_strict_int64_view(line, count) || count < -1)
                            {
                                error = "invalid aggregate length";
                                return RespParseStatus::error;
                            }
                            if (count == -1)
                            {
                                if (complete_leaf())
                                {
                                    return RespParseStatus::ok;
                                }
                                continue;
                            }
                            if (static_cast<unsigned long long>(count) > static_cast<unsigned long long>(limits.max_array_length))
                            {
                                error = "aggregate reply exceeds max_array_length";
                                return RespParseStatus::error;
                            }
                            if (count == 0)
                            {
                                if (complete_leaf())
                                {
                                    return RespParseStatus::ok;
                                }
                                continue;
                            }
                            scanner.stack.push_back(RespScanFrame{ static_cast<std::size_t>(count) });
                            scanner.phase = kPhaseType;
                            scanner.prefix = 0;
                            continue;
                        }
                        if (prefix == '%' || prefix == '|')
                        {
                            if (line == "?")
                            {
                                error = "streamed aggregates are not supported";
                                return RespParseStatus::error;
                            }
                            long long count = 0;
                            if (!parse_strict_int64_view(line, count) || count < 0)
                            {
                                error = "invalid map length";
                                return RespParseStatus::error;
                            }
                            if (static_cast<unsigned long long>(count) > static_cast<unsigned long long>(limits.max_array_length))
                            {
                                error = "map reply exceeds max_array_length";
                                return RespParseStatus::error;
                            }
                            const std::size_t children = static_cast<std::size_t>(count) * 2 + (prefix == '|' ? 1 : 0);
                            if (children == 0)
                            {
                                if (complete_leaf())
                                {
                                    return RespParseStatus::ok;
                                }
                                continue;
                            }
                            if (children > limits.max_array_length)
                            {
                                error = "reply has too many elements";
                                return RespParseStatus::error;
                            }
                            scanner.stack.push_back(RespScanFrame{ children });
                            scanner.phase = kPhaseType;
                            scanner.prefix = 0;
                            continue;
                        }
                        error = "unknown RESP type";
                        return RespParseStatus::error;
                    }

                    if (scanner.phase == kPhaseBulk)
                    {
                        if (data.size() - scanner.pos < scanner.bulk_remaining)
                        {
                            return RespParseStatus::incomplete;
                        }
                        const std::size_t crlf = scanner.pos + scanner.bulk_length;
                        const char prefix = scanner.prefix;
                        if (data[crlf] != '\r' || data[crlf + 1] != '\n')
                        {
                            if (prefix == '$')
                            {
                                error = "bulk reply missing CRLF";
                            }
                            else if (prefix == '!')
                            {
                                error = "blob error missing CRLF";
                            }
                            else
                            {
                                error = "verbatim string missing CRLF";
                            }
                            return RespParseStatus::error;
                        }
                        if (prefix == '=' && data[scanner.pos + 3] != ':')
                        {
                            error = "invalid verbatim format";
                            return RespParseStatus::error;
                        }
                        scanner.pos = crlf + 2;
                        scanner.phase = kPhaseType;
                        if (complete_leaf())
                        {
                            return RespParseStatus::ok;
                        }
                        continue;
                    }

                    error = "malformed reply";
                    return RespParseStatus::error;
                }
            }

            bool parse_double_line(const std::string& line, double& out)
            {
                if (line.empty())
                {
                    return false;
                }
                const std::string lower = lower_ascii(line);
                if (lower == "inf" || lower == "+inf")
                {
                    out = std::numeric_limits<double>::infinity();
                    return true;
                }
                if (lower == "-inf")
                {
                    out = -std::numeric_limits<double>::infinity();
                    return true;
                }
                if (lower == "nan" || lower == "+nan" || lower == "-nan")
                {
                    out = std::numeric_limits<double>::quiet_NaN();
                    return true;
                }
                for (char c : line)
                {
                    const bool allowed = (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E';
                    if (!allowed)
                    {
                        return false;
                    }
                }
                char* end = nullptr;
                errno = 0;
                const double value = std::strtod(line.c_str(), &end);
                if (errno == ERANGE || end != line.c_str() + line.size())
                {
                    return false;
                }
                out = value;
                return true;
            }

            bool parse_big_number_line(const std::string& line)
            {
                if (line.empty())
                {
                    return false;
                }
                std::size_t pos = 0;
                if (line[pos] == '-')
                {
                    ++pos;
                }
                if (pos >= line.size())
                {
                    return false;
                }
                for (; pos < line.size(); ++pos)
                {
                    if (line[pos] < '0' || line[pos] > '9')
                    {
                        return false;
                    }
                }
                return true;
            }

            int hex_value(char c)
            {
                if (c >= '0' && c <= '9')
                {
                    return c - '0';
                }
                if (c >= 'a' && c <= 'f')
                {
                    return c - 'a' + 10;
                }
                if (c >= 'A' && c <= 'F')
                {
                    return c - 'A' + 10;
                }
                return -1;
            }

            bool percent_decode(const std::string& input, std::string& out)
            {
                out.clear();
                out.reserve(input.size());
                for (std::size_t i = 0; i < input.size(); ++i)
                {
                    if (input[i] == '%')
                    {
                        if (i + 2 >= input.size())
                        {
                            return false;
                        }
                        const int high = hex_value(input[i + 1]);
                        const int low = hex_value(input[i + 2]);
                        if (high < 0 || low < 0)
                        {
                            return false;
                        }
                        out.push_back(static_cast<char>((high << 4) | low));
                        i += 2;
                    }
                    else
                    {
                        out.push_back(input[i]);
                    }
                }
                return true;
            }

            bool parse_port_text(const std::string& text, int& port)
            {
                if (text.empty())
                {
                    return false;
                }
                long long value = 0;
                for (char c : text)
                {
                    if (c < '0' || c > '9')
                    {
                        return false;
                    }
                    value = value * 10 + (c - '0');
                    if (value > 65535)
                    {
                        return false;
                    }
                }
                if (value <= 0)
                {
                    return false;
                }
                port = static_cast<int>(value);
                return true;
            }
        } // namespace

        bool resp_parse_strict_int64(const std::string& text, long long& out)
        {
            if (text.empty())
            {
                return false;
            }
            std::size_t pos = 0;
            bool negative = false;
            if (text[0] == '-')
            {
                negative = true;
                pos = 1;
            }
            if (pos >= text.size())
            {
                return false;
            }
            const unsigned long long limit = negative ? 9223372036854775808ULL : 9223372036854775807ULL;
            unsigned long long value = 0;
            for (; pos < text.size(); ++pos)
            {
                const char c = text[pos];
                if (c < '0' || c > '9')
                {
                    return false;
                }
                const unsigned long long digit = static_cast<unsigned long long>(c - '0');
                if (value > (limit - digit) / 10)
                {
                    return false;
                }
                value = value * 10 + digit;
            }
            if (negative)
            {
                if (value == 9223372036854775808ULL)
                {
                    out = std::numeric_limits<long long>::min();
                }
                else
                {
                    out = -static_cast<long long>(value);
                }
            }
            else
            {
                out = static_cast<long long>(value);
            }
            return true;
        }

        RespParseStatus scan_resp_frame(
            std::string_view data, const RespParseLimits& limits, RespFrameScanner& scanner, std::size_t& consumed, std::string& error)
        {
            return scan_resp_value(data, limits, scanner, consumed, error);
        }

        RespParseStatus parse_resp_value(
            std::string_view data, std::size_t& pos, const RespParseLimits& limits, int depth, RespParseState& state, RespValue& out,
            std::string& error)
        {
            if (depth > limits.max_depth)
            {
                error = "reply nesting too deep";
                return RespParseStatus::error;
            }
            if (pos >= data.size())
            {
                return RespParseStatus::incomplete;
            }
            if (++state.nodes > limits.max_array_length)
            {
                error = "reply has too many elements";
                return RespParseStatus::error;
            }
            const char prefix = data[pos++];
            std::string line;

            switch (prefix)
            {
                case '+':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (contains_cr_or_lf(line))
                    {
                        error = "invalid simple string";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::simple_string;
                    out.str = std::move(line);
                    return RespParseStatus::ok;
                }
                case '-':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (contains_cr_or_lf(line))
                    {
                        error = "invalid error reply";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::simple_error;
                    out.str = std::move(line);
                    return RespParseStatus::ok;
                }
                case ':':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    long long value = 0;
                    if (!resp_parse_strict_int64(line, value))
                    {
                        error = "invalid integer reply";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::integer;
                    out.integer = value;
                    return RespParseStatus::ok;
                }
                case '$':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (line == "?")
                    {
                        error = "streamed strings are not supported";
                        return RespParseStatus::error;
                    }
                    long long length = 0;
                    if (!resp_parse_strict_int64(line, length) || length < -1)
                    {
                        error = "invalid bulk length";
                        return RespParseStatus::error;
                    }
                    if (length == -1)
                    {
                        out.kind = RespKind::null_value;
                        return RespParseStatus::ok;
                    }
                    if (static_cast<unsigned long long>(length) > static_cast<unsigned long long>(limits.max_bulk_bytes))
                    {
                        error = "bulk reply exceeds max_bulk_bytes";
                        return RespParseStatus::error;
                    }
                    const std::size_t byte_length = static_cast<std::size_t>(length);
                    if (byte_length + 2 > data.size() - pos)
                    {
                        return RespParseStatus::incomplete;
                    }
                    if (data[pos + byte_length] != '\r' || data[pos + byte_length + 1] != '\n')
                    {
                        error = "bulk reply missing CRLF";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::bulk_string;
                    out.str.assign(data.data() + pos, byte_length);
                    pos += byte_length + 2;
                    return RespParseStatus::ok;
                }
                case '*':
                case '~':
                case '>':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (line == "?")
                    {
                        error = "streamed aggregates are not supported";
                        return RespParseStatus::error;
                    }
                    long long count = 0;
                    if (!resp_parse_strict_int64(line, count) || count < -1)
                    {
                        error = "invalid aggregate length";
                        return RespParseStatus::error;
                    }
                    if (count == -1)
                    {
                        out.kind = RespKind::null_value;
                        return RespParseStatus::ok;
                    }
                    if (static_cast<unsigned long long>(count) > static_cast<unsigned long long>(limits.max_array_length))
                    {
                        error = "aggregate reply exceeds max_array_length";
                        return RespParseStatus::error;
                    }
                    if (prefix == '*')
                    {
                        out.kind = RespKind::array;
                    }
                    else if (prefix == '~')
                    {
                        out.kind = RespKind::set;
                    }
                    else
                    {
                        out.kind = RespKind::push;
                    }
                    const std::size_t element_count = static_cast<std::size_t>(count);
                    out.elements.reserve(std::min<std::size_t>(element_count, 64));
                    for (std::size_t i = 0; i < element_count; ++i)
                    {
                        RespValue element;
                        status = parse_resp_value(data, pos, limits, depth + 1, state, element, error);
                        if (status != RespParseStatus::ok)
                        {
                            return status;
                        }
                        out.elements.push_back(std::move(element));
                    }
                    return RespParseStatus::ok;
                }
                case '%':
                case '|':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (line == "?")
                    {
                        error = "streamed aggregates are not supported";
                        return RespParseStatus::error;
                    }
                    long long count = 0;
                    if (!resp_parse_strict_int64(line, count) || count < 0)
                    {
                        error = "invalid map length";
                        return RespParseStatus::error;
                    }
                    if (static_cast<unsigned long long>(count) > static_cast<unsigned long long>(limits.max_array_length))
                    {
                        error = "map reply exceeds max_array_length";
                        return RespParseStatus::error;
                    }
                    const std::size_t pair_count = static_cast<std::size_t>(count);
                    std::vector<std::pair<RespValue, RespValue>> pairs;
                    pairs.reserve(std::min<std::size_t>(pair_count, 32));
                    for (std::size_t i = 0; i < pair_count; ++i)
                    {
                        RespValue key;
                        RespValue value;
                        status = parse_resp_value(data, pos, limits, depth + 1, state, key, error);
                        if (status != RespParseStatus::ok)
                        {
                            return status;
                        }
                        status = parse_resp_value(data, pos, limits, depth + 1, state, value, error);
                        if (status != RespParseStatus::ok)
                        {
                            return status;
                        }
                        pairs.emplace_back(std::move(key), std::move(value));
                    }
                    if (prefix == '%')
                    {
                        out.kind = RespKind::map;
                        out.pairs = std::move(pairs);
                        return RespParseStatus::ok;
                    }
                    status = parse_resp_value(data, pos, limits, depth + 1, state, out, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    out.attributes = std::move(pairs);
                    return RespParseStatus::ok;
                }
                case '_':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (!line.empty())
                    {
                        error = "invalid null reply";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::null_value;
                    return RespParseStatus::ok;
                }
                case '#':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (line == "t")
                    {
                        out.kind = RespKind::boolean;
                        out.boolean = true;
                        return RespParseStatus::ok;
                    }
                    if (line == "f")
                    {
                        out.kind = RespKind::boolean;
                        out.boolean = false;
                        return RespParseStatus::ok;
                    }
                    error = "invalid boolean reply";
                    return RespParseStatus::error;
                }
                case ',':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    double value = 0.0;
                    if (!parse_double_line(line, value))
                    {
                        error = "invalid double reply";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::double_value;
                    out.number = value;
                    return RespParseStatus::ok;
                }
                case '(':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    if (!parse_big_number_line(line))
                    {
                        error = "invalid big number reply";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::big_number;
                    out.str = std::move(line);
                    return RespParseStatus::ok;
                }
                case '!':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    long long length = 0;
                    if (!resp_parse_strict_int64(line, length) || length < 0)
                    {
                        error = "invalid blob error length";
                        return RespParseStatus::error;
                    }
                    if (static_cast<unsigned long long>(length) > static_cast<unsigned long long>(limits.max_bulk_bytes))
                    {
                        error = "blob error exceeds max_bulk_bytes";
                        return RespParseStatus::error;
                    }
                    const std::size_t byte_length = static_cast<std::size_t>(length);
                    if (byte_length + 2 > data.size() - pos)
                    {
                        return RespParseStatus::incomplete;
                    }
                    if (data[pos + byte_length] != '\r' || data[pos + byte_length + 1] != '\n')
                    {
                        error = "blob error missing CRLF";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::blob_error;
                    out.str.assign(data.data() + pos, byte_length);
                    pos += byte_length + 2;
                    return RespParseStatus::ok;
                }
                case '=':
                {
                    RespParseStatus status = read_line(data, pos, limits.max_bulk_bytes, line, error);
                    if (status != RespParseStatus::ok)
                    {
                        return status;
                    }
                    long long length = 0;
                    if (!resp_parse_strict_int64(line, length) || length < 4)
                    {
                        error = "invalid verbatim length";
                        return RespParseStatus::error;
                    }
                    if (static_cast<unsigned long long>(length) > static_cast<unsigned long long>(limits.max_bulk_bytes))
                    {
                        error = "verbatim string exceeds max_bulk_bytes";
                        return RespParseStatus::error;
                    }
                    const std::size_t byte_length = static_cast<std::size_t>(length);
                    if (byte_length + 2 > data.size() - pos)
                    {
                        return RespParseStatus::incomplete;
                    }
                    if (data[pos + byte_length] != '\r' || data[pos + byte_length + 1] != '\n')
                    {
                        error = "verbatim string missing CRLF";
                        return RespParseStatus::error;
                    }
                    if (data[pos + 3] != ':')
                    {
                        error = "invalid verbatim format";
                        return RespParseStatus::error;
                    }
                    out.kind = RespKind::verbatim_string;
                    out.format.assign(data.data() + pos, 3);
                    out.str.assign(data.data() + pos + 4, byte_length - 4);
                    pos += byte_length + 2;
                    return RespParseStatus::ok;
                }
                default:
                    error = "unknown RESP type";
                    return RespParseStatus::error;
            }
        }

        void append_resp_command(std::string& out, const std::vector<std::string>& args)
        {
            out.push_back('*');
            out += std::to_string(args.size());
            out += "\r\n";
            for (const std::string& arg : args)
            {
                out.push_back('$');
                out += std::to_string(arg.size());
                out += "\r\n";
                out.append(arg);
                out += "\r\n";
            }
        }

        std::string encode_resp_command(const std::vector<std::string>& args)
        {
            std::string out;
            append_resp_command(out, args);
            return out;
        }

        bool resp_value_is_error(const RespValue& value)
        {
            return value.kind == RespKind::simple_error || value.kind == RespKind::blob_error;
        }

        const std::string& resp_error_text(const RespValue& value)
        {
            return value.str;
        }

        std::string resp_error_code(const std::string& message)
        {
            const std::size_t space = message.find(' ');
            if (space == std::string::npos)
            {
                return message;
            }
            return message.substr(0, space);
        }

        bool resp_is_auth_error(const RespValue& value)
        {
            const std::string text = resp_error_text(value);
            const std::string code = lower_ascii(resp_error_code(text));
            if (code == "wrongpass" || code == "noauth")
            {
                return true;
            }
            const std::string lower = lower_ascii(text);
            return lower.find("password") != std::string::npos || lower.find("authentication") != std::string::npos;
        }

        bool resp_is_unknown_command_error(const RespValue& value)
        {
            const std::string text = resp_error_text(value);
            const std::string code = lower_ascii(resp_error_code(text));
            if (code == "noproto")
            {
                return true;
            }
            const std::string lower = lower_ascii(text);
            return lower.find("unknown command") != std::string::npos;
        }

        bool parse_redis_url(const std::string& url, RedisUrlParts& out)
        {
            const auto sep = url.find("://");
            if (sep == std::string::npos)
            {
                return false;
            }
            out.scheme = lower_ascii(url.substr(0, sep));
            if (out.scheme == "redis" || out.scheme == "valkey")
            {
                out.tls = false;
            }
            else if (out.scheme == "rediss" || out.scheme == "valkeys")
            {
                out.tls = true;
            }
            else
            {
                return false;
            }

            const std::size_t pos = sep + 3;
            const auto authority_end = url.find_first_of("/?#", pos);
            const std::string authority = url.substr(pos, authority_end == std::string::npos ? std::string::npos : authority_end - pos);
            if (authority.empty())
            {
                return false;
            }

            std::string host_port = authority;
            const auto at = authority.rfind('@');
            if (at != std::string::npos)
            {
                const std::string userinfo = authority.substr(0, at);
                host_port = authority.substr(at + 1);
                const auto colon = userinfo.find(':');
                const std::string raw_user = colon == std::string::npos ? userinfo : userinfo.substr(0, colon);
                const std::string raw_pass = colon == std::string::npos ? std::string() : userinfo.substr(colon + 1);
                if (!raw_user.empty())
                {
                    if (!percent_decode(raw_user, out.username))
                    {
                        return false;
                    }
                    out.has_username = true;
                }
                if (colon != std::string::npos)
                {
                    if (!percent_decode(raw_pass, out.password))
                    {
                        return false;
                    }
                    out.has_password = true;
                }
            }
            if (host_port.empty())
            {
                return false;
            }

            bool has_port = false;
            if (host_port[0] == '[')
            {
                const auto close = host_port.find(']');
                if (close == std::string::npos || close == 1)
                {
                    return false;
                }
                out.host = host_port.substr(1, close - 1);
                if (close + 1 < host_port.size())
                {
                    if (host_port[close + 1] != ':')
                    {
                        return false;
                    }
                    if (!parse_port_text(host_port.substr(close + 2), out.port))
                    {
                        return false;
                    }
                    has_port = true;
                }
            }
            else
            {
                const auto colon = host_port.find(':');
                if (colon != std::string::npos)
                {
                    if (host_port.find(':', colon + 1) != std::string::npos)
                    {
                        return false;
                    }
                    out.host = host_port.substr(0, colon);
                    if (!parse_port_text(host_port.substr(colon + 1), out.port))
                    {
                        return false;
                    }
                    has_port = true;
                }
                else
                {
                    out.host = host_port;
                }
            }
            if (out.host.empty())
            {
                return false;
            }
            if (!has_port)
            {
                out.port = out.tls ? k_redis_default_tls_port : k_redis_default_port;
            }

            if (authority_end != std::string::npos && url[authority_end] == '/')
            {
                const auto path_end = url.find_first_of("?#", authority_end + 1);
                const std::string path = url.substr(
                    authority_end + 1, path_end == std::string::npos ? std::string::npos : path_end - authority_end - 1);
                if (!path.empty())
                {
                    long long db = 0;
                    if (!resp_parse_strict_int64(path, db) || db < 0 || db > std::numeric_limits<int>::max())
                    {
                        return false;
                    }
                    out.db = static_cast<int>(db);
                    out.has_db = true;
                }
            }
            return true;
        }

        void push_redis_error(lua_State* L, const std::string& code, const std::string& message, std::uint64_t handle, const std::string& redis_code)
        {
            lua_createtable(L, 0, redis_code.empty() ? 4 : 5);
            push_string(L, code);
            lua_setfield(L, -2, "code");
            push_string(L, message);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "redis");
            lua_setfield(L, -2, "module");
            push_lua_unsigned(L, static_cast<unsigned long long>(handle));
            lua_setfield(L, -2, "handle");
            if (!redis_code.empty())
            {
                push_string(L, redis_code);
                lua_setfield(L, -2, "redis_code");
            }
        }

        void push_resp_value(lua_State* L, const RespValue& value)
        {
            switch (value.kind)
            {
                case RespKind::simple_string:
                case RespKind::bulk_string:
                case RespKind::verbatim_string:
                case RespKind::big_number:
                {
                    push_string(L, value.str);
                    return;
                }
                case RespKind::simple_error:
                case RespKind::blob_error:
                {
                    push_redis_error(L, "redis_error", value.str, 0, resp_error_code(value.str));
                    return;
                }
                case RespKind::integer:
                {
                    if (value.integer >= -9007199254740992LL && value.integer <= 9007199254740992LL)
                    {
                        push_lua_integer(L, value.integer);
                    }
                    else
                    {
                        push_string(L, std::to_string(value.integer));
                    }
                    return;
                }
                case RespKind::double_value:
                {
                    lua_pushnumber(L, static_cast<lua_Number>(value.number));
                    return;
                }
                case RespKind::boolean:
                {
                    lua_pushboolean(L, value.boolean ? 1 : 0);
                    return;
                }
                case RespKind::null_value:
                {
                    lua_pushnil(L);
                    return;
                }
                case RespKind::array:
                case RespKind::set:
                case RespKind::push:
                {
                    lua_createtable(L, static_cast<int>(std::min<std::size_t>(value.elements.size(), 65536)), 0);
                    for (std::size_t i = 0; i < value.elements.size(); ++i)
                    {
                        push_resp_value(L, value.elements[i]);
                        lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
                    }
                    return;
                }
                case RespKind::map:
                {
                    lua_createtable(L, 0, static_cast<int>(std::min<std::size_t>(value.pairs.size(), 65536)));
                    for (const auto& pair : value.pairs)
                    {
                        if (pair.first.kind == RespKind::null_value)
                        {
                            continue;
                        }
                        if (pair.first.kind == RespKind::double_value && std::isnan(pair.first.number))
                        {
                            continue;
                        }
                        push_resp_value(L, pair.first);
                        if (lua_isnil(L, -1))
                        {
                            lua_pop(L, 1);
                            continue;
                        }
                        push_resp_value(L, pair.second);
                        lua_settable(L, -3);
                    }
                    return;
                }
            }
            lua_pushnil(L);
        }

        void RedisHandshake::reset(const RedisHandshakeConfig& config)
        {
            config_ = config;
            steps_.clear();
            current_ = Step{};
            has_current_ = false;
            completed_ = false;
            active_protocol_ = 2;
            build_initial_steps();
        }

        bool RedisHandshake::complete() const
        {
            return completed_;
        }

        int RedisHandshake::active_protocol() const
        {
            return active_protocol_;
        }

        bool RedisHandshake::next_command(std::string& encoded)
        {
            if (steps_.empty())
            {
                completed_ = true;
                return false;
            }
            current_ = std::move(steps_.front());
            steps_.pop_front();
            has_current_ = true;
            encoded = encode_resp_command(current_.args);
            return true;
        }

        bool RedisHandshake::on_reply(const RespValue& value, std::string& error_code, std::string& error_message)
        {
            has_current_ = false;
            if (resp_value_is_error(value))
            {
                const std::string text = resp_error_text(value);
                if (current_.kind == StepKind::hello)
                {
                    if (resp_is_auth_error(value))
                    {
                        error_code = "auth_error";
                        error_message = text;
                        return false;
                    }
                    if (resp_is_unknown_command_error(value))
                    {
                        if (config_.protocol_mode == 0)
                        {
                            active_protocol_ = 2;
                            build_resp2_steps();
                            return true;
                        }
                        error_code = "protocol_error";
                        error_message = "server does not support RESP3: " + text;
                        return false;
                    }
                    error_code = "protocol_error";
                    error_message = text;
                    return false;
                }
                if (current_.kind == StepKind::auth)
                {
                    error_code = "auth_error";
                    error_message = text;
                    return false;
                }
                error_code = "protocol_error";
                error_message = text;
                return false;
            }
            if (current_.kind == StepKind::hello)
            {
                active_protocol_ = 3;
            }
            return true;
        }

        void RedisHandshake::build_initial_steps()
        {
            if (config_.protocol_mode == 2)
            {
                build_resp2_steps();
                return;
            }
            Step hello;
            hello.kind = StepKind::hello;
            hello.args.push_back("HELLO");
            hello.args.push_back("3");
            if (config_.has_password)
            {
                hello.args.push_back("AUTH");
                hello.args.push_back(config_.has_username ? config_.username : "default");
                hello.args.push_back(config_.password);
            }
            if (!config_.for_subscription && !config_.client_name.empty())
            {
                hello.args.push_back("SETNAME");
                hello.args.push_back(config_.client_name);
            }
            steps_.push_back(std::move(hello));
            if (!config_.for_subscription && config_.db != 0)
            {
                Step select;
                select.kind = StepKind::select;
                select.args.push_back("SELECT");
                select.args.push_back(std::to_string(config_.db));
                steps_.push_back(std::move(select));
            }
        }

        void RedisHandshake::build_resp2_steps()
        {
            if (config_.has_password)
            {
                Step auth;
                auth.kind = StepKind::auth;
                auth.args = auth_args();
                steps_.push_back(std::move(auth));
            }
            if (!config_.for_subscription && !config_.client_name.empty())
            {
                Step setname;
                setname.kind = StepKind::setname;
                setname.args.push_back("CLIENT");
                setname.args.push_back("SETNAME");
                setname.args.push_back(config_.client_name);
                steps_.push_back(std::move(setname));
            }
            if (!config_.for_subscription && config_.db != 0)
            {
                Step select;
                select.kind = StepKind::select;
                select.args.push_back("SELECT");
                select.args.push_back(std::to_string(config_.db));
                steps_.push_back(std::move(select));
            }
        }

        std::vector<std::string> RedisHandshake::auth_args() const
        {
            std::vector<std::string> args;
            args.push_back("AUTH");
            if (config_.has_username)
            {
                args.push_back(config_.username);
            }
            args.push_back(config_.password);
            return args;
        }
    } // namespace redis_detail
} // namespace selenite
