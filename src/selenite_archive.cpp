#include "selenite_archive.hpp"

#include "selenite_hash_internal.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
    #include <zlib.h>
#endif

namespace selenite
{
    namespace
    {
        struct Error
        {
            std::string code;
            std::string message;

            bool ok() const
            {
                return code.empty();
            }
        };

        constexpr long long k_default_max_output = 256LL * 1024 * 1024;
        constexpr long long k_max_output_limit = 1024LL * 1024 * 1024;
        constexpr std::uint64_t k_tar_max_size = 077777777777ULL;

        struct ArchiveEntry
        {
            std::string name;
            std::string data;
            std::uint32_t mode = 0644;
            double mtime = 0.0;
            bool directory = false;
        };

        struct WriteOptions
        {
            bool zip = false;
            std::string compression = "auto";
            int level = 6;
        };

        int archive_fail(lua_State* L, const std::string& code, const std::string& message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 3);
            lua_pushlstring(L, code.data(), code.size());
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "archive");
            lua_setfield(L, -2, "module");
            return 2;
        }

        std::size_t table_length(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54) || defined(DYN_SOL_USE_LUA55)
            return static_cast<std::size_t>(lua_rawlen(L, index));
#else
            return static_cast<std::size_t>(lua_objlen(L, index));
#endif
        }

        bool validate_entry_name(const std::string& name, Error& error)
        {
            error = {};
            if (name.empty())
            {
                error = Error{ "invalid_argument", "entry name must be non-empty" };
                return false;
            }
            if (name.find('\0') != std::string::npos)
            {
                error = Error{ "invalid_argument", "entry name contains a null byte" };
                return false;
            }
            if (name[0] == '/' || name[0] == '\\')
            {
                error = Error{ "invalid_argument", "entry name must be relative" };
                return false;
            }
            if (name.find('\\') != std::string::npos || name.find(':') != std::string::npos)
            {
                error = Error{ "invalid_argument", "entry name must use '/' without drive or backslash characters" };
                return false;
            }
            std::string view = name;
            if (!view.empty() && view.back() == '/')
            {
                view.pop_back();
            }
            if (view.empty())
            {
                error = Error{ "invalid_argument", "entry name must contain a path segment" };
                return false;
            }
            std::size_t start = 0;
            while (start <= view.size())
            {
                const std::size_t slash = view.find('/', start);
                const std::size_t end = slash == std::string::npos ? view.size() : slash;
                const std::string segment = view.substr(start, end - start);
                if (segment.empty() || segment == "." || segment == "..")
                {
                    error = Error{ "invalid_argument", "entry name contains an invalid path segment" };
                    return false;
                }
                if (slash == std::string::npos)
                {
                    break;
                }
                start = slash + 1;
            }
            return true;
        }

        void civil_from_days(long long days, int& year, unsigned& month, unsigned& day)
        {
            days += 719468;
            const long long era = (days >= 0 ? days : days - 146096) / 146097;
            const unsigned doe = static_cast<unsigned>(days - era * 146097);
            const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
            const long long y = static_cast<long long>(yoe) + era * 400;
            const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
            const unsigned mp = (5 * doy + 2) / 153;
            const unsigned d = doy - (153 * mp + 2) / 5 + 1;
            const unsigned m = mp < 10 ? mp + 3 : mp - 9;
            year = static_cast<int>(y + (m <= 2 ? 1 : 0));
            month = m;
            day = d;
        }

        long long days_from_civil(int year, unsigned month, unsigned day)
        {
            const long long y = static_cast<long long>(year) - (month <= 2 ? 1 : 0);
            const long long era = (y >= 0 ? y : y - 399) / 400;
            const unsigned yoe = static_cast<unsigned>(y - era * 400);
            const unsigned m = month > 2 ? month - 3 : month + 9;
            const unsigned doy = (153 * m + 2) / 5 + day - 1;
            const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
            return era * 146097 + static_cast<long long>(doe) - 719468;
        }

        void unix_to_dos(double mtime, std::uint16_t& dos_time, std::uint16_t& dos_date)
        {
            if (!(mtime > 0.0))
            {
                dos_time = 0;
                dos_date = 0x0021;
                return;
            }
            long long seconds = static_cast<long long>(std::floor(mtime));
            long long days = seconds / 86400;
            long long remainder = seconds % 86400;
            if (remainder < 0)
            {
                remainder += 86400;
                --days;
            }
            int year = 1980;
            unsigned month = 1;
            unsigned day = 1;
            civil_from_days(days, year, month, day);
            if (year < 1980)
            {
                dos_time = 0;
                dos_date = 0x0021;
                return;
            }
            if (year > 2107)
            {
                year = 2107;
                month = 12;
                day = 31;
                remainder = 86399;
            }
            const unsigned hour = static_cast<unsigned>(remainder / 3600);
            remainder %= 3600;
            const unsigned minute = static_cast<unsigned>(remainder / 60);
            const unsigned second = static_cast<unsigned>(remainder % 60);
            dos_date = static_cast<std::uint16_t>(((year - 1980) << 9) | (month << 5) | day);
            dos_time = static_cast<std::uint16_t>((hour << 11) | (minute << 5) | (second / 2));
        }

        double dos_to_unix(std::uint16_t dos_time, std::uint16_t dos_date)
        {
            const int year = ((dos_date >> 9) & 0x7F) + 1980;
            const unsigned month = (dos_date >> 5) & 0x0F;
            const unsigned day = dos_date & 0x1F;
            const unsigned hour = (dos_time >> 11) & 0x1F;
            const unsigned minute = (dos_time >> 5) & 0x3F;
            const unsigned second = static_cast<unsigned>(dos_time & 0x1F) * 2;
            if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59)
            {
                return 0.0;
            }
            const long long days = days_from_civil(year, month, day);
            return static_cast<double>(days * 86400 + hour * 3600 + minute * 60 + second);
        }

        void append_u16(std::string& out, std::uint16_t value)
        {
            out.push_back(static_cast<char>(value & 0xFF));
            out.push_back(static_cast<char>((value >> 8) & 0xFF));
        }

        void append_u32(std::string& out, std::uint32_t value)
        {
            out.push_back(static_cast<char>(value & 0xFF));
            out.push_back(static_cast<char>((value >> 8) & 0xFF));
            out.push_back(static_cast<char>((value >> 16) & 0xFF));
            out.push_back(static_cast<char>((value >> 24) & 0xFF));
        }

        bool read_u16(const std::string& data, std::size_t offset, std::uint16_t& value)
        {
            if (offset > data.size() || data.size() - offset < 2)
            {
                return false;
            }
            value = static_cast<std::uint16_t>(static_cast<unsigned char>(data[offset]) | (static_cast<unsigned char>(data[offset + 1]) << 8));
            return true;
        }

        bool read_u32(const std::string& data, std::size_t offset, std::uint32_t& value)
        {
            if (offset > data.size() || data.size() - offset < 4)
            {
                return false;
            }
            value = static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset]))
                | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 1])) << 8)
                | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 2])) << 16)
                | (static_cast<std::uint32_t>(static_cast<unsigned char>(data[offset + 3])) << 24);
            return true;
        }

        bool read_string(const std::string& data, std::size_t offset, std::size_t length, std::string& out)
        {
            if (offset > data.size() || data.size() - offset < length)
            {
                return false;
            }
            out.assign(data, offset, length);
            return true;
        }

        std::uint32_t crc32_data(const std::string& data)
        {
            return hash_detail::crc32_bytes(reinterpret_cast<const unsigned char*>(data.data()), data.size(), 0);
        }

        void set_octal(char* field, std::size_t width, std::uint64_t value)
        {
            if (width == 0)
            {
                return;
            }
            field[width - 1] = '\0';
            for (std::size_t i = width - 1; i > 0; --i)
            {
                field[i - 1] = static_cast<char>('0' + (value & 7u));
                value >>= 3;
            }
        }

        bool parse_octal(const char* field, std::size_t width, std::uint64_t& out)
        {
            std::size_t index = 0;
            while (index < width && (field[index] == ' ' || field[index] == '\0'))
            {
                ++index;
            }
            std::uint64_t value = 0;
            bool saw_digit = false;
            while (index < width && field[index] != '\0' && field[index] != ' ')
            {
                if (field[index] < '0' || field[index] > '7')
                {
                    return false;
                }
                if (value > (std::numeric_limits<std::uint64_t>::max() >> 3))
                {
                    return false;
                }
                value = (value << 3) + static_cast<std::uint64_t>(field[index] - '0');
                saw_digit = true;
                ++index;
            }
            if (!saw_digit)
            {
                out = 0;
                return true;
            }
            out = value;
            return true;
        }

