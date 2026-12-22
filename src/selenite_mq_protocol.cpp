#include "selenite_mq.hpp"
#include "selenite_socket_stream.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif
#include "selenite_lua_util.hpp"
#include "selenite_mq_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace mq_detail;

    namespace mq_detail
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

        bool parse_mq_url(const std::string& url, MqUrlParts& out)
        {
            auto sep = url.find("://");
            if (sep == std::string::npos)
            {
                return false;
            }
            out.scheme = ascii_lower(url.substr(0, sep));
            if (out.scheme != "mqtt" && out.scheme != "mqtts")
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
                out.port = out.scheme == "mqtts" ? 8883 : 1883;
            }
            return true;
        }
    } // namespace mq_detail

    namespace mq_detail
    {
        void append_u16(std::string& out, std::uint16_t value)
        {
            out.push_back(static_cast<char>((value >> 8) & 0xff));
            out.push_back(static_cast<char>(value & 0xff));
        }

        void append_varint(std::string& out, std::uint32_t value)
        {
            do
            {
                std::uint8_t digit = static_cast<std::uint8_t>(value % 128);
                value /= 128;
                if (value > 0)
                {
                    digit = static_cast<std::uint8_t>(digit | 0x80);
                }
                out.push_back(static_cast<char>(digit));
            } while (value > 0);
        }

        bool read_varint_at(std::string_view data, std::size_t& pos, std::uint32_t& out)
        {
            std::uint32_t value = 0;
            std::uint32_t multiplier = 1;
            for (int bytes = 0; bytes < 4; ++bytes)
            {
                if (pos >= data.size())
                {
                    return false;
                }
                std::uint8_t digit = static_cast<std::uint8_t>(data[pos++]);
                value += static_cast<std::uint32_t>(digit & 0x7f) * multiplier;
                if ((digit & 0x80) == 0)
                {
                    out = value;
                    return true;
                }
                multiplier *= 128;
            }
            return false;
        }

        bool skip_mq_properties(std::string_view data, std::size_t& pos)
        {
            std::uint32_t length = 0;
            if (!read_varint_at(data, pos, length))
            {
                return false;
            }
            if (pos + length > data.size())
            {
                return false;
            }
            pos += length;
            return true;
        }

        void append_mq_string(std::string& out, const std::string& value)
        {
            append_u16(out, static_cast<std::uint16_t>(value.size()));
            out.append(value);
        }

        std::string build_packet(std::uint8_t first, const std::string& body)
        {
            if (body.size() > k_mq_max_remaining)
            {
                return std::string();
            }
            std::string out;
            out.reserve(body.size() + 5);
            out.push_back(static_cast<char>(first));
            std::uint32_t remaining = static_cast<std::uint32_t>(body.size());
            do
            {
                std::uint8_t digit = static_cast<std::uint8_t>(remaining % 128);
                remaining /= 128;
                if (remaining > 0)
                {
                    digit = static_cast<std::uint8_t>(digit | 0x80);
                }
                out.push_back(static_cast<char>(digit));
            } while (remaining > 0);
            out.append(body);
            return out;
        }

        bool read_u16_at(std::string_view data, std::size_t& pos, std::uint16_t& out)
        {
            if (pos + 2 > data.size())
            {
                return false;
            }
            out = static_cast<std::uint16_t>((static_cast<std::uint8_t>(data[pos]) << 8) | static_cast<std::uint8_t>(data[pos + 1]));
            pos += 2;
            return true;
        }

        bool read_mq_string(std::string_view data, std::size_t& pos, std::string& out)
        {
            std::uint16_t length = 0;
            if (!read_u16_at(data, pos, length))
            {
                return false;
            }
            if (pos + length > data.size())
            {
                return false;
            }
            out.assign(data.data() + pos, length);
            pos += length;
            return true;
        }

        bool read_mq_string_view(std::string_view data, std::size_t& pos, std::string_view& out)
        {
            std::uint16_t length = 0;
            if (!read_u16_at(data, pos, length))
            {
                return false;
            }
            if (pos + length > data.size())
            {
                return false;
            }
            out = data.substr(pos, length);
            pos += length;
            return true;
        }

        std::vector<std::string> split_topic(const std::string& value)
        {
            std::vector<std::string> parts;
            std::size_t start = 0;
            while (true)
            {
                std::size_t slash = value.find('/', start);
                if (slash == std::string::npos)
                {
                    parts.push_back(value.substr(start));
                    break;
                }
                parts.push_back(value.substr(start, slash - start));
                start = slash + 1;
            }
            return parts;
        }

        bool mq_valid_topic_name(const std::string& topic)
        {
            if (topic.empty() || topic.size() > 65535)
            {
                return false;
            }
            return topic.find('#') == std::string::npos && topic.find('+') == std::string::npos;
        }

        bool mq_valid_topic_filter(const std::string& filter)
        {
            if (filter.empty() || filter.size() > 65535)
            {
                return false;
            }
            std::vector<std::string> parts = split_topic(filter);
            for (std::size_t i = 0; i < parts.size(); ++i)
            {
                if (parts[i].find('#') != std::string::npos)
                {
                    if (parts[i] != "#" || i + 1 != parts.size())
                    {
                        return false;
                    }
                }
                if (parts[i].find('+') != std::string::npos && parts[i] != "+")
                {
                    return false;
                }
            }
            return true;
        }

        bool mq_topic_matches(const std::string& filter, const std::string& topic)
        {
            const std::string_view filter_view(filter);
            const std::string_view topic_view(topic);
            std::size_t filter_pos = 0;
            std::size_t topic_pos = 0;
            while (true)
            {
                if (filter_pos > filter_view.size())
                {
                    return false;
                }
                const std::size_t filter_sep = filter_view.find('/', filter_pos);
                const std::string_view filter_token = filter_sep == std::string_view::npos ? filter_view.substr(filter_pos)
                                                                                           : filter_view.substr(filter_pos, filter_sep - filter_pos);
                if (filter_token == "#")
                {
                    return true;
                }
                if (topic_pos > topic_view.size())
                {
                    return false;
                }
                const std::size_t topic_sep = topic_view.find('/', topic_pos);
                const std::string_view topic_token = topic_sep == std::string_view::npos ? topic_view.substr(topic_pos)
                                                                                         : topic_view.substr(topic_pos, topic_sep - topic_pos);
                if (filter_token != "+" && filter_token != topic_token)
                {
                    return false;
                }
                const bool filter_last = filter_sep == std::string_view::npos;
                const bool topic_last = topic_sep == std::string_view::npos;
                if (filter_last && topic_last)
                {
                    return true;
                }
                if (filter_last)
                {
                    return false;
                }
                if (topic_last)
                {
                    const std::size_t next_pos = filter_sep + 1;
                    const std::size_t next_sep = filter_view.find('/', next_pos);
                    const std::string_view next_token = next_sep == std::string_view::npos ? filter_view.substr(next_pos)
                                                                                           : filter_view.substr(next_pos, next_sep - next_pos);
                    return next_token == "#";
                }
                filter_pos = filter_sep + 1;
                topic_pos = topic_sep + 1;
            }
        }

        std::string mqtt_connack_message(int code)
        {
            switch (code)
            {
                case 1:
                    return "unacceptable protocol version";
                case 2:
                    return "identifier rejected";
                case 3:
                    return "server unavailable";
                case 4:
                    return "bad user name or password";
                case 5:
                    return "not authorized";
                case 0x80:
                    return "unspecified error";
                case 0x81:
                    return "malformed packet";
                case 0x82:
                    return "protocol error";
                case 0x83:
                    return "implementation specific error";
                case 0x84:
                    return "unsupported protocol version";
                case 0x85:
                    return "client identifier not valid";
                case 0x86:
                    return "bad user name or password";
                case 0x87:
                    return "not authorized";
                case 0x88:
                    return "server unavailable";
                case 0x89:
                    return "server busy";
                case 0x8a:
                    return "banned";
                default:
                    return "connection refused";
            }
        }
    } // namespace mq_detail

} // namespace selenite
