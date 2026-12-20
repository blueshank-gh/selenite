#include "selenite_buffer.hpp"
#include "selenite_lua_util.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <vector>

namespace selenite
{
    namespace
    {
        constexpr const char* k_buffer_metatable = "selenite.buffer";
        constexpr std::size_t k_max_buffer_bytes = 256 * 1024 * 1024;

        struct BufferData
        {
            std::vector<std::uint8_t> bytes;
            std::size_t cursor = 0;
            bool little = true;
        };

        struct BufferBox
        {
            BufferData data;
        };

        int fail(lua_State* L, const char* code, const std::string& message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, code);
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "buffer");
            lua_setfield(L, -2, "module");
            return 2;
        }

        BufferData* check_buffer(lua_State* L, int index)
        {
            BufferBox* box = static_cast<BufferBox*>(luaL_checkudata(L, index, k_buffer_metatable));
            return &box->data;
        }

        std::uint64_t check_uint64(lua_State* L, int index)
        {
            long long value = 0;
            if (lua_util::lua_to_int64(L, index, value))
            {
                return static_cast<std::uint64_t>(value);
            }
            const double number = static_cast<double>(luaL_checknumber(L, index));
            if (!std::isfinite(number) || number != std::floor(number) || number < 0.0 || number > 18446744073709551615.0)
            {
                luaL_argerror(L, index, "integer out of range");
                return 0;
            }
            return static_cast<std::uint64_t>(number);
        }

        std::int64_t check_int64(lua_State* L, int index)
        {
            long long value = 0;
            if (lua_util::lua_to_int64(L, index, value))
            {
                return static_cast<std::int64_t>(value);
            }
            const double number = static_cast<double>(luaL_checknumber(L, index));
            if (!std::isfinite(number) || number != std::floor(number) || number < -9223372036854775808.0 || number > 9223372036854775807.0)
            {
                luaL_argerror(L, index, "integer out of range");
                return 0;
            }
            return static_cast<std::int64_t>(number);
        }

        void push_uint32(lua_State* L, std::uint32_t value)
        {
            if (static_cast<std::uint64_t>(value) <= static_cast<std::uint64_t>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
        }

        void push_int64(lua_State* L, std::int64_t value)
        {
            if (value >= static_cast<std::int64_t>(std::numeric_limits<lua_Integer>::min())
                && value <= static_cast<std::int64_t>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
        }

        void push_uint64(lua_State* L, std::uint64_t value)
        {
            if (value <= static_cast<std::uint64_t>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
        }

        bool option_endian(lua_State* L, int index, bool& little, std::string& error)
        {
            if (index > lua_gettop(L) || lua_isnoneornil(L, index))
            {
                return true;
            }
            if (!lua_istable(L, index))
            {
                error = "options must be a table";
                return false;
            }

            lua_getfield(L, index, "endian");
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            if (lua_type(L, -1) != LUA_TSTRING)
            {
                lua_pop(L, 1);
                error = "endian must be a string";
                return false;
            }

            std::size_t length = 0;
            const char* value = lua_tolstring(L, -1, &length);
            std::string endian(value != nullptr ? value : "", length);
            lua_pop(L, 1);

            if (endian == "le")
            {
                little = true;
                return true;
            }
            if (endian == "be")
            {
                little = false;
                return true;
            }
            error = "endian must be 'le' or 'be'";
            return false;
        }

        template<typename T> void append_integer(std::vector<std::uint8_t>& bytes, T value, bool little)
        {
            std::uint64_t raw = static_cast<std::uint64_t>(value);
            const std::size_t width = sizeof(T);
            for (std::size_t i = 0; i < width; ++i)
            {
                const std::size_t shift = little ? i * 8 : (width - 1 - i) * 8;
                bytes.push_back(static_cast<std::uint8_t>((raw >> shift) & 0xff));
            }
        }

        bool read_integer(BufferData& buffer, std::size_t width, bool little, std::uint64_t& out)
        {
            if (width > buffer.bytes.size() || buffer.cursor > buffer.bytes.size() - width)
            {
                return false;
            }
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < width; ++i)
            {
                const std::size_t shift = little ? i * 8 : (width - 1 - i) * 8;
                value |= static_cast<std::uint64_t>(buffer.bytes[buffer.cursor + i]) << shift;
            }
            buffer.cursor += width;
            out = value;
            return true;
        }

        template<typename Float, typename Bits> void append_float(std::vector<std::uint8_t>& bytes, Float value, bool little)
        {
            Bits raw = 0;
            std::memcpy(&raw, &value, sizeof(raw));
            append_integer<Bits>(bytes, raw, little);
        }

        template<typename Float, typename Bits> bool read_float(BufferData& buffer, bool little, Float& out)
        {
            std::uint64_t raw = 0;
            if (!read_integer(buffer, sizeof(Bits), little, raw))
            {
                return false;
            }
            Bits bits = static_cast<Bits>(raw);
            std::memcpy(&out, &bits, sizeof(out));
            return true;
        }

        std::string base64_encode(const std::vector<std::uint8_t>& bytes)
        {
            static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            out.reserve(((bytes.size() + 2) / 3) * 4);

            std::size_t i = 0;
            while (i + 3 <= bytes.size())
            {
                const std::uint32_t chunk = (static_cast<std::uint32_t>(bytes[i]) << 16) | (static_cast<std::uint32_t>(bytes[i + 1]) << 8)
                    | static_cast<std::uint32_t>(bytes[i + 2]);
                out.push_back(table[(chunk >> 18) & 0x3f]);
                out.push_back(table[(chunk >> 12) & 0x3f]);
                out.push_back(table[(chunk >> 6) & 0x3f]);
                out.push_back(table[chunk & 0x3f]);
                i += 3;
            }

            const std::size_t remaining = bytes.size() - i;
            if (remaining == 1)
            {
                const std::uint32_t chunk = static_cast<std::uint32_t>(bytes[i]) << 16;
                out.push_back(table[(chunk >> 18) & 0x3f]);
                out.push_back(table[(chunk >> 12) & 0x3f]);
                out.push_back('=');
                out.push_back('=');
            }
            else if (remaining == 2)
            {
                const std::uint32_t chunk = (static_cast<std::uint32_t>(bytes[i]) << 16) | (static_cast<std::uint32_t>(bytes[i + 1]) << 8);
                out.push_back(table[(chunk >> 18) & 0x3f]);
                out.push_back(table[(chunk >> 12) & 0x3f]);
                out.push_back(table[(chunk >> 6) & 0x3f]);
                out.push_back('=');
            }
            return out;
        }

        int buffer_gc(lua_State* L)
        {
            BufferBox* box = static_cast<BufferBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~BufferBox();
            }
            return 0;
        }

        int buffer_write_u8(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            long long value = lua_util::check_lua_int64(L, 2);
            buffer->bytes.push_back(static_cast<std::uint8_t>(value));
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_i8(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            long long value = lua_util::check_lua_int64(L, 2);
            buffer->bytes.push_back(static_cast<std::uint8_t>(static_cast<std::int8_t>(value)));
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_u16(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            long long value = lua_util::check_lua_int64(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_integer<std::uint16_t>(buffer->bytes, static_cast<std::uint16_t>(value), little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_i16(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            long long value = lua_util::check_lua_int64(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_integer<std::int16_t>(buffer->bytes, static_cast<std::int16_t>(value), little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_u32(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::uint64_t value = check_uint64(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_integer<std::uint32_t>(buffer->bytes, static_cast<std::uint32_t>(value), little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_i32(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            long long value = lua_util::check_lua_int64(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_integer<std::int32_t>(buffer->bytes, static_cast<std::int32_t>(value), little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_u64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::uint64_t value = check_uint64(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_integer<std::uint64_t>(buffer->bytes, value, little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_i64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::int64_t value = check_int64(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_integer<std::int64_t>(buffer->bytes, value, little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_f32(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            lua_Number value = luaL_checknumber(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_float<float, std::uint32_t>(buffer->bytes, static_cast<float>(value), little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_f64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            lua_Number value = luaL_checknumber(L, 2);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 3, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            append_float<double, std::uint64_t>(buffer->bytes, static_cast<double>(value), little);
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_string(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::size_t length = 0;
            const char* value = luaL_checklstring(L, 2, &length);
            if (length > k_max_buffer_bytes || buffer->bytes.size() > k_max_buffer_bytes - length)
            {
                return fail(L, "range_error", "buffer exceeds the maximum size");
            }
            try
            {
                buffer->bytes.insert(buffer->bytes.end(), value, value + length);
            }
            catch (const std::exception&)
            {
                return fail(L, "out_of_memory", "could not grow the buffer");
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int buffer_write_bytes(lua_State* L)
        {
            return buffer_write_string(L);
        }

        int buffer_read_u8(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            if (buffer->cursor >= buffer->bytes.size())
            {
                return fail(L, "underflow", "not enough bytes");
            }
            lua_pushinteger(L, static_cast<lua_Integer>(buffer->bytes[buffer->cursor++]));
            return 1;
        }

        int buffer_read_i8(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            if (buffer->cursor >= buffer->bytes.size())
            {
                return fail(L, "underflow", "not enough bytes");
            }
            const std::uint8_t raw = buffer->bytes[buffer->cursor++];
            lua_pushinteger(L, static_cast<lua_Integer>(static_cast<std::int8_t>(raw)));
            return 1;
        }

        int buffer_read_u16(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::uint64_t raw = 0;
            if (!read_integer(*buffer, 2, little, raw))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            lua_pushinteger(L, static_cast<lua_Integer>(raw));
            return 1;
        }

        int buffer_read_i16(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::uint64_t raw = 0;
            if (!read_integer(*buffer, 2, little, raw))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            lua_pushinteger(L, static_cast<lua_Integer>(static_cast<std::int16_t>(raw)));
            return 1;
        }

        int buffer_read_u32(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::uint64_t raw = 0;
            if (!read_integer(*buffer, 4, little, raw))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            push_uint32(L, static_cast<std::uint32_t>(raw));
            return 1;
        }

        int buffer_read_i32(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::uint64_t raw = 0;
            if (!read_integer(*buffer, 4, little, raw))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            lua_pushinteger(L, static_cast<lua_Integer>(static_cast<std::int32_t>(raw)));
            return 1;
        }

        int buffer_read_u64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::uint64_t raw = 0;
            if (!read_integer(*buffer, 8, little, raw))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            push_uint64(L, raw);
            return 1;
        }

        int buffer_read_i64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::uint64_t raw = 0;
            if (!read_integer(*buffer, 8, little, raw))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            push_int64(L, static_cast<std::int64_t>(raw));
            return 1;
        }

        int buffer_read_f32(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            float value = 0.0f;
            if (!read_float<float, std::uint32_t>(*buffer, little, value))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            lua_pushnumber(L, static_cast<lua_Number>(value));
            return 1;
        }

        int buffer_read_f64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            bool little = buffer->little;
            std::string error;
            if (!option_endian(L, 2, little, error))
            {
                return fail(L, "invalid_argument", error);
            }
            double value = 0.0;
            if (!read_float<double, std::uint64_t>(*buffer, little, value))
            {
                return fail(L, "underflow", "not enough bytes");
            }
            lua_pushnumber(L, static_cast<lua_Number>(value));
            return 1;
        }

        int buffer_read_string(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::int64_t requested = check_int64(L, 2);
            if (requested < 0)
            {
                return fail(L, "invalid_argument", "length must be non-negative");
            }
            if (buffer->cursor > buffer->bytes.size() || static_cast<std::uint64_t>(requested) > buffer->bytes.size() - buffer->cursor)
            {
                return fail(L, "underflow", "not enough bytes");
            }
            const std::size_t length = static_cast<std::size_t>(requested);
            lua_pushlstring(L, reinterpret_cast<const char*>(buffer->bytes.data() + buffer->cursor), length);
            buffer->cursor += length;
            return 1;
        }

        int buffer_read_bytes(lua_State* L)
        {
            return buffer_read_string(L);
        }

        int buffer_seek(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::int64_t offset = check_int64(L, 2);
            const char* whence = "cur";
            if (!lua_isnoneornil(L, 3))
            {
                whence = luaL_checkstring(L, 3);
            }

            long long base = 0;
            if (std::strcmp(whence, "set") == 0)
            {
                base = 0;
            }
            else if (std::strcmp(whence, "cur") == 0)
            {
                if (buffer->cursor > static_cast<std::size_t>(std::numeric_limits<long long>::max()))
                {
                    return fail(L, "range_error", "cursor is too large");
                }
                base = static_cast<long long>(buffer->cursor);
            }
            else if (std::strcmp(whence, "end") == 0)
            {
                if (buffer->bytes.size() > static_cast<std::size_t>(std::numeric_limits<long long>::max()))
                {
                    return fail(L, "range_error", "buffer is too large");
                }
                base = static_cast<long long>(buffer->bytes.size());
            }
            else
            {
                return fail(L, "invalid_argument", "whence must be 'set', 'cur', or 'end'");
            }

            if (offset > 0 && base > std::numeric_limits<long long>::max() - offset)
            {
                return fail(L, "range_error", "seek target is too large");
            }
            if (offset < 0 && (offset == std::numeric_limits<long long>::min() || -offset > base))
            {
                return fail(L, "invalid_argument", "seek target is negative");
            }

            const long long target = base + offset;
            if (target < 0)
            {
                return fail(L, "invalid_argument", "seek target is negative");
            }
            if (static_cast<std::uint64_t>(target) > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            {
                return fail(L, "range_error", "seek target is too large");
            }
            buffer->cursor = static_cast<std::size_t>(target);
            push_int64(L, static_cast<std::int64_t>(target));
            return 1;
        }

        int buffer_tell(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            push_int64(L, static_cast<std::int64_t>(buffer->cursor));
            return 1;
        }

        int buffer_len(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            push_int64(L, static_cast<std::int64_t>(buffer->bytes.size()));
            return 1;
        }

        int buffer_remaining(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            const std::size_t remaining = buffer->cursor >= buffer->bytes.size() ? 0 : buffer->bytes.size() - buffer->cursor;
            push_int64(L, static_cast<std::int64_t>(remaining));
            return 1;
        }

        int buffer_sub(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            const std::int64_t size = static_cast<std::int64_t>(buffer->bytes.size());
            std::int64_t first = check_int64(L, 2);
            std::int64_t last = lua_isnoneornil(L, 3) ? -1 : check_int64(L, 3);

            if (first < 0)
            {
                first = first < -size ? 1 : size + first + 1;
            }
            if (last < 0)
            {
                last = last < -size ? 0 : size + last + 1;
            }
            if (first < 1)
            {
                first = 1;
            }
            if (last > size)
            {
                last = size;
            }
            if (first > last || first > size)
            {
                lua_pushstring(L, "");
                return 1;
            }

            const std::size_t start = static_cast<std::size_t>(first - 1);
            const std::size_t length = static_cast<std::size_t>(last - first + 1);
            lua_pushlstring(L, reinterpret_cast<const char*>(buffer->bytes.data() + start), length);
            return 1;
        }

        int buffer_hex(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            static const char digits[] = "0123456789abcdef";
            std::string out;
            try
            {
                out.reserve(buffer->bytes.size() * 2);
            }
            catch (const std::exception&)
            {
                return fail(L, "out_of_memory", "could not allocate hex output");
            }
            for (std::uint8_t byte : buffer->bytes)
            {
                out.push_back(digits[byte >> 4]);
                out.push_back(digits[byte & 0x0f]);
            }
            lua_pushlstring(L, out.data(), out.size());
            return 1;
        }

        int buffer_base64(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            std::string out;
            try
            {
                out = base64_encode(buffer->bytes);
            }
            catch (const std::exception&)
            {
                return fail(L, "out_of_memory", "could not allocate base64 output");
            }
            lua_pushlstring(L, out.data(), out.size());
            return 1;
        }

        int buffer_tostring(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            lua_pushlstring(L, reinterpret_cast<const char*>(buffer->bytes.data()), buffer->bytes.size());
            return 1;
        }

        int buffer_index(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);

            if (lua_type(L, 2) == LUA_TNUMBER)
            {
                lua_Number key = lua_tonumber(L, 2);
                if (key != std::floor(key))
                {
                    lua_pushnil(L);
                    return 1;
                }
                if (key < 1.0 || key > static_cast<lua_Number>(buffer->bytes.size()))
                {
                    return fail(L, "range_error", "index out of range");
                }
                lua_pushinteger(L, static_cast<lua_Integer>(buffer->bytes[static_cast<std::size_t>(key) - 1]));
                return 1;
            }

            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "write_u8") == 0)
                    fn = &buffer_write_u8;
                else if (std::strcmp(key, "write_i8") == 0)
                    fn = &buffer_write_i8;
                else if (std::strcmp(key, "write_u16") == 0)
                    fn = &buffer_write_u16;
                else if (std::strcmp(key, "write_i16") == 0)
                    fn = &buffer_write_i16;
                else if (std::strcmp(key, "write_u32") == 0)
                    fn = &buffer_write_u32;
                else if (std::strcmp(key, "write_i32") == 0)
                    fn = &buffer_write_i32;
                else if (std::strcmp(key, "write_u64") == 0)
                    fn = &buffer_write_u64;
                else if (std::strcmp(key, "write_i64") == 0)
                    fn = &buffer_write_i64;
                else if (std::strcmp(key, "write_f32") == 0)
                    fn = &buffer_write_f32;
                else if (std::strcmp(key, "write_f64") == 0)
                    fn = &buffer_write_f64;
                else if (std::strcmp(key, "write_string") == 0)
                    fn = &buffer_write_string;
                else if (std::strcmp(key, "write_bytes") == 0)
                    fn = &buffer_write_bytes;
                else if (std::strcmp(key, "read_u8") == 0)
                    fn = &buffer_read_u8;
                else if (std::strcmp(key, "read_i8") == 0)
                    fn = &buffer_read_i8;
                else if (std::strcmp(key, "read_u16") == 0)
                    fn = &buffer_read_u16;
                else if (std::strcmp(key, "read_i16") == 0)
                    fn = &buffer_read_i16;
                else if (std::strcmp(key, "read_u32") == 0)
                    fn = &buffer_read_u32;
                else if (std::strcmp(key, "read_i32") == 0)
                    fn = &buffer_read_i32;
                else if (std::strcmp(key, "read_u64") == 0)
                    fn = &buffer_read_u64;
                else if (std::strcmp(key, "read_i64") == 0)
                    fn = &buffer_read_i64;
                else if (std::strcmp(key, "read_f32") == 0)
                    fn = &buffer_read_f32;
                else if (std::strcmp(key, "read_f64") == 0)
                    fn = &buffer_read_f64;
                else if (std::strcmp(key, "read_string") == 0)
                    fn = &buffer_read_string;
                else if (std::strcmp(key, "read_bytes") == 0)
                    fn = &buffer_read_bytes;
                else if (std::strcmp(key, "seek") == 0)
                    fn = &buffer_seek;
                else if (std::strcmp(key, "tell") == 0)
                    fn = &buffer_tell;
                else if (std::strcmp(key, "len") == 0)
                    fn = &buffer_len;
                else if (std::strcmp(key, "remaining") == 0)
                    fn = &buffer_remaining;
                else if (std::strcmp(key, "sub") == 0)
                    fn = &buffer_sub;
                else if (std::strcmp(key, "hex") == 0)
                    fn = &buffer_hex;
                else if (std::strcmp(key, "base64") == 0)
                    fn = &buffer_base64;
                else if (std::strcmp(key, "tostring") == 0)
                    fn = &buffer_tostring;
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

        int buffer_newindex(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);

            if (lua_type(L, 2) != LUA_TNUMBER)
            {
                luaL_error(L, "buffer index must be a number");
                return 0;
            }
            const lua_Number key = lua_tonumber(L, 2);
            if (key != std::floor(key) || key < 1.0)
            {
                luaL_error(L, "buffer index must be a positive integer");
                return 0;
            }
            if (key > static_cast<lua_Number>(k_max_buffer_bytes))
            {
                luaL_error(L, "buffer index is too large");
                return 0;
            }

            if (lua_type(L, 3) != LUA_TNUMBER)
            {
                luaL_error(L, "buffer value must be a number");
                return 0;
            }
            const lua_Number value = lua_tonumber(L, 3);
            if (value != std::floor(value) || value < 0.0 || value > 255.0)
            {
                luaL_error(L, "buffer value must be an integer from 0 to 255");
                return 0;
            }

            const std::size_t index = static_cast<std::size_t>(key);
            if (index > k_max_buffer_bytes)
            {
                luaL_error(L, "buffer index exceeds the maximum size");
                return 0;
            }
            if (index > buffer->bytes.size())
            {
                try
                {
                    buffer->bytes.resize(index);
                }
                catch (const std::exception&)
                {
                    luaL_error(L, "out of memory");
                    return 0;
                }
            }
            buffer->bytes[index - 1] = static_cast<std::uint8_t>(value);
            return 0;
        }

        int buffer_length_meta(lua_State* L)
        {
            BufferData* buffer = check_buffer(L, 1);
            push_int64(L, static_cast<std::int64_t>(buffer->bytes.size()));
            return 1;
        }
    } // namespace

    void buffer_setup_metatable(lua_State* L)
    {
        if (luaL_newmetatable(L, k_buffer_metatable) != 0)
        {
            lua_pushcclosure(L, &buffer_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &buffer_newindex, 0);
            lua_setfield(L, -2, "__newindex");
            lua_pushcclosure(L, &buffer_length_meta, 0);
            lua_setfield(L, -2, "__len");
            lua_pushcclosure(L, &buffer_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int buffer_new(lua_State* L)
    {
        std::size_t capacity = 0;
        bool little = true;
        int options_index = 1;

        if (lua_istable(L, 1))
        {
            options_index = 1;
        }
        else if (lua_isnoneornil(L, 1))
        {
            options_index = 2;
        }
        else if (lua_type(L, 1) == LUA_TNUMBER)
        {
            std::int64_t requested = check_int64(L, 1);
            if (requested < 0)
            {
                requested = 0;
            }
            if (static_cast<std::uint64_t>(requested) > k_max_buffer_bytes)
            {
                return fail(L, "range_error", "capacity exceeds the maximum buffer size");
            }
            capacity = static_cast<std::size_t>(requested);
            options_index = 2;
        }
        else
        {
            return fail(L, "invalid_argument", "capacity must be a number");
        }

        std::string error;
        if (!option_endian(L, options_index, little, error))
        {
            return fail(L, "invalid_argument", error);
        }

        void* memory = lua_util::new_userdata_box<BufferBox>(L, &lua_util::simple_box_luau_dtor<BufferBox>);
        BufferBox* box = new (memory) BufferBox();
        box->data.little = little;
        if (capacity > 0)
        {
            try
            {
                box->data.bytes.reserve(capacity);
            }
            catch (const std::exception&)
            {
                return fail(L, "out_of_memory", "could not reserve capacity");
            }
        }

        lua_getfield(L, LUA_REGISTRYINDEX, k_buffer_metatable);
        lua_setmetatable(L, -2);
        return 1;
    }
} // namespace selenite