#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
        Error raw_deflate(const std::string& input, int level, std::string& out)
        {
            out.clear();
            z_stream stream{};
            int result = deflateInit2(&stream, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
            if (result != Z_OK)
            {
                return Error{ result == Z_MEM_ERROR ? "out_of_memory" : "internal", "could not initialize deflate" };
            }
            std::string output;
            char buffer[65536];
            std::size_t offset = 0;
            for (;;)
            {
                if (stream.avail_in == 0 && offset < input.size())
                {
                    const std::size_t chunk = std::min<std::size_t>(input.size() - offset, 0x40000000u);
                    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
                    stream.avail_in = static_cast<uInt>(chunk);
                    offset += chunk;
                }
                const bool finishing = offset >= input.size() && stream.avail_in == 0;
                stream.next_out = reinterpret_cast<Bytef*>(buffer);
                stream.avail_out = static_cast<uInt>(sizeof(buffer));
                result = deflate(&stream, finishing ? Z_FINISH : Z_NO_FLUSH);
                const std::size_t produced = sizeof(buffer) - stream.avail_out;
                if (produced > 0)
                {
                    output.append(buffer, produced);
                }
                if (result == Z_STREAM_END)
                {
                    break;
                }
                if (result != Z_OK)
                {
                    deflateEnd(&stream);
                    return Error{ "internal", "deflate failed" };
                }
            }
            deflateEnd(&stream);
            out = std::move(output);
            return {};
        }

        Error raw_inflate(const std::string& input, std::size_t max_output, std::string& out)
        {
            out.clear();
            if (input.empty())
            {
                return Error{ "data_error", "compressed zip entry is empty" };
            }
            z_stream stream{};
            int result = inflateInit2(&stream, -15);
            if (result != Z_OK)
            {
                return Error{ result == Z_MEM_ERROR ? "out_of_memory" : "internal", "could not initialize inflate" };
            }
            std::string output;
            char buffer[65536];
            std::size_t offset = 0;
            for (;;)
            {
                if (stream.avail_in == 0 && offset < input.size())
                {
                    const std::size_t chunk = std::min<std::size_t>(input.size() - offset, 0x40000000u);
                    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
                    stream.avail_in = static_cast<uInt>(chunk);
                    offset += chunk;
                }
                stream.next_out = reinterpret_cast<Bytef*>(buffer);
                stream.avail_out = static_cast<uInt>(sizeof(buffer));
                result = inflate(&stream, Z_NO_FLUSH);
                const std::size_t produced = sizeof(buffer) - stream.avail_out;
                if (produced > 0)
                {
                    if (output.size() + produced > max_output)
                    {
                        inflateEnd(&stream);
                        return Error{ "too_large", "decompressed zip entry exceeds max_output_bytes" };
                    }
                    output.append(buffer, produced);
                }
                if (result == Z_STREAM_END)
                {
                    const bool trailing = stream.avail_in > 0 || offset < input.size();
                    inflateEnd(&stream);
                    if (trailing)
                    {
                        return Error{ "data_error", "trailing data after zip entry" };
                    }
                    out = std::move(output);
                    return {};
                }
                if (result != Z_OK)
                {
                    inflateEnd(&stream);
                    return Error{ "data_error", "invalid deflate data in zip entry" };
                }
                if (produced == 0 && stream.avail_in == 0 && offset >= input.size())
                {
                    inflateEnd(&stream);
                    return Error{ "data_error", "truncated deflate data in zip entry" };
                }
            }
        }
#endif

        Error tar_write(const std::vector<ArchiveEntry>& entries, std::string& out)
        {
            out.clear();
            std::string output;
            for (const ArchiveEntry& entry : entries)
            {
                std::string full_name = entry.name;
                bool directory = entry.directory;
                if (directory && (full_name.empty() || full_name.back() != '/'))
                {
                    full_name.push_back('/');
                }
                Error error;
                if (!validate_entry_name(full_name, error))
                {
                    return error;
                }
                const std::uint64_t size = directory ? 0 : static_cast<std::uint64_t>(entry.data.size());
                if (size > k_tar_max_size)
                {
                    return Error{ "too_large", "tar entry exceeds 8 GiB" };
                }
                std::string name_field;
                std::string prefix_field;
                if (full_name.size() <= 100)
                {
                    name_field = full_name;
                }
                else
                {
                    bool split = false;
                    for (std::size_t slash = full_name.size(); slash-- > 0;)
                    {
                        if (full_name[slash] != '/')
                        {
                            continue;
                        }
                        const std::size_t prefix_length = slash;
                        const std::size_t name_length = full_name.size() - slash - 1;
                        if (prefix_length > 0 && prefix_length <= 155 && name_length > 0 && name_length <= 100)
                        {
                            prefix_field = full_name.substr(0, slash);
                            name_field = full_name.substr(slash + 1);
                            split = true;
                            break;
                        }
                    }
                    if (!split)
                    {
                        return Error{ "name_too_long", "tar entry name exceeds ustar limits" };
                    }
                }
                char header[512] = {};
                std::memcpy(header, name_field.data(), name_field.size());
                set_octal(header + 100, 8, entry.mode & 07777u);
                set_octal(header + 108, 8, 0);
                set_octal(header + 116, 8, 0);
                set_octal(header + 124, 12, size);
                const std::uint64_t mtime = entry.mtime > 0.0 ? static_cast<std::uint64_t>(entry.mtime) : 0;
                set_octal(header + 136, 12, mtime);
                std::fill(header + 148, header + 156, ' ');
                header[156] = directory ? '5' : '0';
                std::memcpy(header + 257, "ustar", 5);
                header[262] = '\0';
                std::memcpy(header + 263, "00", 2);
                if (!prefix_field.empty())
                {
                    std::memcpy(header + 345, prefix_field.data(), prefix_field.size());
                }
                std::uint32_t checksum = 0;
                for (unsigned char byte : header)
                {
                    checksum += byte;
                }
                for (int i = 5; i >= 0; --i)
                {
                    header[148 + i] = static_cast<char>('0' + (checksum & 7u));
                    checksum >>= 3;
                }
                header[154] = '\0';
                header[155] = ' ';
                output.append(header, sizeof(header));
                if (!directory)
                {
                    output.append(entry.data);
                    const std::size_t padding = (512 - (entry.data.size() % 512)) % 512;
                    output.append(padding, '\0');
                }
            }
            output.append(1024, '\0');
            out = std::move(output);
            return {};
        }

        Error tar_read(const std::string& data, long long max_output, std::vector<ArchiveEntry>& out)
        {
            out.clear();
            if (data.size() < 512)
            {
                return Error{ "data_error", "tar archive is truncated" };
            }
            std::size_t offset = 0;
            std::uint64_t total_data = 0;
            while (offset + 512 <= data.size())
            {
                const char* block = data.data() + offset;
                bool all_zero = true;
                for (std::size_t i = 0; i < 512; ++i)
                {
                    if (block[i] != '\0')
                    {
                        all_zero = false;
                        break;
                    }
                }
                if (all_zero)
                {
                    break;
                }
                std::uint64_t stored_checksum = 0;
                if (!parse_octal(block + 148, 8, stored_checksum))
                {
                    return Error{ "data_error", "tar header checksum field is invalid" };
                }
                std::uint32_t computed = 0;
                for (std::size_t i = 0; i < 512; ++i)
                {
                    if (i >= 148 && i < 156)
                    {
                        computed += static_cast<unsigned char>(' ');
                    }
                    else
                    {
                        computed += static_cast<unsigned char>(block[i]);
                    }
                }
                if (computed != stored_checksum)
                {
                    return Error{ "data_error", "tar header checksum mismatch" };
                }
                auto field_string = [&](std::size_t start, std::size_t width) -> std::string {
                    std::size_t length = 0;
                    while (length < width && block[start + length] != '\0')
                    {
                        ++length;
                    }
                    return std::string(block + start, length);
                };
                const std::string name_part = field_string(0, 100);
                const std::string prefix_part = field_string(345, 155);
                std::string name = prefix_part.empty() ? name_part : prefix_part + "/" + name_part;
                std::uint64_t mode_value = 0;
                std::uint64_t size_value = 0;
                std::uint64_t mtime_value = 0;
                if (!parse_octal(block + 100, 8, mode_value) || !parse_octal(block + 124, 12, size_value)
                    || !parse_octal(block + 136, 12, mtime_value))
                {
                    return Error{ "data_error", "tar header numeric field is invalid" };
                }
                const char type = block[156];
                const bool supported = type == '0' || type == '\0' || type == '5';
                if (!supported)
                {
                    return Error{ "unsupported", "unsupported tar entry type" };
                }
                bool directory = type == '5' || (!name.empty() && name.back() == '/');
                Error error;
                if (!validate_entry_name(name, error))
                {
                    return error;
                }
                const std::size_t data_offset = offset + 512;
                if (size_value > data.size() - data_offset || size_value > k_tar_max_size)
                {
                    return Error{ "data_error", "tar entry data is truncated" };
                }
                const std::size_t padded = static_cast<std::size_t>((size_value + 511) / 512 * 512);
                if (padded > data.size() - data_offset)
                {
                    return Error{ "data_error", "tar entry padding is truncated" };
                }
                ArchiveEntry entry;
                entry.name = std::move(name);
                entry.mode = static_cast<std::uint32_t>(mode_value & 07777u);
                if (entry.mode == 0)
                {
                    entry.mode = directory ? 0755u : 0644u;
                }
                entry.mtime = static_cast<double>(mtime_value);
                entry.directory = directory;
                if (!directory)
                {
                    total_data += size_value;
                    if (total_data > static_cast<std::uint64_t>(max_output))
                    {
                        return Error{ "too_large", "archive contents exceed max_output_bytes" };
                    }
                    entry.data.assign(data, data_offset, static_cast<std::size_t>(size_value));
                }
                out.push_back(std::move(entry));
                offset = data_offset + padded;
            }
            return {};
        }

        Error zip_write(const std::vector<ArchiveEntry>& entries, const WriteOptions& options, std::string& out)
        {
            out.clear();
            if (entries.size() > 0xFFFFu)
            {
                return Error{ "too_large", "zip archive has too many entries" };
            }
#if !(defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB)
            if (options.compression == "deflate")
            {
                return Error{ "unsupported", "deflate compression requires zlib" };
            }
#endif
            std::string output;
            std::string central;

            struct CentralRecord
            {
                std::string name;
                std::uint16_t method = 0;
                std::uint16_t dos_time = 0;
                std::uint16_t dos_date = 0;
                std::uint32_t crc = 0;
                std::uint32_t compressed_size = 0;
                std::uint32_t uncompressed_size = 0;
                std::uint32_t offset = 0;
                std::uint32_t external_attrs = 0;
            };

            std::vector<CentralRecord> records;
            records.reserve(entries.size());
            for (const ArchiveEntry& entry : entries)
            {
                std::string name = entry.name;
                const bool directory = entry.directory;
                if (directory && (name.empty() || name.back() != '/'))
                {
                    name.push_back('/');
                }
                Error error;
                if (!validate_entry_name(name, error))
                {
                    return error;
                }
                if (name.size() > 0xFFFFu)
                {
                    return Error{ "name_too_long", "zip entry name is too long" };
                }
                if (output.size() > 0xFFFFFFFFu)
                {
                    return Error{ "too_large", "zip archive exceeds 4 GiB" };
                }
                std::uint16_t method = 0;
                std::string payload;
                std::uint32_t crc = 0;
                std::uint32_t uncompressed_size = 0;
                if (!directory)
                {
                    if (entry.data.size() > 0xFFFFFFFFu)
                    {
                        return Error{ "too_large", "zip entry exceeds 4 GiB" };
                    }
                    crc = crc32_data(entry.data);
                    uncompressed_size = static_cast<std::uint32_t>(entry.data.size());
                    bool use_deflate = false;
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
                    if (options.compression == "deflate")
                    {
                        use_deflate = true;
                    }
                    else if (options.compression == "auto" && !entry.data.empty())
                    {
                        std::string candidate;
                        error = raw_deflate(entry.data, options.level, candidate);
                        if (!error.ok())
                        {
                            return error;
                        }
                        if (candidate.size() < entry.data.size())
                        {
                            use_deflate = true;
                            payload = std::move(candidate);
                        }
                    }
#endif
                    if (use_deflate)
                    {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
                        if (payload.empty())
                        {
                            error = raw_deflate(entry.data, options.level, payload);
                            if (!error.ok())
                            {
                                return error;
                            }
                        }
                        if (payload.size() > 0xFFFFFFFFu)
                        {
                            return Error{ "too_large", "compressed zip entry exceeds 4 GiB" };
                        }
                        method = 8;
#endif
                    }
                    else
                    {
                        method = 0;
                        payload = entry.data;
                    }
                }
                std::uint16_t dos_time = 0;
                std::uint16_t dos_date = 0;
                unix_to_dos(entry.mtime, dos_time, dos_date);
                CentralRecord record;
                record.name = name;
                record.method = method;
                record.dos_time = dos_time;
                record.dos_date = dos_date;
                record.crc = crc;
                record.compressed_size = static_cast<std::uint32_t>(payload.size());
                record.uncompressed_size = uncompressed_size;
                record.offset = static_cast<std::uint32_t>(output.size());
                record.external_attrs = (static_cast<std::uint32_t>(entry.mode & 07777u) << 16) | (directory ? 0x10u : 0u);
                append_u32(output, 0x04034b50u);
                append_u16(output, 20);
                append_u16(output, 0x0800u);
                append_u16(output, method);
                append_u16(output, dos_time);
                append_u16(output, dos_date);
                append_u32(output, crc);
                append_u32(output, record.compressed_size);
                append_u32(output, uncompressed_size);
                append_u16(output, static_cast<std::uint16_t>(name.size()));
                append_u16(output, 0);
                output.append(name);
                output.append(payload);
                records.push_back(std::move(record));
            }
            if (output.size() > 0xFFFFFFFFu)
            {
                return Error{ "too_large", "zip archive exceeds 4 GiB" };
            }
            const std::uint32_t central_offset = static_cast<std::uint32_t>(output.size());
            for (const CentralRecord& record : records)
            {
                append_u32(central, 0x02014b50u);
                append_u16(central, 0x0314u);
                append_u16(central, 20);
                append_u16(central, 0x0800u);
                append_u16(central, record.method);
                append_u16(central, record.dos_time);
                append_u16(central, record.dos_date);
                append_u32(central, record.crc);
                append_u32(central, record.compressed_size);
                append_u32(central, record.uncompressed_size);
                append_u16(central, static_cast<std::uint16_t>(record.name.size()));
                append_u16(central, 0);
                append_u16(central, 0);
                append_u16(central, 0);
                append_u16(central, 0);
                append_u32(central, record.external_attrs);
                append_u32(central, record.offset);
                central.append(record.name);
            }
            if (central.size() > 0xFFFFFFFFu || output.size() + central.size() + 22 > 0xFFFFFFFFu)
            {
                return Error{ "too_large", "zip archive exceeds 4 GiB" };
            }
            output.append(central);
            append_u32(output, 0x06054b50u);
            append_u16(output, 0);
            append_u16(output, 0);
            append_u16(output, static_cast<std::uint16_t>(records.size()));
            append_u16(output, static_cast<std::uint16_t>(records.size()));
            append_u32(output, static_cast<std::uint32_t>(central.size()));
            append_u32(output, central_offset);
            append_u16(output, 0);
            out = std::move(output);
            return {};
        }

        Error zip_read(const std::string& data, long long max_output, std::vector<ArchiveEntry>& out)
        {
            out.clear();
            if (data.size() < 22)
            {
                return Error{ "data_error", "zip archive is truncated" };
            }
            std::size_t eocd = std::string::npos;
            const std::size_t minimum = data.size() > 22 + 65535 ? data.size() - 22 - 65535 : 0;
            for (std::size_t position = data.size() - 22 + 1; position-- > minimum;)
            {
                std::uint32_t signature = 0;
                if (!read_u32(data, position, signature) || signature != 0x06054b50u)
                {
                    continue;
                }
                std::uint16_t comment_length = 0;
                if (!read_u16(data, position + 20, comment_length))
                {
                    continue;
                }
                if (position + 22 + comment_length == data.size())
                {
                    eocd = position;
                    break;
                }
            }
            if (eocd == std::string::npos)
            {
                return Error{ "data_error", "zip end of central directory was not found" };
            }
            std::uint16_t disk = 0;
            std::uint16_t central_disk = 0;
            std::uint16_t entries_on_disk = 0;
            std::uint16_t entry_count = 0;
            std::uint32_t central_size = 0;
            std::uint32_t central_offset = 0;
            read_u16(data, eocd + 4, disk);
            read_u16(data, eocd + 6, central_disk);
            read_u16(data, eocd + 8, entries_on_disk);
            read_u16(data, eocd + 10, entry_count);
            read_u32(data, eocd + 12, central_size);
            read_u32(data, eocd + 16, central_offset);
            if (disk != 0 || central_disk != 0 || entries_on_disk != entry_count)
            {
                return Error{ "unsupported", "multi-disk zip archives are not supported" };
            }
            if (entry_count == 0xFFFFu || central_offset == 0xFFFFFFFFu || central_size == 0xFFFFFFFFu)
            {
                return Error{ "unsupported", "zip64 archives are not supported" };
            }
            const std::uint64_t central_end = static_cast<std::uint64_t>(central_offset) + central_size;
            if (central_end > eocd)
            {
                return Error{ "data_error", "zip central directory is out of bounds" };
            }
            std::size_t cursor = central_offset;
            std::uint64_t total_data = 0;
            out.reserve(entry_count);
            for (std::uint32_t i = 0; i < entry_count; ++i)
            {
                if (cursor > central_end || central_end - cursor < 46)
                {
                    return Error{ "data_error", "zip central directory is truncated" };
                }
                std::uint32_t signature = 0;
                read_u32(data, cursor, signature);
                if (signature != 0x02014b50u)
                {
                    return Error{ "data_error", "zip central directory entry is invalid" };
                }
                std::uint16_t flags = 0;
                std::uint16_t method = 0;
                std::uint16_t dos_time = 0;
                std::uint16_t dos_date = 0;
                std::uint32_t crc = 0;
                std::uint32_t compressed_size = 0;
                std::uint32_t uncompressed_size = 0;
                std::uint16_t name_length = 0;
                std::uint16_t extra_length = 0;
                std::uint16_t comment_length = 0;
                std::uint16_t start_disk = 0;
                std::uint32_t external_attrs = 0;
                std::uint32_t local_offset = 0;
                read_u16(data, cursor + 8, flags);
                read_u16(data, cursor + 10, method);
                read_u16(data, cursor + 12, dos_time);
                read_u16(data, cursor + 14, dos_date);
                read_u32(data, cursor + 16, crc);
                read_u32(data, cursor + 20, compressed_size);
                read_u32(data, cursor + 24, uncompressed_size);
                read_u16(data, cursor + 28, name_length);
                read_u16(data, cursor + 30, extra_length);
                read_u16(data, cursor + 32, comment_length);
                read_u16(data, cursor + 34, start_disk);
                read_u32(data, cursor + 38, external_attrs);
                read_u32(data, cursor + 42, local_offset);
                const std::size_t next_cursor = cursor + 46 + static_cast<std::size_t>(name_length) + extra_length + comment_length;
                if (next_cursor > central_end)
                {
                    return Error{ "data_error", "zip central directory entry is out of bounds" };
                }
                if ((flags & 1u) != 0)
                {
                    return Error{ "unsupported", "encrypted zip entries are not supported" };
                }
                if (start_disk != 0 || compressed_size == 0xFFFFFFFFu || uncompressed_size == 0xFFFFFFFFu || local_offset == 0xFFFFFFFFu)
                {
                    return Error{ "unsupported", "zip64 or multi-disk zip entries are not supported" };
                }
                std::string name;
                if (!read_string(data, cursor + 46, name_length, name))
                {
                    return Error{ "data_error", "zip entry name is out of bounds" };
                }
                Error error;
                if (!validate_entry_name(name, error))
                {
                    return error;
                }
                if (local_offset > data.size() || data.size() - local_offset < 30)
                {
                    return Error{ "data_error", "zip local header is out of bounds" };
                }
                std::uint32_t local_signature = 0;
                read_u32(data, local_offset, local_signature);
                if (local_signature != 0x04034b50u)
                {
                    return Error{ "data_error", "zip local header is invalid" };
                }
                std::uint16_t local_name_length = 0;
                std::uint16_t local_extra_length = 0;
                read_u16(data, local_offset + 26, local_name_length);
                read_u16(data, local_offset + 28, local_extra_length);
                const std::uint64_t data_offset = static_cast<std::uint64_t>(local_offset) + 30 + local_name_length + local_extra_length;
                if (data_offset > data.size() || data.size() - data_offset < compressed_size)
                {
                    return Error{ "data_error", "zip entry data is out of bounds" };
                }
                std::string payload(data, static_cast<std::size_t>(data_offset), compressed_size);
                std::string content;
                if (method == 0)
                {
                    if (compressed_size != uncompressed_size)
                    {
                        return Error{ "data_error", "stored zip entry size mismatch" };
                    }
                    content = std::move(payload);
                }
                else if (method == 8)
                {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
                    const std::uint64_t remaining = static_cast<std::uint64_t>(max_output) - total_data;
                    if (uncompressed_size > remaining)
                    {
                        return Error{ "too_large", "archive contents exceed max_output_bytes" };
                    }
                    error = raw_inflate(payload, static_cast<std::size_t>(remaining), content);
                    if (!error.ok())
                    {
                        return error;
                    }
                    if (content.size() != uncompressed_size)
                    {
                        return Error{ "data_error", "zip entry size mismatch" };
                    }
#else
                    return Error{ "unsupported", "deflate compression requires zlib" };
#endif
                }
                else
                {
                    return Error{ "unsupported", "unsupported zip compression method" };
                }
                if (crc32_data(content) != crc)
                {
                    return Error{ "data_error", "zip entry checksum mismatch" };
                }
                total_data += content.size();
                if (total_data > static_cast<std::uint64_t>(max_output))
                {
                    return Error{ "too_large", "archive contents exceed max_output_bytes" };
                }
                ArchiveEntry entry;
                entry.name = std::move(name);
                entry.directory = (!entry.name.empty() && entry.name.back() == '/') || ((external_attrs & 0x10u) != 0);
                entry.mode = (external_attrs >> 16) & 07777u;
                if (entry.mode == 0)
                {
                    entry.mode = entry.directory ? 0755u : 0644u;
                }
                entry.mtime = dos_to_unix(dos_time, dos_date);
                if (!entry.directory)
                {
                    entry.data = std::move(content);
                }
                out.push_back(std::move(entry));
                cursor = next_cursor;
            }
            return {};
        }

        bool parse_entries(lua_State* L, int index, std::vector<ArchiveEntry>& entries, std::string& message)
        {
            entries.clear();
            if (lua_type(L, index) != LUA_TTABLE)
            {
                message = "entries must be a table";
                return false;
            }
            index = lua_util::abs_index(L, index);
            const std::size_t count = table_length(L, index);
            std::unordered_set<std::string> names;
            for (std::size_t i = 1; i <= count; ++i)
            {
                lua_rawgeti(L, index, static_cast<lua_Integer>(i));
                if (lua_type(L, -1) != LUA_TTABLE)
                {
                    lua_pop(L, 1);
                    message = "each entry must be a table";
                    return false;
                }
                const int entry_index = lua_util::abs_index(L, -1);
                ArchiveEntry entry;
                lua_getfield(L, entry_index, "name");
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    message = "entry name must be a string";
                    return false;
                }
                std::size_t name_length = 0;
                const char* name_text = lua_tolstring(L, -1, &name_length);
                entry.name.assign(name_text != nullptr ? name_text : "", name_length);
                lua_pop(L, 1);
                bool directory = !entry.name.empty() && entry.name.back() == '/';
                lua_getfield(L, entry_index, "directory");
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TBOOLEAN)
                    {
                        lua_pop(L, 2);
                        message = "entry directory must be a boolean";
                        return false;
                    }
                    directory = lua_toboolean(L, -1) != 0;
                }
                lua_pop(L, 1);
                if (directory && (entry.name.empty() || entry.name.back() != '/'))
                {
                    entry.name.push_back('/');
                }
                if (!directory && !entry.name.empty() && entry.name.back() == '/')
                {
                    lua_pop(L, 1);
                    message = "file entry name must not end with '/'";
                    return false;
                }
                Error error;
                if (!validate_entry_name(entry.name, error))
                {
                    lua_pop(L, 1);
                    message = error.message;
                    return false;
                }
                if (!names.insert(entry.name).second)
                {
                    lua_pop(L, 1);
                    message = "duplicate entry name";
                    return false;
                }
                entry.directory = directory;
                lua_getfield(L, entry_index, "data");
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TSTRING)
                    {
                        lua_pop(L, 2);
                        message = "entry data must be a string";
                        return false;
                    }
                    std::size_t data_length = 0;
                    const char* data_text = lua_tolstring(L, -1, &data_length);
                    entry.data.assign(data_text != nullptr ? data_text : "", data_length);
                }
                lua_pop(L, 1);
                if (directory && !entry.data.empty())
                {
                    lua_pop(L, 1);
                    message = "directory entry data must be empty";
                    return false;
                }
                lua_getfield(L, entry_index, "mode");
                if (!lua_isnil(L, -1))
                {
                    long long mode_value = 0;
                    if (!lua_util::lua_to_int64(L, -1, mode_value) || mode_value < 0 || mode_value > 4095)
                    {
                        lua_pop(L, 2);
                        message = "entry mode must be an integer between 0 and 4095";
                        return false;
                    }
                    entry.mode = static_cast<std::uint32_t>(mode_value);
                }
                else
                {
                    entry.mode = directory ? 0755u : 0644u;
                }
                lua_pop(L, 1);
                lua_getfield(L, entry_index, "mtime");
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TNUMBER)
                    {
                        lua_pop(L, 2);
                        message = "entry mtime must be a number";
                        return false;
                    }
                    const double mtime = static_cast<double>(lua_tonumber(L, -1));
                    if (!std::isfinite(mtime) || mtime < 0.0)
                    {
                        lua_pop(L, 2);
                        message = "entry mtime must be non-negative";
                        return false;
                    }
                    entry.mtime = mtime;
                }
                lua_pop(L, 2);
                entries.push_back(std::move(entry));
            }
            return true;
        }

        void push_entries(lua_State* L, const std::vector<ArchiveEntry>& entries)
        {
            lua_createtable(L, static_cast<int>(entries.size()), 0);
            for (std::size_t i = 0; i < entries.size(); ++i)
            {
                const ArchiveEntry& entry = entries[i];
                lua_createtable(L, 0, 6);
                lua_pushlstring(L, entry.name.data(), entry.name.size());
                lua_setfield(L, -2, "name");
                lua_pushlstring(L, entry.data.data(), entry.data.size());
                lua_setfield(L, -2, "data");
                lua_util::push_lua_unsigned(L, entry.data.size());
                lua_setfield(L, -2, "size");
                lua_util::push_lua_unsigned(L, entry.mode);
                lua_setfield(L, -2, "mode");
                lua_pushnumber(L, static_cast<lua_Number>(entry.mtime));
                lua_setfield(L, -2, "mtime");
                lua_pushboolean(L, entry.directory ? 1 : 0);
                lua_setfield(L, -2, "directory");
                lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
            }
        }

        bool validate_options(lua_State* L, int index, std::string& message)
        {
            if (lua_isnoneornil(L, index) || lua_istable(L, index))
            {
                return true;
            }
            message = "options must be a table";
            return false;
        }

        int archive_write(lua_State* L, bool zip)
        {
            std::vector<ArchiveEntry> entries;
            std::string message;
            if (!parse_entries(L, 1, entries, message))
            {
                return archive_fail(L, "invalid_argument", message);
            }
            if (!validate_options(L, 2, message))
            {
                return archive_fail(L, "invalid_argument", message);
            }
            WriteOptions options;
            options.zip = zip;
            if (zip)
            {
                bool present = false;
                if (!lua_util::option_string(L, 2, "compression", options.compression, present, message))
                {
                    return archive_fail(L, "invalid_argument", message);
                }
                if (!present)
                {
                    options.compression = "auto";
                }
                if (options.compression != "auto" && options.compression != "store" && options.compression != "deflate")
                {
                    return archive_fail(L, "invalid_argument", "compression must be 'auto', 'store', or 'deflate'");
                }
#if !(defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB)
                if (options.compression == "deflate")
                {
                    return archive_fail(L, "unsupported", "deflate compression requires zlib");
                }
#endif
                long long level = 6;
                if (!lua_util::option_integer(L, 2, "level", 6, 0, 9, level, present, message))
                {
                    return archive_fail(L, "invalid_argument", message);
                }
                options.level = static_cast<int>(level);
            }
            std::string result;
            const Error error = zip ? zip_write(entries, options, result) : tar_write(entries, result);
            if (!error.ok())
            {
                return archive_fail(L, error.code, error.message);
            }
            lua_util::push_string(L, result);
            return 1;
        }

        int archive_read(lua_State* L, bool zip)
        {
            if (lua_type(L, 1) != LUA_TSTRING)
            {
                return archive_fail(L, "invalid_argument", "archive data must be a string");
            }
            std::size_t data_length = 0;
            const char* data_text = lua_tolstring(L, 1, &data_length);
            const std::string archive_data(data_text != nullptr ? data_text : "", data_length);
            std::string message;
            if (!validate_options(L, 2, message))
            {
                return archive_fail(L, "invalid_argument", message);
            }
            long long max_output = k_default_max_output;
            bool present = false;
            if (!lua_util::option_integer(L, 2, "max_output_bytes", k_default_max_output, 1, k_max_output_limit, max_output, present, message))
            {
                return archive_fail(L, "invalid_argument", message);
            }
            std::vector<ArchiveEntry> result;
            const Error error = zip ? zip_read(archive_data, max_output, result) : tar_read(archive_data, max_output, result);
            if (!error.ok())
            {
                return archive_fail(L, error.code, error.message);
            }
            push_entries(L, result);
            return 1;
        }

        int tar_write_lua(lua_State* L)
        {
            return archive_write(L, false);
        }

        int tar_read_lua(lua_State* L)
        {
            return archive_read(L, false);
        }

        int zip_write_lua(lua_State* L)
        {
            return archive_write(L, true);
        }

        int zip_read_lua(lua_State* L)
        {
            return archive_read(L, true);
        }

        void set_function(lua_State* L, const char* name, lua_CFunction function)
        {
            lua_pushcclosure(L, function, 0);
            lua_setfield(L, -2, name);
        }

        void push_format(lua_State* L, const char* name, lua_CFunction write, lua_CFunction read)
        {
            lua_createtable(L, 0, 2);
            set_function(L, "write", write);
            set_function(L, "read", read);
            lua_setfield(L, -2, name);
        }
    } // namespace

    void archive_push_module(lua_State* L)
    {
        lua_createtable(L, 0, 2);
        push_format(L, "tar", &tar_write_lua, &tar_read_lua);
        push_format(L, "zip", &zip_write_lua, &zip_read_lua);
    }
} // namespace selenite
