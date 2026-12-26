#include "selenite_sql_mysql_protocol.hpp"
#include "selenite_sql_crypto.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>

namespace selenite::sql_mysql_protocol
{
    namespace
    {
        constexpr std::size_t k_max_packet_payload = 0xFFFFFFu;

        std::uint32_t read_u24_le(const unsigned char* data)
        {
            return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) | (static_cast<std::uint32_t>(data[2]) << 16);
        }

        std::uint32_t read_u32_le(const unsigned char* data)
        {
            return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) | (static_cast<std::uint32_t>(data[2]) << 16)
                | (static_cast<std::uint32_t>(data[3]) << 24);
        }

        std::uint64_t read_u64_le(const unsigned char* data)
        {
            std::uint64_t value = 0;
            for (int i = 7; i >= 0; --i)
            {
                value = (value << 8) | data[i];
            }
            return value;
        }

        bool take_u8(const char*& data, std::size_t& size, std::uint8_t& out)
        {
            if (size < 1)
            {
                return false;
            }
            out = static_cast<std::uint8_t>(data[0]);
            ++data;
            --size;
            return true;
        }

        bool take_u16_le(const char*& data, std::size_t& size, std::uint16_t& out)
        {
            if (size < 2)
            {
                return false;
            }
            const auto* bytes = reinterpret_cast<const unsigned char*>(data);
            out = static_cast<std::uint16_t>(bytes[0] | (static_cast<std::uint16_t>(bytes[1]) << 8));
            data += 2;
            size -= 2;
            return true;
        }

        bool take_u24_le(const char*& data, std::size_t& size, std::uint32_t& out)
        {
            if (size < 3)
            {
                return false;
            }
            out = read_u24_le(reinterpret_cast<const unsigned char*>(data));
            data += 3;
            size -= 3;
            return true;
        }

        bool take_u32_le(const char*& data, std::size_t& size, std::uint32_t& out)
        {
            if (size < 4)
            {
                return false;
            }
            out = read_u32_le(reinterpret_cast<const unsigned char*>(data));
            data += 4;
            size -= 4;
            return true;
        }

        bool take_u64_le(const char*& data, std::size_t& size, std::uint64_t& out)
        {
            if (size < 8)
            {
                return false;
            }
            out = read_u64_le(reinterpret_cast<const unsigned char*>(data));
            data += 8;
            size -= 8;
            return true;
        }

        bool take_bytes(const char*& data, std::size_t& size, std::size_t count, std::string& out)
        {
            if (size < count)
            {
                return false;
            }
            out.assign(data, count);
            data += count;
            size -= count;
            return true;
        }

        bool parse_signed_i64(const std::string& text, std::int64_t& out)
        {
            if (text.empty())
            {
                return false;
            }
            std::int64_t value = 0;
            const char* begin = text.data();
            const char* end = text.data() + text.size();
            const auto result = std::from_chars(begin, end, value);
            if (result.ec != std::errc() || result.ptr != end)
            {
                return false;
            }
            out = value;
            return true;
        }

        bool parse_unsigned_u64(const std::string& text, std::uint64_t& out)
        {
            if (text.empty() || text[0] == '-' || text[0] == '+')
            {
                return false;
            }
            std::uint64_t value = 0;
            const char* begin = text.data();
            const char* end = text.data() + text.size();
            const auto result = std::from_chars(begin, end, value);
            if (result.ec != std::errc() || result.ptr != end)
            {
                return false;
            }
            out = value;
            return true;
        }

        bool parse_double_text(const std::string& text, double& out)
        {
            if (text.empty())
            {
                return false;
            }
            std::string lower = text;
            for (char& ch : lower)
            {
                if (ch >= 'A' && ch <= 'Z')
                {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            if (lower == "nan")
            {
                out = std::numeric_limits<double>::quiet_NaN();
                return true;
            }
            if (lower == "inf" || lower == "+inf" || lower == "infinity" || lower == "+infinity")
            {
                out = std::numeric_limits<double>::infinity();
                return true;
            }
            if (lower == "-inf" || lower == "-infinity")
            {
                out = -std::numeric_limits<double>::infinity();
                return true;
            }
            double value = 0.0;
            const char* begin = text.data();
            const char* end = text.data() + text.size();
            if (*begin == '+')
            {
                ++begin;
            }
            const auto result = std::from_chars(begin, end, value, std::chars_format::general);
            if (result.ec != std::errc() || result.ptr != end)
            {
                return false;
            }
            out = value;
            return true;
        }

        bool is_signed_safe(std::int64_t value)
        {
            constexpr std::int64_t k_limit = 9007199254740992LL;
            return value >= -k_limit && value <= k_limit;
        }

        bool is_unsigned_safe(std::uint64_t value)
        {
            return value <= 9007199254740992ULL;
        }

        void set_integer(DecodedValue& out, std::int64_t value)
        {
            if (is_signed_safe(value))
            {
                out.kind = DecodedValue::Kind::integer;
                out.integer = value;
            }
            else
            {
                out.kind = DecodedValue::Kind::text;
                out.text = std::to_string(value);
            }
        }

        void set_unsigned(DecodedValue& out, std::uint64_t value)
        {
            if (is_unsigned_safe(value))
            {
                out.kind = DecodedValue::Kind::integer;
                out.integer = static_cast<std::int64_t>(value);
            }
            else
            {
                out.kind = DecodedValue::Kind::text;
                out.text = std::to_string(value);
            }
        }

        bool is_date_type(std::uint8_t type)
        {
            return type == static_cast<std::uint8_t>(Type::date) || type == static_cast<std::uint8_t>(Type::newdate);
        }

        bool is_datetime_type(std::uint8_t type)
        {
            return type == static_cast<std::uint8_t>(Type::datetime) || type == static_cast<std::uint8_t>(Type::timestamp)
                || type == static_cast<std::uint8_t>(Type::datetime2) || type == static_cast<std::uint8_t>(Type::timestamp2);
        }

        bool is_time_type(std::uint8_t type)
        {
            return type == static_cast<std::uint8_t>(Type::time) || type == static_cast<std::uint8_t>(Type::time2);
        }

        bool is_blob_type(std::uint8_t type)
        {
            return type == static_cast<std::uint8_t>(Type::tiny_blob) || type == static_cast<std::uint8_t>(Type::medium_blob)
                || type == static_cast<std::uint8_t>(Type::long_blob) || type == static_cast<std::uint8_t>(Type::blob);
        }

        bool is_string_type(std::uint8_t type)
        {
            return type == static_cast<std::uint8_t>(Type::varchar) || type == static_cast<std::uint8_t>(Type::var_string)
                || type == static_cast<std::uint8_t>(Type::string_type) || type == static_cast<std::uint8_t>(Type::json)
                || type == static_cast<std::uint8_t>(Type::enum_type) || type == static_cast<std::uint8_t>(Type::set_type)
                || type == static_cast<std::uint8_t>(Type::geometry);
        }

        bool is_integer_type_for_text(std::uint8_t type)
        {
            return type == static_cast<std::uint8_t>(Type::tiny) || type == static_cast<std::uint8_t>(Type::short_type)
                || type == static_cast<std::uint8_t>(Type::long_type) || type == static_cast<std::uint8_t>(Type::longlong)
                || type == static_cast<std::uint8_t>(Type::int24) || type == static_cast<std::uint8_t>(Type::year);
        }

        void pad_number(std::string& out, std::uint64_t value, int width)
        {
            const std::string digits = std::to_string(value);
            if (digits.size() < static_cast<std::size_t>(width))
            {
                out.append(static_cast<std::size_t>(width) - digits.size(), '0');
            }
            out.append(digits);
        }

        std::string format_date_parts(
            std::uint16_t year, std::uint8_t month, std::uint8_t day, bool has_time, std::uint8_t hour, std::uint8_t minute, std::uint8_t second,
            bool has_micro, std::uint32_t microsecond)
        {
            std::string out;
            out.reserve(32);
            pad_number(out, year, 4);
            out.push_back('-');
            pad_number(out, month, 2);
            out.push_back('-');
            pad_number(out, day, 2);
            if (has_time)
            {
                out.push_back(' ');
                pad_number(out, hour, 2);
                out.push_back(':');
                pad_number(out, minute, 2);
                out.push_back(':');
                pad_number(out, second, 2);
                if (has_micro)
                {
                    out.push_back('.');
                    pad_number(out, microsecond, 6);
                }
            }
            return out;
        }

        std::string format_time_parts(
            bool negative, std::uint32_t days, std::uint8_t hour, std::uint8_t minute, std::uint8_t second, bool has_micro, std::uint32_t microsecond)
        {
            std::string out;
            if (negative)
            {
                out.push_back('-');
            }
            const std::uint64_t total_hours = static_cast<std::uint64_t>(days) * 24u + hour;
            pad_number(out, total_hours, 2);
            out.push_back(':');
            pad_number(out, minute, 2);
            out.push_back(':');
            pad_number(out, second, 2);
            if (has_micro)
            {
                out.push_back('.');
                pad_number(out, microsecond, 6);
            }
            return out;
        }

        bool decode_binary_value(const Column& column, const char*& data, std::size_t& size, bool decode, DecodedValue& out, std::string& error)
        {
            const std::uint8_t type = column.type_code;
            const bool is_unsigned = column.unsigned_flag();
            const bool is_binary = column.binary_flag() || column.blob_flag();
            if (type == static_cast<std::uint8_t>(Type::null_type))
            {
                out.kind = DecodedValue::Kind::null_value;
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::tiny))
            {
                std::uint8_t raw = 0;
                if (!take_u8(data, size, raw))
                {
                    error = "truncated MySQL tiny value";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(reinterpret_cast<const char*>(&raw), 1);
                    return true;
                }
                if (is_unsigned)
                {
                    set_integer(out, static_cast<std::int64_t>(raw));
                }
                else
                {
                    set_integer(out, static_cast<std::int64_t>(static_cast<std::int8_t>(raw)));
                }
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::short_type) || type == static_cast<std::uint8_t>(Type::year))
            {
                std::uint16_t raw = 0;
                if (!take_u16_le(data, size, raw))
                {
                    error = "truncated MySQL short value";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(reinterpret_cast<const char*>(&raw), 2);
                    return true;
                }
                if (type == static_cast<std::uint8_t>(Type::year))
                {
                    set_integer(out, static_cast<std::int64_t>(raw));
                }
                else if (is_unsigned)
                {
                    set_integer(out, static_cast<std::int64_t>(raw));
                }
                else
                {
                    set_integer(out, static_cast<std::int64_t>(static_cast<std::int16_t>(raw)));
                }
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::long_type) || type == static_cast<std::uint8_t>(Type::int24))
            {
                std::uint32_t raw = 0;
                if (!take_u32_le(data, size, raw))
                {
                    error = "truncated MySQL long value";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(reinterpret_cast<const char*>(&raw), 4);
                    return true;
                }
                if (is_unsigned)
                {
                    set_integer(out, static_cast<std::int64_t>(raw));
                }
                else
                {
                    set_integer(out, static_cast<std::int64_t>(static_cast<std::int32_t>(raw)));
                }
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::longlong))
            {
                std::uint64_t raw = 0;
                if (!take_u64_le(data, size, raw))
                {
                    error = "truncated MySQL longlong value";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(reinterpret_cast<const char*>(&raw), 8);
                    return true;
                }
                if (is_unsigned)
                {
                    set_unsigned(out, raw);
                }
                else
                {
                    set_integer(out, static_cast<std::int64_t>(raw));
                }
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::float_type))
            {
                std::uint32_t raw = 0;
                if (!take_u32_le(data, size, raw))
                {
                    error = "truncated MySQL float value";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(reinterpret_cast<const char*>(&raw), 4);
                    return true;
                }
                float value = 0.0f;
                std::memcpy(&value, &raw, sizeof(value));
                out.kind = DecodedValue::Kind::number;
                out.number = static_cast<double>(value);
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::double_type))
            {
                std::uint64_t raw = 0;
                if (!take_u64_le(data, size, raw))
                {
                    error = "truncated MySQL double value";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(reinterpret_cast<const char*>(&raw), 8);
                    return true;
                }
                double value = 0.0;
                std::memcpy(&value, &raw, sizeof(value));
                out.kind = DecodedValue::Kind::number;
                out.number = value;
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::decimal) || type == static_cast<std::uint8_t>(Type::newdecimal))
            {
                std::string raw;
                if (!read_lenenc_string(data, size, raw, error))
                {
                    return false;
                }
                if (decode)
                {
                    out.kind = DecodedValue::Kind::text;
                    out.text = std::move(raw);
                }
                else
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text = std::move(raw);
                }
                return true;
            }
            if (is_date_type(type) || is_datetime_type(type))
            {
                const char* start = data;
                std::size_t start_size = size;
                std::uint8_t length = 0;
                if (!take_u8(data, size, length))
                {
                    error = "truncated MySQL date value";
                    return false;
                }
                if (length != 0 && length != 4 && length != 7 && length != 11)
                {
                    error = "invalid MySQL date length";
                    return false;
                }
                std::uint16_t year = 0;
                std::uint8_t month = 0;
                std::uint8_t day = 0;
                std::uint8_t hour = 0;
                std::uint8_t minute = 0;
                std::uint8_t second = 0;
                std::uint32_t microsecond = 0;
                if (length >= 4)
                {
                    if (!take_u16_le(data, size, year) || !take_u8(data, size, month) || !take_u8(data, size, day))
                    {
                        error = "truncated MySQL date payload";
                        return false;
                    }
                }
                if (length >= 7)
                {
                    if (!take_u8(data, size, hour) || !take_u8(data, size, minute) || !take_u8(data, size, second))
                    {
                        error = "truncated MySQL datetime payload";
                        return false;
                    }
                }
                if (length == 11 && !take_u32_le(data, size, microsecond))
                {
                    error = "truncated MySQL datetime microseconds";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(start, start_size - size);
                    return true;
                }
                out.kind = DecodedValue::Kind::text;
                if (length == 0)
                {
                    out.text = is_date_type(type) ? "0000-00-00" : "0000-00-00 00:00:00";
                }
                else
                {
                    const bool has_time = length >= 7;
                    out.text = format_date_parts(year, month, day, has_time, hour, minute, second, length == 11, microsecond);
                }
                return true;
            }
            if (is_time_type(type))
            {
                const char* start = data;
                std::size_t start_size = size;
                std::uint8_t length = 0;
                if (!take_u8(data, size, length))
                {
                    error = "truncated MySQL time value";
                    return false;
                }
                if (length != 0 && length != 8 && length != 12)
                {
                    error = "invalid MySQL time length";
                    return false;
                }
                bool negative = false;
                std::uint32_t days = 0;
                std::uint8_t hour = 0;
                std::uint8_t minute = 0;
                std::uint8_t second = 0;
                std::uint32_t microsecond = 0;
                if (length >= 8)
                {
                    std::uint8_t sign = 0;
                    if (!take_u8(data, size, sign) || !take_u32_le(data, size, days) || !take_u8(data, size, hour) || !take_u8(data, size, minute)
                        || !take_u8(data, size, second))
                    {
                        error = "truncated MySQL time payload";
                        return false;
                    }
                    negative = sign != 0;
                }
                if (length == 12 && !take_u32_le(data, size, microsecond))
                {
                    error = "truncated MySQL time microseconds";
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text.assign(start, start_size - size);
                    return true;
                }
                out.kind = DecodedValue::Kind::text;
                if (length == 0)
                {
                    out.text = "00:00:00";
                }
                else
                {
                    out.text = format_time_parts(negative, days, hour, minute, second, length == 12, microsecond);
                }
                return true;
            }
            if (type == static_cast<std::uint8_t>(Type::bit))
            {
                std::string raw;
                if (!read_lenenc_string(data, size, raw, error))
                {
                    return false;
                }
                out.kind = DecodedValue::Kind::bytes;
                out.text = std::move(raw);
                return true;
            }
            if (is_blob_type(type) || is_string_type(type))
            {
                std::string raw;
                if (!read_lenenc_string(data, size, raw, error))
                {
                    return false;
                }
                if (!decode)
                {
                    out.kind = DecodedValue::Kind::bytes;
                    out.text = std::move(raw);
                    return true;
                }
                out.kind = is_binary ? DecodedValue::Kind::bytes : DecodedValue::Kind::text;
                out.text = std::move(raw);
                return true;
            }
            error = "unsupported MySQL binary type";
            return false;
        }
    } // namespace

    PacketReader::PacketReader(std::size_t max_payload_bytes)
        : max_payload_bytes_(max_payload_bytes)
    {
    }

    void PacketReader::set_max_payload_bytes(std::size_t max_payload_bytes)
    {
        max_payload_bytes_ = max_payload_bytes;
    }

    void PacketReader::reset(std::uint8_t expected_sequence)
    {
        expected_sequence_ = expected_sequence;
        reassembling_ = false;
        has_partial_ = false;
        partial_.clear();
    }

    void PacketReader::clear()
    {
        reassembling_ = false;
        has_partial_ = false;
        partial_.clear();
    }

    PacketReader::Status PacketReader::next(const char*& data, std::size_t& size, Packet& out, std::string& error)
    {
        error.clear();
        while (true)
        {
            if (size < 4)
            {
                return Status::need_more;
            }
            const auto* bytes = reinterpret_cast<const unsigned char*>(data);
            const std::size_t payload_length = read_u24_le(bytes);
            const std::uint8_t sequence = bytes[3];
            if (sequence != expected_sequence_)
            {
                error = "MySQL packet sequence mismatch";
                clear();
                return Status::error;
            }
            if (size < 4 + payload_length)
            {
                return Status::need_more;
            }
            expected_sequence_ = static_cast<std::uint8_t>(sequence + 1);
            if (payload_length > max_payload_bytes_)
            {
                error = "MySQL packet exceeds max_packet_bytes";
                clear();
                return Status::error;
            }
            if (has_partial_ && partial_.size() + payload_length > max_payload_bytes_)
            {
                error = "MySQL reassembled packet exceeds max_packet_bytes";
                clear();
                return Status::error;
            }
            const char* payload = data + 4;
            data += 4 + payload_length;
            size -= 4 + payload_length;
            if (payload_length == k_max_packet_payload)
            {
                reassembling_ = true;
                has_partial_ = true;
                partial_.append(payload, payload_length);
                continue;
            }
            if (reassembling_ || has_partial_)
            {
                partial_.append(payload, payload_length);
                out.sequence = sequence;
                out.payload = std::move(partial_);
                partial_.clear();
                reassembling_ = false;
                has_partial_ = false;
                if (out.payload.size() > max_payload_bytes_)
                {
                    error = "MySQL reassembled packet exceeds max_packet_bytes";
                    return Status::error;
                }
                return Status::packet;
            }
            out.sequence = sequence;
            out.payload.assign(payload, payload_length);
            return Status::packet;
        }
    }

    std::uint8_t append_packet(std::string& out, std::uint8_t sequence, const std::string& payload)
    {
        std::size_t offset = 0;
        const std::size_t total = payload.size();
        while (true)
        {
            const std::size_t remaining = total - offset;
            if (remaining >= k_max_packet_payload)
            {
                const std::uint32_t length = static_cast<std::uint32_t>(k_max_packet_payload);
                out.push_back(static_cast<char>(length & 0xFF));
                out.push_back(static_cast<char>((length >> 8) & 0xFF));
                out.push_back(static_cast<char>((length >> 16) & 0xFF));
                out.push_back(static_cast<char>(sequence));
                out.append(payload.data() + offset, k_max_packet_payload);
                offset += k_max_packet_payload;
                sequence = static_cast<std::uint8_t>(sequence + 1);
                if (offset == total)
                {
                    out.push_back(0);
                    out.push_back(0);
                    out.push_back(0);
                    out.push_back(static_cast<char>(sequence));
                    sequence = static_cast<std::uint8_t>(sequence + 1);
                    return sequence;
                }
                continue;
            }
            const std::uint32_t length = static_cast<std::uint32_t>(remaining);
            out.push_back(static_cast<char>(length & 0xFF));
            out.push_back(static_cast<char>((length >> 8) & 0xFF));
            out.push_back(static_cast<char>((length >> 16) & 0xFF));
            out.push_back(static_cast<char>(sequence));
            if (remaining > 0)
            {
                out.append(payload.data() + offset, remaining);
            }
            sequence = static_cast<std::uint8_t>(sequence + 1);
            return sequence;
        }
    }

    void append_u16(std::string& out, std::uint16_t value)
    {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
    }

    void append_u24(std::string& out, std::uint32_t value)
    {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
        out.push_back(static_cast<char>((value >> 16) & 0xFF));
    }

    void append_u32(std::string& out, std::uint32_t value)
    {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
        out.push_back(static_cast<char>((value >> 16) & 0xFF));
        out.push_back(static_cast<char>((value >> 24) & 0xFF));
    }

    void append_lenenc_int(std::string& out, std::uint64_t value)
    {
        if (value < 0xFB)
        {
            out.push_back(static_cast<char>(value));
        }
        else if (value <= 0xFFFF)
        {
            out.push_back(static_cast<char>(0xFC));
            append_u16(out, static_cast<std::uint16_t>(value));
        }
        else if (value <= 0xFFFFFF)
        {
            out.push_back(static_cast<char>(0xFD));
            append_u24(out, static_cast<std::uint32_t>(value));
        }
        else
        {
            out.push_back(static_cast<char>(0xFE));
            for (int i = 0; i < 8; ++i)
            {
                out.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
            }
        }
    }

    void append_lenenc_string(std::string& out, const std::string& value)
    {
        append_lenenc_int(out, value.size());
        out.append(value);
    }

    void append_cstring(std::string& out, const std::string& value)
    {
        out.append(value);
        out.push_back('\0');
    }

    bool read_lenenc_int(const char*& data, std::size_t& size, std::uint64_t& value, std::string& error)
    {
        std::uint8_t first = 0;
        if (!take_u8(data, size, first))
        {
            error = "truncated MySQL length-encoded integer";
            return false;
        }
        if (first < 0xFB)
        {
            value = first;
            return true;
        }
        if (first == 0xFB)
        {
            error = "NULL length-encoded integer";
            return false;
        }
        if (first == 0xFC)
        {
            std::uint16_t short_value = 0;
            if (!take_u16_le(data, size, short_value))
            {
                error = "truncated MySQL length-encoded integer";
                return false;
            }
            value = short_value;
            return true;
        }
        if (first == 0xFD)
        {
            std::uint32_t medium_value = 0;
            if (!take_u24_le(data, size, medium_value))
            {
                error = "truncated MySQL length-encoded integer";
                return false;
            }
            value = medium_value;
            return true;
        }
        if (first == 0xFE)
        {
            if (!take_u64_le(data, size, value))
            {
                error = "truncated MySQL length-encoded integer";
                return false;
            }
            return true;
        }
        error = "invalid MySQL length-encoded integer marker";
        return false;
    }

    bool read_lenenc_string(const char*& data, std::size_t& size, std::string& value, std::string& error)
    {
        std::uint64_t length = 0;
        if (!read_lenenc_int(data, size, length, error))
        {
            return false;
        }
        if (length > size)
        {
            error = "truncated MySQL length-encoded string";
            return false;
        }
        value.assign(data, static_cast<std::size_t>(length));
        data += length;
        size -= static_cast<std::size_t>(length);
        return true;
    }

    bool read_cstring(const char*& data, std::size_t& size, std::string& value, std::string& error)
    {
        const char* nul = static_cast<const char*>(std::memchr(data, '\0', size));
        if (nul == nullptr)
        {
            error = "unterminated MySQL string";
            return false;
        }
        value.assign(data, static_cast<std::size_t>(nul - data));
        const std::size_t consumed = static_cast<std::size_t>(nul - data) + 1;
        data += consumed;
        size -= consumed;
        return true;
    }

    bool parse_handshake(const std::string& payload, Handshake& out, std::string& error)
    {
        out = Handshake{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t protocol_version = 0;
        if (!take_u8(data, size, protocol_version) || protocol_version != 10)
        {
            error = "unsupported MySQL handshake version";
            return false;
        }
        if (!read_cstring(data, size, out.server_version, error))
        {
            return false;
        }
        if (!take_u32_le(data, size, out.connection_id))
        {
            error = "truncated MySQL handshake connection id";
            return false;
        }
        if (size < 8 + 1 + 2)
        {
            error = "truncated MySQL handshake";
            return false;
        }
        out.auth_plugin_data.assign(data, 8);
        data += 8;
        size -= 8;
        ++data;
        --size;
        std::uint16_t capability_low = 0;
        if (!take_u16_le(data, size, capability_low))
        {
            error = "truncated MySQL handshake capabilities";
            return false;
        }
        if (size == 0)
        {
            out.capabilities = capability_low;
            return true;
        }
        if (size < 1 + 2 + 2 + 1 + 10)
        {
            error = "truncated MySQL handshake";
            return false;
        }
        if (!take_u8(data, size, out.charset))
        {
            error = "truncated MySQL handshake charset";
            return false;
        }
        if (!take_u16_le(data, size, out.status_flags))
        {
            error = "truncated MySQL handshake status";
            return false;
        }
        std::uint16_t capability_high = 0;
        if (!take_u16_le(data, size, capability_high))
        {
            error = "truncated MySQL handshake capabilities";
            return false;
        }
        out.capabilities = static_cast<std::uint32_t>(capability_low) | (static_cast<std::uint32_t>(capability_high) << 16);
        std::uint8_t auth_data_length = 0;
        if (!take_u8(data, size, auth_data_length))
        {
            error = "truncated MySQL handshake auth length";
            return false;
        }
        data += 10;
        size -= 10;
        std::size_t part2_length = 13;
        if (auth_data_length > 8)
        {
            part2_length = std::max<std::size_t>(13, static_cast<std::size_t>(auth_data_length) - 8);
        }
        const std::size_t take = std::min(part2_length, size);
        out.auth_plugin_data.append(data, take);
        data += take;
        size -= take;
        if (auth_data_length > 8 && out.auth_plugin_data.size() > static_cast<std::size_t>(auth_data_length) - 1)
        {
            out.auth_plugin_data.resize(static_cast<std::size_t>(auth_data_length) - 1);
        }
        while (!out.auth_plugin_data.empty() && out.auth_plugin_data.back() == '\0')
        {
            out.auth_plugin_data.pop_back();
        }
        if ((out.capabilities & k_client_plugin_auth) != 0 && size > 0)
        {
            if (!read_cstring(data, size, out.auth_plugin_name, error))
            {
                return false;
            }
        }
        return true;
    }

    std::string build_ssl_request(std::uint32_t capabilities, std::uint32_t max_packet, std::uint8_t charset)
    {
        std::string out;
        out.reserve(32);
        append_u32(out, capabilities);
        append_u32(out, max_packet);
        out.push_back(static_cast<char>(charset));
        out.append(23, '\0');
        return out;
    }

    std::string build_handshake_response(
        std::uint32_t capabilities, std::uint32_t max_packet, std::uint8_t charset, const std::string& username, const std::string& auth_response,
        const std::string& database, const std::string& auth_plugin)
    {
        std::string out;
        out.reserve(64 + username.size() + auth_response.size() + database.size() + auth_plugin.size());
        append_u32(out, capabilities);
        append_u32(out, max_packet);
        out.push_back(static_cast<char>(charset));
        out.append(23, '\0');
        append_cstring(out, username);
        if ((capabilities & k_client_plugin_auth_lenenc) != 0)
        {
            append_lenenc_string(out, auth_response);
        }
        else
        {
            if (auth_response.size() > 255)
            {
                return {};
            }
            out.push_back(static_cast<char>(auth_response.size()));
            out.append(auth_response);
        }
        if ((capabilities & k_client_connect_with_db) != 0)
        {
            append_cstring(out, database);
        }
        if ((capabilities & k_client_plugin_auth) != 0)
        {
            append_cstring(out, auth_plugin);
        }
        return out;
    }

    std::string build_query(const std::string& sql)
    {
        std::string out;
        out.reserve(sql.size() + 1);
        out.push_back(static_cast<char>(0x03));
        out.append(sql);
        return out;
    }

    std::string build_stmt_prepare(const std::string& sql)
    {
        std::string out;
        out.reserve(sql.size() + 1);
        out.push_back(static_cast<char>(0x16));
        out.append(sql);
        return out;
    }

    std::string build_stmt_execute(std::uint32_t statement_id, const std::string& encoded_params)
    {
        std::string out;
        out.reserve(encoded_params.size() + 10);
        out.push_back(static_cast<char>(0x17));
        append_u32(out, statement_id);
        out.push_back('\0');
        append_u32(out, 1);
        out.append(encoded_params);
        return out;
    }

    std::string build_stmt_close(std::uint32_t statement_id)
    {
        std::string out;
        out.push_back(static_cast<char>(0x19));
        append_u32(out, statement_id);
        return out;
    }

    std::string build_quit()
    {
        return std::string(1, static_cast<char>(0x01));
    }

    bool parse_error_packet(const std::string& payload, ErrorPacket& out, std::string& error)
    {
        out = ErrorPacket{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t header = 0;
        if (!take_u8(data, size, header) || header != 0xFF)
        {
            error = "not a MySQL error packet";
            return false;
        }
        if (!take_u16_le(data, size, out.error_number))
        {
            error = "truncated MySQL error packet";
            return false;
        }
        if (size >= 6 && data[0] == '#')
        {
            out.sqlstate.assign(data + 1, 5);
            data += 6;
            size -= 6;
        }
        out.message.assign(data, size);
        return true;
    }

    bool parse_ok_packet(const std::string& payload, OkPacket& out, std::string& error)
    {
        out = OkPacket{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t header = 0;
        if (!take_u8(data, size, header))
        {
            error = "empty MySQL OK packet";
            return false;
        }
        if (header != 0x00 && !(header == 0xFE && payload.size() >= 7))
        {
            error = "not a MySQL OK packet";
            return false;
        }
        if (!read_lenenc_int(data, size, out.affected_rows, error))
        {
            return false;
        }
        if (!read_lenenc_int(data, size, out.last_insert_id, error))
        {
            return false;
        }
        if (size >= 2)
        {
            if (!take_u16_le(data, size, out.status_flags))
            {
                error = "truncated MySQL OK status";
                return false;
            }
        }
        if (size >= 2)
        {
            if (!take_u16_le(data, size, out.warnings))
            {
                error = "truncated MySQL OK warnings";
                return false;
            }
        }
        if (size > 0)
        {
            out.info.assign(data, size);
        }
        return true;
    }

    bool is_eof_packet(const std::string& payload)
    {
        return payload.size() < 9 && !payload.empty() && static_cast<unsigned char>(payload[0]) == 0xFE;
    }

    bool parse_eof_packet(const std::string& payload, EofPacket& out, std::string& error)
    {
        out = EofPacket{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t header = 0;
        if (!take_u8(data, size, header) || header != 0xFE)
        {
            error = "not a MySQL EOF packet";
            return false;
        }
        if (!take_u16_le(data, size, out.warnings))
        {
            error = "truncated MySQL EOF packet warnings";
            return false;
        }
        if (!take_u16_le(data, size, out.status_flags))
        {
            error = "truncated MySQL EOF packet status";
            return false;
        }
        return true;
    }

    bool Column::unsigned_flag() const
    {
        return (flags & k_flag_unsigned) != 0;
    }

    bool Column::binary_flag() const
    {
        return (flags & k_flag_binary) != 0;
    }

    bool Column::blob_flag() const
    {
        return (flags & k_flag_blob) != 0;
    }

    bool parse_column_definition(const std::string& payload, Column& out, std::string& error)
    {
        out = Column{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        if (!read_lenenc_string(data, size, out.catalog, error) || !read_lenenc_string(data, size, out.schema, error)
            || !read_lenenc_string(data, size, out.table, error) || !read_lenenc_string(data, size, out.org_table, error)
            || !read_lenenc_string(data, size, out.name, error) || !read_lenenc_string(data, size, out.org_name, error))
        {
            return false;
        }
        std::uint8_t fixed_length = 0;
        if (!take_u8(data, size, fixed_length) || fixed_length != 0x0C)
        {
            error = "invalid MySQL column definition fixed length";
            return false;
        }
        if (!take_u16_le(data, size, out.charset))
        {
            error = "truncated MySQL column definition charset";
            return false;
        }
        if (!take_u32_le(data, size, out.column_length))
        {
            error = "truncated MySQL column definition length";
            return false;
        }
        if (!take_u8(data, size, out.type_code))
        {
            error = "truncated MySQL column definition type";
            return false;
        }
        if (!take_u16_le(data, size, out.flags))
        {
            error = "truncated MySQL column definition flags";
            return false;
        }
        if (!take_u8(data, size, out.decimals))
        {
            error = "truncated MySQL column definition decimals";
            return false;
        }
        if (size >= 2)
        {
            data += 2;
            size -= 2;
        }
        return true;
    }

    bool parse_prepare_response(const std::string& payload, PrepareResponse& out, std::string& error)
    {
        out = PrepareResponse{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t header = 0;
        if (!take_u8(data, size, header) || header != 0x00)
        {
            error = "not a MySQL prepare response";
            return false;
        }
        if (!take_u32_le(data, size, out.statement_id))
        {
            error = "truncated MySQL prepare statement id";
            return false;
        }
        if (!take_u16_le(data, size, out.column_count))
        {
            error = "truncated MySQL prepare column count";
            return false;
        }
        if (!take_u16_le(data, size, out.param_count))
        {
            error = "truncated MySQL prepare parameter count";
            return false;
        }
        if (!take_u8(data, size, header))
        {
            error = "truncated MySQL prepare reserved byte";
            return false;
        }
        if (size >= 2)
        {
            if (!take_u16_le(data, size, out.warnings))
            {
                error = "truncated MySQL prepare warnings";
                return false;
            }
        }
        return true;
    }

    bool decode_text_row(
        const std::string& payload, const std::vector<Column>& columns, bool decode, std::vector<DecodedValue>& out, std::string& error)
    {
        error.clear();
        out.clear();
        out.reserve(columns.size());
        const char* data = payload.data();
        std::size_t size = payload.size();
        for (const Column& column : columns)
        {
            if (size < 1)
            {
                error = "truncated MySQL text row";
                return false;
            }
            DecodedValue value;
            if (static_cast<unsigned char>(data[0]) == 0xFB)
            {
                ++data;
                --size;
                value.kind = DecodedValue::Kind::null_value;
                out.push_back(std::move(value));
                continue;
            }
            std::string raw;
            if (!read_lenenc_string(data, size, raw, error))
            {
                return false;
            }
            if (!decode)
            {
                value.kind = DecodedValue::Kind::text;
                value.text = std::move(raw);
                out.push_back(std::move(value));
                continue;
            }
            const std::uint8_t type = column.type_code;
            const bool is_unsigned = column.unsigned_flag();
            const bool is_binary = column.binary_flag() || column.blob_flag();
            if (is_integer_type_for_text(type))
            {
                if (is_unsigned || type == static_cast<std::uint8_t>(Type::year))
                {
                    std::uint64_t parsed = 0;
                    if (!parse_unsigned_u64(raw, parsed))
                    {
                        error = "invalid MySQL unsigned integer value";
                        return false;
                    }
                    set_unsigned(value, parsed);
                }
                else
                {
                    std::int64_t parsed = 0;
                    if (!parse_signed_i64(raw, parsed))
                    {
                        error = "invalid MySQL integer value";
                        return false;
                    }
                    set_integer(value, parsed);
                }
            }
            else if (type == static_cast<std::uint8_t>(Type::float_type) || type == static_cast<std::uint8_t>(Type::double_type))
            {
                double parsed = 0.0;
                if (!parse_double_text(raw, parsed))
                {
                    error = "invalid MySQL floating point value";
                    return false;
                }
                value.kind = DecodedValue::Kind::number;
                value.number = parsed;
            }
            else if (type == static_cast<std::uint8_t>(Type::decimal) || type == static_cast<std::uint8_t>(Type::newdecimal))
            {
                value.kind = DecodedValue::Kind::text;
                value.text = std::move(raw);
            }
            else if (type == static_cast<std::uint8_t>(Type::bit))
            {
                value.kind = DecodedValue::Kind::bytes;
                value.text = std::move(raw);
            }
            else if (is_blob_type(type) || is_string_type(type))
            {
                value.kind = is_binary ? DecodedValue::Kind::bytes : DecodedValue::Kind::text;
                value.text = std::move(raw);
            }
            else
            {
                value.kind = DecodedValue::Kind::text;
                value.text = std::move(raw);
            }
            out.push_back(std::move(value));
        }
        if (size != 0)
        {
            error = "trailing bytes in MySQL text row";
            return false;
        }
        return true;
    }

    bool decode_binary_row(
        const std::string& payload, const std::vector<Column>& columns, bool decode, std::vector<DecodedValue>& out, std::string& error)
    {
        error.clear();
        out.clear();
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t header = 0;
        if (!take_u8(data, size, header) || header != 0x00)
        {
            error = "not a MySQL binary row";
            return false;
        }
        const std::size_t bitmap_length = (columns.size() + 7 + 2) / 8;
        if (size < bitmap_length)
        {
            error = "truncated MySQL binary row bitmap";
            return false;
        }
        const char* bitmap = data;
        data += bitmap_length;
        size -= bitmap_length;
        out.reserve(columns.size());
        for (std::size_t i = 0; i < columns.size(); ++i)
        {
            const std::size_t bit_index = i + 2;
            const bool is_null = (static_cast<unsigned char>(bitmap[bit_index / 8]) & (1u << (bit_index % 8))) != 0;
            DecodedValue value;
            if (is_null)
            {
                value.kind = DecodedValue::Kind::null_value;
                out.push_back(std::move(value));
                continue;
            }
            if (!decode_binary_value(columns[i], data, size, decode, value, error))
            {
                return false;
            }
            out.push_back(std::move(value));
        }
        if (size != 0)
        {
            error = "trailing bytes in MySQL binary row";
            return false;
        }
        return true;
    }

    std::vector<std::string> encode_execute_params(const std::vector<Param>& params)
    {
        std::vector<std::string> chunks;
        if (params.empty())
        {
            return chunks;
        }
        chunks.reserve(params.size() + 1);
        std::string bitmap((params.size() + 7) / 8, '\0');
        for (std::size_t i = 0; i < params.size(); ++i)
        {
            if (params[i].kind == Param::Kind::null_value)
            {
                bitmap[i / 8] = static_cast<char>(static_cast<unsigned char>(bitmap[i / 8]) | (1u << (i % 8)));
            }
        }
        chunks.push_back(std::move(bitmap));
        for (const Param& param : params)
        {
            std::string encoded;
            std::uint8_t type_code = 0;
            switch (param.kind)
            {
                case Param::Kind::null_value:
                    type_code = static_cast<std::uint8_t>(Type::null_type);
                    break;
                case Param::Kind::boolean:
                    type_code = static_cast<std::uint8_t>(Type::tiny);
                    encoded.push_back(param.boolean ? '\x01' : '\x00');
                    break;
                case Param::Kind::integer:
                {
                    type_code = static_cast<std::uint8_t>(Type::longlong);
                    const std::uint64_t raw = static_cast<std::uint64_t>(param.integer);
                    for (int i = 0; i < 8; ++i)
                    {
                        encoded.push_back(static_cast<char>((raw >> (i * 8)) & 0xFF));
                    }
                    break;
                }
                case Param::Kind::number:
                {
                    type_code = static_cast<std::uint8_t>(Type::double_type);
                    std::uint64_t raw = 0;
                    std::memcpy(&raw, &param.number, sizeof(raw));
                    for (int i = 0; i < 8; ++i)
                    {
                        encoded.push_back(static_cast<char>((raw >> (i * 8)) & 0xFF));
                    }
                    break;
                }
                case Param::Kind::text:
                    type_code = static_cast<std::uint8_t>(Type::var_string);
                    append_lenenc_string(encoded, param.text);
                    break;
                case Param::Kind::bytes:
                    type_code = static_cast<std::uint8_t>(Type::blob);
                    append_lenenc_string(encoded, param.text);
                    break;
            }
            std::string chunk;
            chunk.push_back(static_cast<char>(type_code));
            chunk.push_back('\0');
            chunk.append(encoded);
            chunks.push_back(std::move(chunk));
        }
        return chunks;
    }

    std::string encode_execute_params_blob(const std::vector<Param>& params)
    {
        const std::vector<std::string> chunks = encode_execute_params(params);
        if (chunks.empty())
        {
            return {};
        }
        std::string out;
        out += chunks[0];
        out.push_back('\x01');
        for (std::size_t i = 1; i < chunks.size(); ++i)
        {
            out += chunks[i];
        }
        return out;
    }

    bool parse_auth_switch(const std::string& payload, AuthSwitch& out, std::string& error)
    {
        out = AuthSwitch{};
        const char* data = payload.data();
        std::size_t size = payload.size();
        std::uint8_t header = 0;
        if (!take_u8(data, size, header) || header != 0xFE)
        {
            error = "not a MySQL auth switch packet";
            return false;
        }
        if (!read_cstring(data, size, out.plugin, error))
        {
            return false;
        }
        out.data.assign(data, size);
        if (!out.data.empty() && out.data.back() == '\0')
        {
            out.data.pop_back();
        }
        return true;
    }

    std::string scramble_native_password(const std::string& password, const std::string& nonce)
    {
        const auto* password_bytes = reinterpret_cast<const unsigned char*>(password.data());
        const auto* nonce_bytes = reinterpret_cast<const unsigned char*>(nonce.data());
        const auto stage1 = sql_crypto::sha1(password_bytes, password.size());
        const auto stage2 = sql_crypto::sha1(stage1.data(), stage1.size());
        std::vector<unsigned char> combined;
        combined.reserve(nonce.size() + stage2.size());
        combined.insert(combined.end(), nonce_bytes, nonce_bytes + nonce.size());
        combined.insert(combined.end(), stage2.begin(), stage2.end());
        const auto stage3 = sql_crypto::sha1(combined.data(), combined.size());
        std::string out(20, '\0');
        for (std::size_t i = 0; i < 20; ++i)
        {
            out[i] = static_cast<char>(stage1[i] ^ stage3[i]);
        }
        return out;
    }

    std::string scramble_caching_sha2(const std::string& password, const std::string& nonce)
    {
        const auto* password_bytes = reinterpret_cast<const unsigned char*>(password.data());
        const auto* nonce_bytes = reinterpret_cast<const unsigned char*>(nonce.data());
        const auto stage1 = sql_crypto::sha256(password_bytes, password.size());
        const auto stage2 = sql_crypto::sha256(stage1.data(), stage1.size());
        std::vector<unsigned char> combined;
        combined.reserve(stage2.size() + nonce.size());
        combined.insert(combined.end(), stage2.begin(), stage2.end());
        combined.insert(combined.end(), nonce_bytes, nonce_bytes + nonce.size());
        const auto stage3 = sql_crypto::sha256(combined.data(), combined.size());
        std::string out(32, '\0');
        for (std::size_t i = 0; i < 32; ++i)
        {
            out[i] = static_cast<char>(stage1[i] ^ stage3[i]);
        }
        return out;
    }

    const char* type_name(std::uint8_t type_code)
    {
        switch (type_code)
        {
            case static_cast<std::uint8_t>(Type::decimal):
                return "decimal";
            case static_cast<std::uint8_t>(Type::tiny):
                return "tiny";
            case static_cast<std::uint8_t>(Type::short_type):
                return "short";
            case static_cast<std::uint8_t>(Type::long_type):
                return "long";
            case static_cast<std::uint8_t>(Type::float_type):
                return "float";
            case static_cast<std::uint8_t>(Type::double_type):
                return "double";
            case static_cast<std::uint8_t>(Type::null_type):
                return "null";
            case static_cast<std::uint8_t>(Type::timestamp):
                return "timestamp";
            case static_cast<std::uint8_t>(Type::longlong):
                return "longlong";
            case static_cast<std::uint8_t>(Type::int24):
                return "int24";
            case static_cast<std::uint8_t>(Type::date):
                return "date";
            case static_cast<std::uint8_t>(Type::time):
                return "time";
            case static_cast<std::uint8_t>(Type::datetime):
                return "datetime";
            case static_cast<std::uint8_t>(Type::year):
                return "year";
            case static_cast<std::uint8_t>(Type::newdate):
                return "newdate";
            case static_cast<std::uint8_t>(Type::varchar):
                return "varchar";
            case static_cast<std::uint8_t>(Type::bit):
                return "bit";
            case static_cast<std::uint8_t>(Type::timestamp2):
                return "timestamp2";
            case static_cast<std::uint8_t>(Type::datetime2):
                return "datetime2";
            case static_cast<std::uint8_t>(Type::time2):
                return "time2";
            case static_cast<std::uint8_t>(Type::json):
                return "json";
            case static_cast<std::uint8_t>(Type::newdecimal):
                return "newdecimal";
            case static_cast<std::uint8_t>(Type::enum_type):
                return "enum";
            case static_cast<std::uint8_t>(Type::set_type):
                return "set";
            case static_cast<std::uint8_t>(Type::tiny_blob):
                return "tiny_blob";
            case static_cast<std::uint8_t>(Type::medium_blob):
                return "medium_blob";
            case static_cast<std::uint8_t>(Type::long_blob):
                return "long_blob";
            case static_cast<std::uint8_t>(Type::blob):
                return "blob";
            case static_cast<std::uint8_t>(Type::var_string):
                return "var_string";
            case static_cast<std::uint8_t>(Type::string_type):
                return "string";
            case static_cast<std::uint8_t>(Type::geometry):
                return "geometry";
            default:
                return "unknown";
        }
    }
} // namespace selenite::sql_mysql_protocol
