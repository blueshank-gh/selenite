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

        namespace
        {
            bool no_body_status(int status)
            {
                return (status >= 100 && status < 200) || status == 204 || status == 304;
            }

            bool parse_qvalue(const std::string& text, double& out)
            {
                std::string value = trim_ows(text);
                if (value.empty())
                {
                    return false;
                }
                bool seen_digit = false;
                bool seen_dot = false;
                double scaled = 0.0;
                double place = 0.1;
                for (char c : value)
                {
                    if (c == '.')
                    {
                        if (seen_dot)
                        {
                            return false;
                        }
                        seen_dot = true;
                        continue;
                    }
                    if (c < '0' || c > '9')
                    {
                        return false;
                    }
                    seen_digit = true;
                    if (!seen_dot)
                    {
                        scaled = scaled * 10.0 + static_cast<double>(c - '0');
                    }
                    else
                    {
                        scaled += static_cast<double>(c - '0') * place;
                        place *= 0.1;
                    }
                }
                if (!seen_digit || scaled < 0.0 || scaled > 1.0)
                {
                    return false;
                }
                out = scaled;
                return true;
            }

            struct AcceptEncoding
            {
                bool header_present = false;
                bool not_acceptable = false;
                bool gzip = false;
                bool deflate = false;
            };

            void collect_header_values(const HttpHeaderList& headers, const char* lower_name, std::vector<std::string>& out)
            {
                for (const auto& entry : headers)
                {
                    if (header_name_is(entry.first, lower_name))
                    {
                        out.push_back(entry.second);
                    }
                }
            }

            AcceptEncoding parse_accept_encoding(const HttpRequest& request)
            {
                AcceptEncoding result;
                std::vector<std::string> values;
                collect_header_values(request.headers, "accept-encoding", values);
                if (values.empty())
                {
                    return result;
                }
                result.header_present = true;
                std::map<std::string, double> qualities;
                for (const auto& value : values)
                {
                    std::size_t start = 0;
                    while (start <= value.size())
                    {
                        std::size_t comma = value.find(',', start);
                        std::string piece = trim_ows(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                        if (!piece.empty())
                        {
                            std::size_t semicolon = piece.find(';');
                            std::string coding = to_lower(trim_ows(piece.substr(0, semicolon)));
                            double quality = 1.0;
                            bool valid = !coding.empty();
                            if (valid && semicolon != std::string::npos)
                            {
                                std::size_t param_start = semicolon + 1;
                                while (param_start <= piece.size())
                                {
                                    std::size_t next = piece.find(';', param_start);
                                    std::string param = trim_ows(
                                        piece.substr(param_start, next == std::string::npos ? std::string::npos : next - param_start));
                                    if (!param.empty())
                                    {
                                        std::size_t equal = param.find('=');
                                        if (equal == std::string::npos)
                                        {
                                            valid = false;
                                            break;
                                        }
                                        std::string key = to_lower(trim_ows(param.substr(0, equal)));
                                        std::string val = trim_ows(param.substr(equal + 1));
                                        if (key == "q")
                                        {
                                            double parsed = 0.0;
                                            if (!parse_qvalue(val, parsed))
                                            {
                                                valid = false;
                                                break;
                                            }
                                            quality = parsed;
                                        }
                                    }
                                    if (next == std::string::npos)
                                    {
                                        break;
                                    }
                                    param_start = next + 1;
                                }
                            }
                            if (valid)
                            {
                                qualities[coding] = quality;
                            }
                        }
                        if (comma == std::string::npos)
                        {
                            break;
                        }
                        start = comma + 1;
                    }
                }
                auto lookup = [&qualities](const char* name, double fallback) -> double {
                    auto it = qualities.find(name);
                    if (it != qualities.end())
                    {
                        return it->second;
                    }
                    auto wildcard = qualities.find("*");
                    if (wildcard != qualities.end())
                    {
                        return wildcard->second;
                    }
                    return fallback;
                };
                double identity_q = lookup("identity", 1.0);
                double gzip_q = lookup("gzip", 0.0);
                double deflate_q = lookup("deflate", 0.0);
                if (gzip_q > 0.0 && (deflate_q <= 0.0 || gzip_q >= deflate_q))
                {
                    result.gzip = true;
                }
                else if (deflate_q > 0.0)
                {
                    result.deflate = true;
                }
                if (identity_q <= 0.0 && !result.gzip && !result.deflate)
                {
                    result.not_acceptable = true;
                }
                return result;
            }

            bool header_present(const HttpHeaderList& headers, const char* lower_name)
            {
                for (const auto& entry : headers)
                {
                    if (header_name_is(entry.first, lower_name))
                    {
                        return true;
                    }
                }
                return false;
            }

            void remove_headers(HttpHeaderList& headers, const char* lower_name)
            {
                headers.erase(
                    std::remove_if(
                        headers.begin(), headers.end(),
                        [lower_name](const std::pair<std::string, std::string>& entry) { return header_name_is(entry.first, lower_name); }),
                    headers.end());
            }

            void set_header(HttpHeaderList& headers, const std::string& name, const std::string& value)
            {
                remove_headers(headers, to_lower(name).c_str());
                headers.emplace_back(name, value);
            }

            bool header_has_token(const std::string& value, const char* wanted)
            {
                std::size_t start = 0;
                while (start <= value.size())
                {
                    std::size_t comma = value.find(',', start);
                    std::string piece = trim_ows(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                    if (to_lower(piece) == wanted)
                    {
                        return true;
                    }
                    if (comma == std::string::npos)
                    {
                        break;
                    }
                    start = comma + 1;
                }
                return false;
            }

            bool response_has_no_transform(const HttpHeaderList& headers)
            {
                std::vector<std::string> values;
                collect_header_values(headers, "cache-control", values);
                for (const auto& value : values)
                {
                    std::size_t start = 0;
                    while (start <= value.size())
                    {
                        std::size_t comma = value.find(',', start);
                        std::string piece = trim_ows(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                        std::size_t equal = piece.find('=');
                        if (equal != std::string::npos)
                        {
                            piece = trim_ows(piece.substr(0, equal));
                        }
                        if (to_lower(piece) == "no-transform")
                        {
                            return true;
                        }
                        if (comma == std::string::npos)
                        {
                            break;
                        }
                        start = comma + 1;
                    }
                }
                return false;
            }

            bool response_content_type_compressible(const HttpHeaderList& headers)
            {
                std::string content_type;
                for (const auto& entry : headers)
                {
                    if (header_name_is(entry.first, "content-type"))
                    {
                        content_type = entry.second;
                        break;
                    }
                }
                if (content_type.empty())
                {
                    return false;
                }
                std::size_t semicolon = content_type.find(';');
                std::string media = to_lower(trim_ows(content_type.substr(0, semicolon)));
                if (media.rfind("text/", 0) == 0)
                {
                    return true;
                }
                return media == "application/json" || media == "application/javascript" || media == "application/x-javascript"
                    || media == "application/ecmascript" || media == "application/xml" || media == "application/xhtml+xml"
                    || media == "application/rss+xml" || media == "application/atom+xml" || media == "image/svg+xml";
            }

            void merge_vary_accept_encoding(HttpHeaderList& headers)
            {
                for (auto& entry : headers)
                {
                    if (header_name_is(entry.first, "vary"))
                    {
                        if (header_has_token(entry.second, "accept-encoding") || header_has_token(entry.second, "*"))
                        {
                            return;
                        }
                    }
                }
                for (auto& entry : headers)
                {
                    if (header_name_is(entry.first, "vary"))
                    {
                        entry.second = trim_ows(entry.second);
                        if (!entry.second.empty())
                        {
                            entry.second += ", ";
                        }
                        entry.second += "Accept-Encoding";
                        return;
                    }
                }
                headers.emplace_back("vary", "Accept-Encoding");
            }

            enum class CompressionAction
            {
                none,
                compress,
                reject_406
            };

            struct CompressionPlan
            {
                CompressionAction action = CompressionAction::none;
                bool gzip = false;
                HttpHeaderList headers;
            };

            CompressionPlan plan_response_compression(
                const HttpRequest& request, int status, const HttpHeaderList& headers, const HttpServerTunables& options, bool streaming,
                std::size_t body_size)
            {
                CompressionPlan plan;
                plan.headers = headers;
                if (!options.compression || no_body_status(status) || request.method == "HEAD")
                {
                    return plan;
                }
                if (header_present(headers, "content-encoding"))
                {
                    return plan;
                }
                AcceptEncoding accept = parse_accept_encoding(request);
                if (!accept.header_present)
                {
                    return plan;
                }
                if (accept.not_acceptable)
                {
                    plan.action = CompressionAction::reject_406;
                    return plan;
                }
                if (!accept.gzip && !accept.deflate)
                {
                    return plan;
                }
                if (!response_content_type_compressible(headers))
                {
                    return plan;
                }
                if (status == 206 || header_present(headers, "content-range") || header_present(request.headers, "range"))
                {
                    return plan;
                }
                if (response_has_no_transform(headers))
                {
                    return plan;
                }
                if (!streaming && body_size < options.compression_min_bytes)
                {
                    return plan;
                }
                plan.action = CompressionAction::compress;
                plan.gzip = accept.gzip;
                remove_headers(plan.headers, "content-length");
                plan.headers.emplace_back("content-encoding", plan.gzip ? "gzip" : "deflate");
                merge_vary_accept_encoding(plan.headers);
                return plan;
            }

            std::string plain_406_body()
            {
                return "not acceptable";
            }

            HttpHeaderList plain_error_headers()
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                return headers;
            }
        } // namespace

#if SELENITE_HTTP_HAS_ZLIB
        struct HttpCompressionState
        {
            z_stream stream{};
            bool initialized = false;
            bool gzip = false;
            bool has_pending = false;
            std::string pending_input;
            std::string pending_output;

            ~HttpCompressionState()
            {
                if (initialized)
                {
                    deflateEnd(&stream);
                }
            }
        };

        namespace
        {
            bool init_deflate_state(HttpCompressionState& state, bool gzip)
            {
                std::memset(&state.stream, 0, sizeof(state.stream));
                int window_bits = gzip ? (15 + 16) : 15;
                int rc = deflateInit2(&state.stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
                if (rc != Z_OK)
                {
                    return false;
                }
                state.initialized = true;
                state.gzip = gzip;
                return true;
            }

            bool run_deflate(
                z_stream& stream, const std::string& input, int flush, std::string& out, const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
            {
                out.clear();
                std::size_t offset = 0;
                const std::size_t total = input.size();
                unsigned char buffer[16384];
                for (;;)
                {
                    if (cancel && cancel->is_cancelled())
                    {
                        return false;
                    }
                    if (stream.avail_in == 0 && offset < total)
                    {
                        std::size_t take = std::min<std::size_t>(total - offset, static_cast<std::size_t>(std::numeric_limits<uInt>::max()));
                        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
                        stream.avail_in = static_cast<uInt>(take);
                        offset += take;
                    }
                    stream.next_out = buffer;
                    stream.avail_out = static_cast<uInt>(sizeof(buffer));
                    int rc = deflate(&stream, flush);
                    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
                    {
                        return false;
                    }
                    std::size_t produced = sizeof(buffer) - stream.avail_out;
                    if (produced > 0)
                    {
                        out.append(reinterpret_cast<char*>(buffer), produced);
                    }
                    if (flush == Z_FINISH)
                    {
                        if (rc == Z_STREAM_END)
                        {
                            return true;
                        }
                        if (rc == Z_BUF_ERROR && produced == 0)
                        {
                            return false;
                        }
                        continue;
                    }
                    if (rc == Z_STREAM_END)
                    {
                        return false;
                    }
                    if (stream.avail_in == 0 && offset >= total && produced < sizeof(buffer))
                    {
                        return true;
                    }
                    if (rc == Z_BUF_ERROR && produced == 0 && stream.avail_in == 0 && offset >= total
                        && stream.avail_out == static_cast<uInt>(sizeof(buffer)))
                    {
                        return true;
                    }
                }
            }

            bool compress_buffer(bool gzip, const std::string& input, std::string& out, const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
            {
                out.clear();
                z_stream stream{};
                int window_bits = gzip ? (15 + 16) : 15;
                if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK)
                {
                    return false;
                }
                bool ok = run_deflate(stream, input, Z_FINISH, out, cancel);
                deflateEnd(&stream);
                if (!ok)
                {
                    out.clear();
                }
                return ok;
            }

            bool deflate_sync(HttpCompressionState& state, const std::string& input, std::string& out)
            {
                return run_deflate(state.stream, input, Z_SYNC_FLUSH, out);
            }

            bool deflate_finish(HttpCompressionState& state, const std::string& input, std::string& out)
            {
                return run_deflate(state.stream, input, Z_FINISH, out);
            }

            enum class InflateResult
            {
                ok,
                malformed,
                too_large,
                cancelled
            };

            InflateResult inflate_buffer(
                const std::string& input, bool gzip, std::size_t cap, std::string& out, const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
            {
                out.clear();
                z_stream stream{};
                int window_bits = gzip ? (15 + 16) : 15;
                if (inflateInit2(&stream, window_bits) != Z_OK)
                {
                    return InflateResult::malformed;
                }
                std::size_t offset = 0;
                const std::size_t total = input.size();
                unsigned char buffer[16384];
                bool finished = false;
                for (;;)
                {
                    if (cancel && cancel->is_cancelled())
                    {
                        inflateEnd(&stream);
                        return InflateResult::cancelled;
                    }
                    if (stream.avail_in == 0 && offset < total)
                    {
                        std::size_t take = std::min<std::size_t>(total - offset, static_cast<std::size_t>(std::numeric_limits<uInt>::max()));
                        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data() + offset));
                        stream.avail_in = static_cast<uInt>(take);
                        offset += take;
                    }
                    stream.next_out = buffer;
                    stream.avail_out = static_cast<uInt>(sizeof(buffer));
                    int rc = inflate(&stream, Z_NO_FLUSH);
                    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR)
                    {
                        inflateEnd(&stream);
                        return InflateResult::malformed;
                    }
                    std::size_t produced = sizeof(buffer) - stream.avail_out;
                    if (produced > 0)
                    {
                        if (cap > 0 && (out.size() >= cap || produced > cap - out.size()))
                        {
                            inflateEnd(&stream);
                            return InflateResult::too_large;
                        }
                        out.append(reinterpret_cast<char*>(buffer), produced);
                    }
                    if (rc == Z_STREAM_END)
                    {
                        if (stream.avail_in > 0 || offset < total)
                        {
                            if (!gzip)
                            {
                                inflateEnd(&stream);
                                return InflateResult::malformed;
                            }
                            if (inflateReset(&stream) != Z_OK)
                            {
                                inflateEnd(&stream);
                                return InflateResult::malformed;
                            }
                            continue;
                        }
                        finished = true;
                        break;
                    }
                    if (rc == Z_BUF_ERROR)
                    {
                        inflateEnd(&stream);
                        return InflateResult::malformed;
                    }
                    if (stream.avail_in == 0 && offset >= total && produced < sizeof(buffer))
                    {
                        inflateEnd(&stream);
                        return InflateResult::malformed;
                    }
                }
                inflateEnd(&stream);
                if (!finished)
                {
                    out.clear();
                    return InflateResult::malformed;
                }
                return InflateResult::ok;
            }
        } // namespace
#else
        struct HttpCompressionState
        {
            bool unused = false;
        };
#endif

#if SELENITE_HTTP_HAS_ZLIB
        namespace
        {
            constexpr std::size_t kStreamMaxQueuedBytes = 512 * 1024;
            constexpr std::size_t kStreamHeavyPendingBytes = 256 * 1024;

            std::size_t stream_reservation_for(std::size_t input)
            {
                const std::size_t overhead = input / 8 + 1024;
                if (input > std::numeric_limits<std::size_t>::max() - overhead)
                {
                    return std::numeric_limits<std::size_t>::max();
                }
                return input + overhead;
            }
        } // namespace

        struct StreamCompressionPipeline
        {
            enum class Outcome
            {
                ok,
                queue_full,
                error
            };

            struct Item
            {
                std::uint64_t seq = 0;
                std::string input;
                bool finish = false;
                std::size_t reservation = 0;
            };

            struct Ready
            {
                std::uint64_t seq = 0;
                std::string output;
                bool finish = false;
                std::size_t reservation = 0;
            };

            struct CompressJob final : RuntimeCpuJob
            {
                std::shared_ptr<HttpStream> stream;
                std::weak_ptr<HttpConnection> connection;
                std::shared_ptr<RuntimeCpuCancel> cancel;
                std::unique_ptr<HttpCompressionState> state;
                std::uint64_t seq = 0;
                std::size_t reservation = 0;
                bool finish = false;
                std::string input;

                void run() override
                {
                    if (!state || (cancel && cancel->is_cancelled()))
                    {
                        return;
                    }
                    std::string output;
                    const int flush = finish ? Z_FINISH : Z_SYNC_FLUSH;
                    const bool ok = run_deflate(state->stream, input, flush, output, cancel);
                    if (cancel && cancel->is_cancelled())
                    {
                        return;
                    }
                    auto conn = connection.lock();
                    if (!conn || conn->is_closed() || !stream || stream->closed.load())
                    {
                        return;
                    }
                    auto stream_keep = std::move(stream);
                    auto state_keep = std::move(state);
                    asio::post(
                        conn->io(),
                        [conn, stream_keep = std::move(stream_keep), seq = seq, reservation = reservation, finish = finish,
                         state = std::move(state_keep), output = std::move(output), ok]() mutable {
                            if (!stream_keep || stream_keep->closed.load() || conn->is_closed() || !conn->is_stream_active(stream_keep.get()))
                            {
                                return;
                            }
                            stream_keep->pipeline_complete_job(seq, reservation, finish, std::move(state), std::move(output), ok);
                        });
                }
            };

            RuntimeCpuPool* pool = nullptr;
            std::size_t io_workers = 1;
            std::size_t cpu_budget = 0;
            std::size_t min_chunk_bytes = 0;
            std::size_t max_queued_bytes = kStreamMaxQueuedBytes;
            bool initialized = false;

            mutable std::mutex mutex;
            std::unique_ptr<HttpCompressionState> state;
            std::deque<Item> pending;
            std::deque<Ready> ready;
            std::size_t reserved_bytes = 0;
            std::uint64_t next_seq = 0;
            std::uint64_t in_flight_seq = 0;
            bool in_flight = false;
            std::shared_ptr<RuntimeCpuCancel> in_flight_cancel;
            bool cancelled = false;
            bool failed = false;
            bool finished_enqueued = false;
            bool sync_pending = false;
            std::string sync_pending_input;
            bool shard_flush_scheduled = false;

            StreamCompressionPipeline(
                bool gzip, RuntimeCpuPool* pool_ptr, std::size_t io, std::size_t budget, std::size_t min_bytes, std::size_t max_bytes)
                : pool(pool_ptr)
                , io_workers(io)
                , cpu_budget(budget)
                , min_chunk_bytes(min_bytes)
                , max_queued_bytes(max_bytes > 0 ? max_bytes : kStreamMaxQueuedBytes)
            {
                auto created = std::make_unique<HttpCompressionState>();
                if (init_deflate_state(*created, gzip))
                {
                    state = std::move(created);
                    initialized = true;
                }
            }

            bool should_offload(HttpStream& stream, std::size_t bytes)
            {
                if (pool == nullptr || !pool->enabled())
                {
                    return false;
                }
                if (bytes >= min_chunk_bytes)
                {
                    return pool->admit_job(bytes, io_workers, cpu_budget, min_chunk_bytes);
                }
                auto conn = stream.connection.lock();
                const std::size_t connection_pending = conn ? conn->pending_write_bytes.load() : 0;
                if (pool->has_spare_capacity() && connection_pending + reserved_bytes >= kStreamHeavyPendingBytes)
                {
                    return pool->admit_job(bytes, io_workers, cpu_budget, 0);
                }
                pool->record_inline_fallback();
                return false;
            }

            void schedule_flush_locked(HttpStream& stream)
            {
                if (shard_flush_scheduled)
                {
                    return;
                }
                shard_flush_scheduled = true;
                stream.pipeline_schedule_flush();
            }

            void pump_locked(HttpStream& stream)
            {
                for (;;)
                {
                    if (cancelled || failed || in_flight || pending.empty())
                    {
                        return;
                    }
                    Item item = std::move(pending.front());
                    pending.pop_front();
                    if (!state)
                    {
                        failed = true;
                        return;
                    }
                    if (should_offload(stream, item.input.size()))
                    {
                        auto cancel_token = std::make_shared<RuntimeCpuCancel>();
                        auto job = std::make_unique<CompressJob>();
                        job->stream = std::static_pointer_cast<HttpStream>(stream.shared_from_this());
                        job->connection = stream.connection;
                        job->cancel = cancel_token;
                        job->state = std::move(state);
                        job->seq = item.seq;
                        job->reservation = item.reservation;
                        job->finish = item.finish;
                        job->input = std::move(item.input);
                        in_flight_cancel = cancel_token;
                        if (pool != nullptr && pool->submit(job, cancel_token))
                        {
                            in_flight = true;
                            in_flight_seq = item.seq;
                            return;
                        }
                        state = std::move(job->state);
                        item.input = std::move(job->input);
                        if (pool != nullptr)
                        {
                            pool->record_inline_fallback();
                        }
                    }
                    std::string output;
                    const int flush = item.finish ? Z_FINISH : Z_SYNC_FLUSH;
                    if (!run_deflate(state->stream, item.input, flush, output, nullptr))
                    {
                        failed = true;
                        return;
                    }
                    if (item.finish)
                    {
                        state.reset();
                    }
                    ready.push_back(Ready{ item.seq, std::move(output), item.finish, item.reservation });
                    if (item.finish)
                    {
                        return;
                    }
                }
            }

            bool emit_sync_front_locked(HttpStream& stream)
            {
                if (ready.empty())
                {
                    return true;
                }
                Ready& front = ready.front();
                if (!stream.pipeline_emit_chunk(front.output))
                {
                    return false;
                }
                if (front.reservation <= reserved_bytes)
                {
                    reserved_bytes -= front.reservation;
                }
                else
                {
                    reserved_bytes = 0;
                }
                ready.pop_front();
                return true;
            }

            Outcome enqueue_locked(HttpStream& stream, const std::string& data, bool finish)
            {
                const std::size_t reservation = stream_reservation_for(data.size());
                if (reservation > max_queued_bytes || (reserved_bytes > 0 && reserved_bytes > max_queued_bytes - reservation))
                {
                    return Outcome::queue_full;
                }
                if (reservation > std::numeric_limits<std::size_t>::max() - reserved_bytes)
                {
                    reserved_bytes = std::numeric_limits<std::size_t>::max();
                }
                else
                {
                    reserved_bytes += reservation;
                }
                if (finish)
                {
                    finished_enqueued = true;
                }
                Item item;
                item.seq = next_seq++;
                item.input = data;
                item.finish = finish;
                item.reservation = reservation;
                pending.push_back(std::move(item));
                pump_locked(stream);
                if (failed)
                {
                    return Outcome::error;
                }
                if (!in_flight && !ready.empty())
                {
                    schedule_flush_locked(stream);
                }
                return Outcome::ok;
            }

            Outcome write_chunk(HttpStream& stream, const std::string& data)
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cancelled || failed)
                {
                    return Outcome::error;
                }
                if (sync_pending)
                {
                    if (data == sync_pending_input)
                    {
                        if (!emit_sync_front_locked(stream))
                        {
                            return Outcome::queue_full;
                        }
                        sync_pending = false;
                        sync_pending_input.clear();
                        return Outcome::ok;
                    }
                    if (!emit_sync_front_locked(stream))
                    {
                        return Outcome::queue_full;
                    }
                    sync_pending = false;
                    sync_pending_input.clear();
                }
                if (!in_flight && pending.empty() && ready.empty())
                {
                    const std::size_t reservation = stream_reservation_for(data.size());
                    if (reservation <= max_queued_bytes && should_offload(stream, data.size()))
                    {
                        return enqueue_locked(stream, data, false);
                    }
                    if (!state)
                    {
                        failed = true;
                        return Outcome::error;
                    }
                    std::string output;
                    if (!deflate_sync(*state, data, output))
                    {
                        failed = true;
                        return Outcome::error;
                    }
                    const std::uint64_t seq = next_seq++;
                    if (output.empty())
                    {
                        return Outcome::ok;
                    }
                    if (stream.pipeline_emit_chunk(output))
                    {
                        return Outcome::ok;
                    }
                    if (reservation > std::numeric_limits<std::size_t>::max() - reserved_bytes)
                    {
                        reserved_bytes = std::numeric_limits<std::size_t>::max();
                    }
                    else
                    {
                        reserved_bytes += reservation;
                    }
                    ready.push_back(Ready{ seq, std::move(output), false, reservation });
                    sync_pending = true;
                    sync_pending_input = data;
                    return Outcome::queue_full;
                }
                if (finished_enqueued)
                {
                    return Outcome::error;
                }
                return enqueue_locked(stream, data, false);
            }

            Outcome finish_stream(HttpStream& stream, const std::string& final_chunk)
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cancelled || failed || finished_enqueued)
                {
                    return Outcome::error;
                }
                if (!in_flight && pending.empty() && ready.empty() && !sync_pending)
                {
                    const std::size_t reservation = stream_reservation_for(final_chunk.size());
                    if (reservation <= max_queued_bytes && should_offload(stream, final_chunk.size()))
                    {
                        return enqueue_locked(stream, final_chunk, true);
                    }
                    if (!state)
                    {
                        failed = true;
                        return Outcome::error;
                    }
                    std::string output;
                    if (!deflate_finish(*state, final_chunk, output))
                    {
                        failed = true;
                        return Outcome::error;
                    }
                    state.reset();
                    finished_enqueued = true;
                    stream.pipeline_emit_finish(output);
                    return Outcome::ok;
                }
                return enqueue_locked(stream, final_chunk, true);
            }

            void complete_job(
                HttpStream& stream, std::uint64_t seq, std::size_t reservation, bool finish, std::unique_ptr<HttpCompressionState> returned_state,
                std::string output, bool ok)
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cancelled || !in_flight || in_flight_seq != seq)
                {
                    return;
                }
                in_flight = false;
                in_flight_cancel.reset();
                if (!ok)
                {
                    failed = true;
                    if (reservation <= reserved_bytes)
                    {
                        reserved_bytes -= reservation;
                    }
                    else
                    {
                        reserved_bytes = 0;
                    }
                    return;
                }
                state = std::move(returned_state);
                if (finish)
                {
                    state.reset();
                }
                ready.push_back(Ready{ seq, std::move(output), finish, reservation });
                pump_locked(stream);
            }

            void flush_on_shard(HttpStream& stream)
            {
                std::lock_guard<std::mutex> lock(mutex);
                shard_flush_scheduled = false;
                if (cancelled || failed)
                {
                    return;
                }
                for (;;)
                {
                    if (ready.empty())
                    {
                        return;
                    }
                    Ready& front = ready.front();
                    if (front.finish)
                    {
                        std::string output = std::move(front.output);
                        const std::size_t reservation = front.reservation;
                        ready.pop_front();
                        if (reservation <= reserved_bytes)
                        {
                            reserved_bytes -= reservation;
                        }
                        else
                        {
                            reserved_bytes = 0;
                        }
                        stream.pipeline_emit_finish(output);
                        return;
                    }
                    if (front.output.empty())
                    {
                        const std::size_t reservation = front.reservation;
                        ready.pop_front();
                        if (reservation <= reserved_bytes)
                        {
                            reserved_bytes -= reservation;
                        }
                        else
                        {
                            reserved_bytes = 0;
                        }
                        continue;
                    }
                    if (!stream.pipeline_emit_chunk(front.output))
                    {
                        return;
                    }
                    const std::size_t reservation = front.reservation;
                    ready.pop_front();
                    if (reservation <= reserved_bytes)
                    {
                        reserved_bytes -= reservation;
                    }
                    else
                    {
                        reserved_bytes = 0;
                    }
                    if (!ready.empty())
                    {
                        schedule_flush_locked(stream);
                    }
                    return;
                }
            }

            void cancel()
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cancelled)
                {
                    return;
                }
                cancelled = true;
                if (in_flight_cancel)
                {
                    in_flight_cancel->cancel();
                    in_flight_cancel.reset();
                }
                pending.clear();
                ready.clear();
                reserved_bytes = 0;
                sync_pending = false;
                sync_pending_input.clear();
                state.reset();
                in_flight = false;
                shard_flush_scheduled = false;
            }

            std::size_t pending_bytes() const
            {
                std::lock_guard<std::mutex> lock(mutex);
                return reserved_bytes;
            }

            bool has_error() const
            {
                std::lock_guard<std::mutex> lock(mutex);
                return failed;
            }
        };
#endif

        RequestDecodePlan plan_request_decode(const HttpRequest& request, int& reject_status, std::string& reject_body)
        {
            RequestDecodePlan plan;
            std::vector<std::string> header_values;
            collect_header_values(request.headers, "content-encoding", header_values);
            if (header_values.empty())
            {
                return plan;
            }
            std::vector<std::string> codings;
            for (const auto& value : header_values)
            {
                std::size_t start = 0;
                while (start <= value.size())
                {
                    std::size_t comma = value.find(',', start);
                    std::string piece = trim_ows(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                    if (!piece.empty())
                    {
                        codings.push_back(to_lower(piece));
                    }
                    if (comma == std::string::npos)
                    {
                        break;
                    }
                    start = comma + 1;
                }
            }
            if (codings.empty())
            {
                return plan;
            }
            if (codings.size() != 1)
            {
                plan.action = RequestDecodeAction::reject;
                reject_status = 415;
                reject_body = "unsupported content encoding";
                return plan;
            }
            const std::string& coding = codings[0];
            if (coding == "identity")
            {
                plan.action = RequestDecodeAction::identity;
                plan.coding = coding;
                return plan;
            }
            if (coding != "gzip" && coding != "deflate")
            {
                plan.action = RequestDecodeAction::reject;
                reject_status = 415;
                reject_body = "unsupported content encoding";
                return plan;
            }
            plan.action = coding == "gzip" ? RequestDecodeAction::gzip : RequestDecodeAction::deflate;
            plan.coding = coding;
            return plan;
        }

        std::size_t estimate_request_decode_job_bytes(const std::string& body, bool gzip, std::size_t cap)
        {
            std::size_t estimate = body.size();
            if (gzip && body.size() >= 8)
            {
                const unsigned char* tail = reinterpret_cast<const unsigned char*>(body.data() + body.size() - 4);
                const std::size_t isize = static_cast<std::size_t>(tail[0]) | (static_cast<std::size_t>(tail[1]) << 8)
                    | (static_cast<std::size_t>(tail[2]) << 16) | (static_cast<std::size_t>(tail[3]) << 24);
                if (isize > estimate)
                {
                    estimate = cap > 0 ? std::min(isize, cap) : isize;
                }
            }
            return estimate;
        }

        bool decode_request_body(HttpRequest& request, const HttpServerTunables& options, int& reject_status, std::string& reject_body)
        {
            RequestDecodePlan plan = plan_request_decode(request, reject_status, reject_body);
            if (plan.action == RequestDecodeAction::reject)
            {
                return false;
            }
            if (plan.action == RequestDecodeAction::none)
            {
                return true;
            }
            request.content_encoding = plan.coding;
            if (plan.action == RequestDecodeAction::identity)
            {
                return true;
            }
#if SELENITE_HTTP_HAS_ZLIB
            std::string decoded;
            InflateResult result = inflate_buffer(request.body, plan.action == RequestDecodeAction::gzip, options.max_body_bytes, decoded);
            if (result == InflateResult::too_large)
            {
                reject_status = 413;
                reject_body = "payload too large";
                return false;
            }
            if (result == InflateResult::malformed || result == InflateResult::cancelled)
            {
                reject_status = 400;
                reject_body = "malformed compressed body";
                return false;
            }
            request.body = std::move(decoded);
            return true;
#else
            reject_status = 415;
            reject_body = "compression unavailable";
            return false;
#endif
        }

#if SELENITE_HTTP_HAS_ZLIB
        namespace
        {
            struct ResponseCompressJob final : RuntimeCpuJob
            {
                std::shared_ptr<HttpStream> stream;
                std::weak_ptr<HttpConnection> connection;
                std::shared_ptr<RuntimeCpuCancel> cancel;
                int status = 0;
                bool gzip = false;
                HttpHeaderList original_headers;
                HttpHeaderList compressed_headers;
                std::string body;

                void run() override
                {
                    if (cancel && cancel->is_cancelled())
                    {
                        return;
                    }
                    std::string compressed;
                    const bool ok = compress_buffer(gzip, body, compressed, cancel);
                    if (cancel && cancel->is_cancelled())
                    {
                        return;
                    }
                    auto conn = connection.lock();
                    if (!conn || conn->is_closed() || !stream || stream->closed.load())
                    {
                        return;
                    }
                    int final_status = status;
                    HttpHeaderList final_headers;
                    std::string final_body;
                    if (ok)
                    {
                        set_header(compressed_headers, "content-length", std::to_string(compressed.size()));
                        final_headers = std::move(compressed_headers);
                        final_body = std::move(compressed);
                    }
                    else
                    {
                        final_headers = std::move(original_headers);
                        final_body = std::move(body);
                    }
                    auto stream_keep = std::move(stream);
                    asio::post(
                        conn->io(),
                        [conn, stream_keep = std::move(stream_keep), final_status, final_headers = std::move(final_headers),
                         final_body = std::move(final_body)]() mutable {
                            if (!stream_keep || stream_keep->closed.load() || conn->is_closed() || !conn->is_stream_active(stream_keep.get()))
                            {
                                return;
                            }
                            stream_keep->clear_cpu_cancel();
                            stream_keep->complete_send_action(*conn, final_status, std::move(final_headers), std::move(final_body));
                        });
                }
            };

            struct RequestDecodeJob final : RuntimeCpuJob
            {
                std::shared_ptr<HttpStream> stream;
                std::weak_ptr<HttpConnection> connection;
                std::shared_ptr<RuntimeCpuCancel> cancel;
                std::string body;
                bool gzip = false;
                std::size_t cap = 0;
                std::size_t compressed_size = 0;

                void run() override
                {
                    if (cancel && cancel->is_cancelled())
                    {
                        return;
                    }
                    std::string decoded;
                    InflateResult result = inflate_buffer(body, gzip, cap, decoded, cancel);
                    if ((cancel && cancel->is_cancelled()) || result == InflateResult::cancelled)
                    {
                        return;
                    }
                    auto conn = connection.lock();
                    if (!conn || conn->is_closed() || !stream || stream->closed.load())
                    {
                        return;
                    }
                    RequestDecodeOutcome outcome = RequestDecodeOutcome::ok;
                    if (result == InflateResult::too_large)
                    {
                        outcome = RequestDecodeOutcome::too_large;
                    }
                    else if (result == InflateResult::malformed)
                    {
                        outcome = RequestDecodeOutcome::malformed;
                    }
                    const std::size_t compressed_bytes = compressed_size;
                    auto stream_keep = std::move(stream);
                    asio::post(
                        conn->io(), [conn, stream_keep = std::move(stream_keep), outcome, decoded = std::move(decoded), compressed_bytes]() mutable {
                            if (!stream_keep || stream_keep->closed.load() || conn->is_closed() || !conn->is_stream_active(stream_keep.get()))
                            {
                                return;
                            }
                            stream_keep->clear_cpu_cancel();
                            stream_keep->complete_request_decode(outcome, decoded, compressed_bytes);
                        });
                }
            };
        } // namespace

        bool submit_request_decode_job(
            const std::shared_ptr<HttpStream>& stream, HttpRequest& request, bool gzip, std::size_t cap, RuntimeCpuPool& pool)
        {
            if (!stream)
            {
                return false;
            }
            auto cancel = std::make_shared<RuntimeCpuCancel>();
            auto job = std::make_unique<RequestDecodeJob>();
            job->stream = stream;
            job->connection = stream->connection;
            job->cancel = cancel;
            job->compressed_size = request.body.size();
            job->body = std::move(request.body);
            job->gzip = gzip;
            job->cap = cap;
            stream->set_cpu_cancel(cancel);
            if (!pool.submit(job, cancel))
            {
                stream->clear_cpu_cancel();
                request.body = std::move(job->body);
                pool.record_inline_fallback();
                return false;
            }
            return true;
        }
#else
        namespace
        {
        }

        bool submit_request_decode_job(
            const std::shared_ptr<HttpStream>& stream, HttpRequest& request, bool gzip, std::size_t cap, RuntimeCpuPool& pool)
        {
            (void)stream;
            (void)request;
            (void)gzip;
            (void)cap;
            (void)pool;
            return false;
        }
#endif

        HttpStream::HttpStream(std::weak_ptr<HttpConnection> conn, asio::io_context& io, HttpRequest req)
            : connection(std::move(conn))
            , request_data(std::move(req))
            , stream_io(&io)
        {
        }

        HttpStream::~HttpStream()
        {
            cancel_cpu();
            if (handler_timer)
            {
                handler_timer->cancel();
                handler_timer.reset();
            }
        }

        const HttpRequest& HttpStream::request() const
        {
            return request_data;
        }

        bool HttpStream::send(int status, const HttpHeaderList& headers, const std::string& body)
        {
            if (closed.load() || started.load() || finished.load())
            {
                return false;
            }
            bool compression_enabled = false;
#if SELENITE_HTTP_HAS_ZLIB
            if (auto core = lock_server())
            {
                compression_enabled = core->snapshot()->compression;
            }
#endif
            if (!compression_enabled)
            {
                started.store(true);
                finished.store(true);
                auto conn = connection.lock();
                if (!conn)
                {
                    closed.store(true);
                    return false;
                }
                if (conn->io_context.get_executor().running_in_this_thread())
                {
                    handle_send_action(*conn, status, headers, body);
                    return true;
                }
                auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
                conn->post_action([self, status, headers_copy = headers, body_copy = body](HttpConnection& c) mutable {
                    self->handle_send_action(c, status, headers_copy, body_copy);
                });
                return true;
            }
            int final_status = status;
            HttpHeaderList final_headers = headers;
            std::string final_body = body;
#if SELENITE_HTTP_HAS_ZLIB
            if (auto core = lock_server())
            {
                const std::shared_ptr<const HttpServerTunables> limits = core->snapshot();
                if (limits->compression)
                {
                    CompressionPlan plan = plan_response_compression(request_data, final_status, final_headers, *limits, false, final_body.size());
                    if (plan.action == CompressionAction::reject_406)
                    {
                        final_status = 406;
                        final_headers = plain_error_headers();
                        final_body = plain_406_body();
                    }
                    else if (plan.action == CompressionAction::compress)
                    {
                        RuntimeCpuPool* pool = core->options.cpu_pool;
                        if (pool != nullptr && pool->enabled()
                            && pool->admit_job(
                                final_body.size(), core->options.effective_io_workers, pool->cpu_budget(),
                                core->options.cpu_compress_offload_min_bytes))
                        {
                            auto cancel = std::make_shared<RuntimeCpuCancel>();
                            auto job = std::make_unique<ResponseCompressJob>();
                            job->stream = std::static_pointer_cast<HttpStream>(shared_from_this());
                            job->connection = connection;
                            job->cancel = cancel;
                            job->status = final_status;
                            job->gzip = plan.gzip;
                            job->original_headers = final_headers;
                            job->compressed_headers = std::move(plan.headers);
                            job->body = std::move(final_body);
                            started.store(true);
                            finished.store(true);
                            set_cpu_cancel(cancel);
                            if (pool->submit(job, cancel))
                            {
                                return true;
                            }
                            clear_cpu_cancel();
                            started.store(false);
                            finished.store(false);
                            final_body = std::move(job->body);
                            plan.headers = std::move(job->compressed_headers);
                            pool->record_inline_fallback();
                        }
                        std::string compressed;
                        if (compress_buffer(plan.gzip, final_body, compressed))
                        {
                            final_headers = std::move(plan.headers);
                            set_header(final_headers, "content-length", std::to_string(compressed.size()));
                            final_body = std::move(compressed);
                        }
                    }
                }
            }
#endif
            started.store(true);
            finished.store(true);
            auto conn = connection.lock();
            if (!conn)
            {
                closed.store(true);
                return false;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self, final_status, final_headers = std::move(final_headers), final_body = std::move(final_body)](
                                  HttpConnection& c) mutable { self->handle_send_action(c, final_status, final_headers, final_body); });
            return true;
        }

        bool HttpStream::start_stream(int status, const HttpHeaderList& headers)
        {
            if (closed.load() || started.load() || finished.load())
            {
                return false;
            }
            int final_status = status;
            HttpHeaderList final_headers = headers;
            bool send_406 = false;
#if SELENITE_HTTP_HAS_ZLIB
            if (auto core = lock_server())
            {
                const std::shared_ptr<const HttpServerTunables> limits = core->snapshot();
                if (limits->compression)
                {
                    CompressionPlan plan = plan_response_compression(request_data, final_status, final_headers, *limits, true, 0);
                    if (plan.action == CompressionAction::reject_406)
                    {
                        send_406 = true;
                    }
                    else if (plan.action == CompressionAction::compress)
                    {
                        RuntimeCpuPool* pool = core->options.cpu_pool;
                        auto pipeline = std::make_shared<StreamCompressionPipeline>(
                            plan.gzip, pool, core->options.effective_io_workers, pool != nullptr ? pool->cpu_budget() : 0,
                            core->options.cpu_stream_offload_min_bytes, 512 * 1024);
                        if (pipeline->initialized)
                        {
                            compression_pipeline = std::move(pipeline);
                            final_headers = std::move(plan.headers);
                        }
                    }
                }
            }
#endif
            if (send_406)
            {
                final_status = 406;
                final_headers = plain_error_headers();
                started.store(true);
                finished.store(true);
                auto conn = connection.lock();
                if (!conn)
                {
                    closed.store(true);
                    return false;
                }
                auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
                std::string body = plain_406_body();
                conn->post_action([self, final_status, final_headers = std::move(final_headers), body = std::move(body)](HttpConnection& c) mutable {
                    self->handle_send_action(c, final_status, final_headers, body);
                });
                return true;
            }
            started.store(true);
            auto conn = connection.lock();
            if (!conn)
            {
                closed.store(true);
                return false;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self, final_status, final_headers = std::move(final_headers)](HttpConnection& c) mutable {
                self->handle_start_stream_action(c, final_status, final_headers);
            });
            return true;
        }

        bool HttpStream::queue_write_chunk(const std::string& data)
        {
            auto conn = connection.lock();
            if (!conn)
            {
                closed.store(true);
                return false;
            }
            if (conn->is_closed())
            {
                closed.store(true);
                return false;
            }
            if (!conn->can_buffer_bytes(data.size()))
            {
                return false;
            }
            std::string chunk;
            chunk.reserve(data.size() + 24);
            chunk.append(data);
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self, chunk = std::move(chunk)](HttpConnection& c) mutable { self->handle_write_chunk_action(c, std::move(chunk)); });
            return true;
        }

        bool HttpStream::write_chunk(const std::string& data)
        {
            if (closed.load() || finished.load() || !started.load())
            {
                return false;
            }
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                const StreamCompressionPipeline::Outcome outcome = compression_pipeline->write_chunk(*this, data);
                if (outcome == StreamCompressionPipeline::Outcome::error)
                {
                    abort();
                    return false;
                }
                return outcome == StreamCompressionPipeline::Outcome::ok;
            }
#endif
            return queue_write_chunk(data);
        }

        bool HttpStream::finish_stream(const std::string& final_chunk)
        {
            if (closed.load() || finished.load())
            {
                return false;
            }
            std::string chunk = final_chunk;
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                const StreamCompressionPipeline::Outcome outcome = compression_pipeline->finish_stream(*this, final_chunk);
                if (outcome == StreamCompressionPipeline::Outcome::error)
                {
                    abort();
                    return false;
                }
                if (outcome != StreamCompressionPipeline::Outcome::ok)
                {
                    return false;
                }
                finished.store(true);
                return true;
            }
#endif
            finished.store(true);
            auto conn = connection.lock();
            if (!conn)
            {
                closed.store(true);
                return false;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self, chunk = std::move(chunk)](HttpConnection& c) mutable { self->handle_finish_stream_action(c, chunk); });
            return true;
        }

        bool HttpStream::upgrade_websocket(const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded)
        {
            if (closed.load() || started.load() || finished.load())
            {
                return false;
            }
            started.store(true);
            finished.store(true);
            upgraded.store(true);
            auto conn = connection.lock();
            if (!conn)
            {
                closed.store(true);
                return false;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self, subprotocol, extra_headers, cb = std::move(on_upgraded)](HttpConnection& c) {
                self->handle_upgrade_action(c, subprotocol, extra_headers, cb);
            });
            return true;
        }

        bool HttpStream::is_closed() const
        {
            return closed.load();
        }

        bool HttpStream::is_started() const
        {
            return started.load();
        }

        bool HttpStream::is_finished() const
        {
            return finished.load();
        }

        std::size_t HttpStream::pending_write_bytes() const
        {
            auto conn = connection.lock();
            if (!conn)
            {
                return 0;
            }
            return conn->pending_write_bytes.load() + pipeline_pending_bytes();
        }

        std::size_t HttpStream::pipeline_pending_bytes() const
        {
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                return compression_pipeline->pending_bytes();
            }
#endif
            return 0;
        }

        bool HttpStream::pipeline_emit_chunk(const std::string& data)
        {
            return queue_write_chunk(data);
        }

        void HttpStream::pipeline_emit_finish(const std::string& final_chunk)
        {
            auto conn = connection.lock();
            if (!conn)
            {
                closed.store(true);
                return;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            std::string chunk = final_chunk;
            conn->post_action([self, chunk = std::move(chunk)](HttpConnection& c) mutable { self->handle_finish_stream_action(c, chunk); });
        }

        void HttpStream::pipeline_schedule_flush()
        {
            auto conn = connection.lock();
            if (!conn)
            {
                return;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self](HttpConnection&) { self->pipeline_flush_on_shard(); });
        }

        void HttpStream::pipeline_abort_if_error()
        {
            bool has_error = false;
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                has_error = compression_pipeline->has_error();
            }
#endif
            if (!has_error)
            {
                return;
            }
            closed.store(true);
            started.store(true);
            finished.store(true);
            cancel_cpu();
            auto conn = connection.lock();
            if (conn && !conn->is_closed())
            {
                handle_abort_action(*conn);
            }
        }

        void HttpStream::pipeline_flush_on_shard()
        {
            if (closed.load())
            {
                return;
            }
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                compression_pipeline->flush_on_shard(*this);
                if (compression_pipeline->has_error())
                {
                    pipeline_abort_if_error();
                    return;
                }
            }
#endif
            notify_drain_callback_only();
        }

        void HttpStream::pipeline_complete_job(
            std::uint64_t seq, std::size_t reservation, bool finish, std::unique_ptr<HttpCompressionState> state, std::string output, bool ok)
        {
            if (closed.load())
            {
                return;
            }
#if SELENITE_HTTP_HAS_ZLIB
            if (!compression_pipeline)
            {
                return;
            }
            compression_pipeline->complete_job(*this, seq, reservation, finish, std::move(state), std::move(output), ok);
            pipeline_flush_on_shard();
#else
            (void)seq;
            (void)reservation;
            (void)finish;
            (void)state;
            (void)output;
            (void)ok;
#endif
        }

        void HttpStream::notify_drain_callback_only()
        {
            assert_on_io();
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                if (drain_callback && drain_resume_ready())
                {
                    cb = std::move(drain_callback);
                    drain_callback = nullptr;
                }
            }
            if (cb)
            {
                cb();
            }
        }

        bool HttpStream::is_drain_ready() const
        {
            return pending_write_bytes() <= 256 * 1024;
        }

        bool HttpStream::drain_resume_ready() const
        {
            return pending_write_bytes() < 512 * 1024;
        }

        void HttpStream::set_close_callback(std::function<void()> callback)
        {
            std::lock_guard<std::mutex> lock(callback_mutex);
            close_callback = std::move(callback);
        }

        void HttpStream::set_timeout_callback(std::function<void()> callback)
        {
            std::lock_guard<std::mutex> lock(callback_mutex);
            timeout_callback = std::move(callback);
        }

        void HttpStream::abort()
        {
            if (closed.load() || finished.load())
            {
                return;
            }
            closed.store(true);
            started.store(true);
            finished.store(true);
            cancel_cpu();
            auto conn = connection.lock();
            if (!conn)
            {
                return;
            }
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            conn->post_action([self](HttpConnection& c) { self->handle_abort_action(c); });
        }

        void HttpStream::set_drain_callback(std::function<void()> callback)
        {
            bool call_now = false;
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                if (is_drain_ready())
                {
                    call_now = true;
                    cb = std::move(callback);
                }
                else
                {
                    drain_callback = std::move(callback);
                }
            }
            if (call_now && cb)
            {
                cb();
            }
        }

        void HttpStream::assert_on_io() const
        {
            if (auto conn = connection.lock())
            {
                conn->assert_on_io();
            }
        }

        void HttpStream::notify_close()
        {
            assert_on_io();
            if (close_notified.exchange(true))
            {
                return;
            }
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                cb = std::move(close_callback);
            }
            if (cb)
            {
                cb();
            }
        }

        void HttpStream::notify_timeout()
        {
            assert_on_io();
            if (timeout_notified.exchange(true))
            {
                return;
            }
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                cb = std::move(timeout_callback);
            }
            if (cb)
            {
                cb();
            }
        }

        void HttpStream::notify_drain()
        {
            assert_on_io();
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                pipeline_flush_on_shard();
                return;
            }
#endif
            notify_drain_callback_only();
        }

        std::shared_ptr<HttpConnection> HttpStream::lock_connection() const
        {
            return connection.lock();
        }

        std::shared_ptr<HttpServerCore> HttpStream::lock_server() const
        {
            auto conn = connection.lock();
            return conn ? conn->lock_server() : nullptr;
        }

        void HttpStream::arm_handler_timer(long ms, std::function<void()> on_timeout)
        {
            assert_on_io();
            if (handler_timer)
            {
                handler_timer->cancel();
                handler_timer.reset();
            }
            if (ms <= 0)
            {
                return;
            }
            if (stream_io == nullptr)
            {
                return;
            }
            handler_timer = std::make_unique<asio::steady_timer>(*stream_io);
            handler_timer->expires_after(std::chrono::milliseconds(ms));
            auto self = std::static_pointer_cast<HttpStream>(shared_from_this());
            handler_timer->async_wait([self, cb = std::move(on_timeout)](const asio::error_code& error) {
                if (!error)
                {
                    cb();
                }
            });
        }

        void HttpStream::cancel_handler_timer()
        {
            if (handler_timer)
            {
                handler_timer->cancel();
                handler_timer.reset();
            }
        }

        void HttpStream::set_cpu_cancel(const std::shared_ptr<RuntimeCpuCancel>& cancel)
        {
            std::lock_guard<std::mutex> lock(cpu_mutex);
            cpu_cancel = cancel;
        }

        void HttpStream::clear_cpu_cancel()
        {
            std::lock_guard<std::mutex> lock(cpu_mutex);
            cpu_cancel.reset();
        }

        void HttpStream::cancel_cpu()
        {
            std::shared_ptr<RuntimeCpuCancel> cancel;
            {
                std::lock_guard<std::mutex> lock(cpu_mutex);
                cancel = cpu_cancel;
            }
            if (cancel)
            {
                cancel->cancel();
            }
#if SELENITE_HTTP_HAS_ZLIB
            if (compression_pipeline)
            {
                compression_pipeline->cancel();
            }
#endif
        }

        void HttpStream::complete_send_action(HttpConnection& conn, int status, HttpHeaderList headers, std::string body)
        {
            handle_send_action(conn, status, headers, body);
        }

        void HttpStream::handle_abort_action(HttpConnection& conn)
        {
            conn.assert_on_io();
            conn.close_now(true);
        }

        Http1Stream::Http1Stream(std::weak_ptr<HttpConnection> conn, asio::io_context& io, HttpRequest req)
            : HttpStream(std::move(conn), io, std::move(req))
        {
            request_data.headers.reserve(8);
        }

        void Http1Stream::capture_request_limits(const HttpServerTunables& limits)
        {
            request_limits = limits;
        }

        void Http1Stream::on_message_begin()
        {
        }

        bool Http1Stream::append_header_checked(const char* at, std::size_t len)
        {
            (void)at;
            const std::size_t max_bytes = request_limits.max_header_bytes;
            header_bytes += len;
            if (max_bytes > 0 && header_bytes > max_bytes)
            {
                reject_status = 431;
                reject_body = "request headers too large";
                return false;
            }
            return true;
        }

        bool Http1Stream::on_url(const char* at, std::size_t len)
        {
            if (request_limits.max_url_bytes > 0 && raw_url.size() + len > request_limits.max_url_bytes)
            {
                reject_status = 414;
                reject_body = "uri too long";
                return false;
            }
            if (!append_header_checked(at, len))
            {
                return false;
            }
            raw_url.append(at, len);
            return true;
        }

        bool Http1Stream::on_header_field(const char* at, std::size_t len)
        {
            if (header_phase == HeaderPhase::value)
            {
                finalize_header();
            }
            if (header_phase == HeaderPhase::none)
            {
                ++header_count;
                if (request_limits.max_headers > 0 && header_count > request_limits.max_headers)
                {
                    reject_status = 431;
                    reject_body = "too many headers";
                    return false;
                }
                header_phase = HeaderPhase::name;
            }
            if (request_limits.max_header_name_bytes > 0 && header_name.size() + len > request_limits.max_header_name_bytes)
            {
                reject_status = 431;
                reject_body = "request header name too large";
                return false;
            }
            if (!append_header_checked(at, len))
            {
                return false;
            }
            header_name.append(at, len);
            return true;
        }

        bool Http1Stream::on_header_value(const char* at, std::size_t len)
        {
            if (header_phase == HeaderPhase::name)
            {
                header_phase = HeaderPhase::value;
            }
            if (request_limits.max_header_value_bytes > 0 && header_value.size() + len > request_limits.max_header_value_bytes)
            {
                reject_status = 431;
                reject_body = "request header value too large";
                return false;
            }
            if (!append_header_checked(at, len))
            {
                return false;
            }
            header_value.append(at, len);
            return true;
        }

        void Http1Stream::finalize_header()
        {
            if (!header_value.empty() || !header_name.empty())
            {
                request_data.headers.emplace_back(header_name, header_value);
                if (header_name_is(header_name, "host"))
                {
                    ++host_count;
                    host_value = trim_ows(header_value);
                }
                else if (header_name_is(header_name, "content-length"))
                {
                    ++content_length_count;
                    std::uint64_t parsed_value = 0;
                    if (!parse_content_length(header_value, parsed_value))
                    {
                        content_length_valid = false;
                    }
                    content_length_value = parsed_value;
                }
                else if (header_name_is(header_name, "transfer-encoding"))
                {
                    ++transfer_encoding_count;
                    if (transfer_encoding_value.empty())
                    {
                        transfer_encoding_value = header_value;
                    }
                    else
                    {
                        transfer_encoding_value += ", ";
                        transfer_encoding_value += header_value;
                    }
                }
                else if (header_name_is(header_name, "connection"))
                {
                    if (has_token(header_value, "close"))
                    {
                        connection_close = true;
                    }
                    if (has_token(header_value, "keep-alive"))
                    {
                        connection_keep_alive = true;
                    }
                }
                else if (header_name_is(header_name, "upgrade"))
                {
                    has_upgrade = true;
                }
            }
            header_name.clear();
            header_value.clear();
            header_phase = HeaderPhase::none;
        }

        int Http1Stream::on_headers_complete(llhttp_t* parser_ptr)
        {
            finalize_header();
            const char* method_name = llhttp_method_name(static_cast<llhttp_method_t>(parser_ptr->method));
            std::string method = method_name != nullptr ? method_name : "UNKNOWN";
            if (method == "CONNECT" || method == "TRACE")
            {
                reject_status = 405;
                reject_body = "method not allowed";
                return HPE_USER;
            }
            if (host_count > 1)
            {
                reject_status = 400;
                reject_body = "duplicate host";
                return HPE_USER;
            }
            if (parser_ptr->http_major == 1 && parser_ptr->http_minor == 1 && host_count == 0)
            {
                reject_status = 400;
                reject_body = "missing host";
                return HPE_USER;
            }
            if (host_count == 1 && !valid_host_header(host_value))
            {
                reject_status = 400;
                reject_body = "invalid host";
                return HPE_USER;
            }
            if (content_length_count > 1)
            {
                reject_status = 400;
                reject_body = "multiple content-length";
                return HPE_USER;
            }
            if (transfer_encoding_count > 0)
            {
                has_transfer_encoding = true;
                if (content_length_count > 0)
                {
                    reject_status = 400;
                    reject_body = "content-length with transfer-encoding";
                    return HPE_USER;
                }
                auto codings = split_tokens(transfer_encoding_value);
                if (transfer_encoding_count > 1 || codings.size() != 1 || to_lower(codings[0]) != "chunked")
                {
                    reject_status = 400;
                    reject_body = "unsupported transfer-encoding";
                    return HPE_USER;
                }
            }
            if (content_length_count == 1)
            {
                if (!content_length_valid)
                {
                    reject_status = 400;
                    reject_body = "invalid content-length";
                    return HPE_USER;
                }
                if (request_limits.max_body_bytes > 0 && content_length_value > static_cast<std::uint64_t>(request_limits.max_body_bytes))
                {
                    reject_status = 413;
                    reject_body = "payload too large";
                    return HPE_USER;
                }
            }
            std::string expect = trim_ows(request_data.header("expect"));
            if (!expect.empty())
            {
                if (to_lower(expect) == "100-continue" && parser_ptr->http_major == 1 && parser_ptr->http_minor == 1)
                {
                    send_informational(100);
                }
                else
                {
                    reject_status = 417;
                    reject_body = "expectation failed";
                    return HPE_USER;
                }
            }
            body_expected = has_transfer_encoding || content_length_value > 0;
            if (body_expected)
            {
                auto conn = lock_connection();
                if (conn)
                {
                    auto limits = conn->current_tunables();
                    long ms = limits ? limits->body_timeout_ms : 30000;
                    ms = conn->cap_idle_timeout(ms);
                    conn->arm_phase_close_timer(ms);
                }
            }
            bool keep_alive = true;
            if (parser_ptr->http_major == 1 && parser_ptr->http_minor == 1)
            {
                keep_alive = !connection_close;
            }
            else
            {
                keep_alive = connection_keep_alive && !connection_close;
            }
            request_data.keep_alive = keep_alive;
            request_data.upgrade = has_upgrade && has_token(request_data.header("connection"), "upgrade");
            return 0;
        }

        int Http1Stream::on_body(const char* at, std::size_t len)
        {
            if (request_limits.max_body_bytes > 0 && request_data.body.size() + len > request_limits.max_body_bytes)
            {
                reject_status = 413;
                reject_body = "payload too large";
                return HPE_USER;
            }
            request_data.body.append(at, len);
            return 0;
        }

        int Http1Stream::on_message_complete(llhttp_t* parser_ptr)
        {
            finalize_header();
            request_data.method = llhttp_method_name(static_cast<llhttp_method_t>(parser_ptr->method));
            request_data.http_version.clear();
            request_data.http_version.push_back(static_cast<char>('0' + (parser_ptr->http_major % 10)));
            request_data.http_version.push_back('.');
            request_data.http_version.push_back(static_cast<char>('0' + (parser_ptr->http_minor % 10)));
            request_data.target = raw_url;
            std::string path_raw = raw_url;
            if (path_raw.rfind("http://", 0) == 0 || path_raw.rfind("https://", 0) == 0)
            {
                std::size_t scheme = path_raw.find("://") + 3;
                std::size_t slash = path_raw.find('/', scheme);
                path_raw = slash == std::string::npos ? "/" : path_raw.substr(slash);
            }
            std::size_t question = path_raw.find('?');
            if (question != std::string::npos)
            {
                request_data.query = path_raw.substr(question + 1);
                path_raw.erase(question);
            }
            if (path_raw.empty())
            {
                path_raw = "/";
            }
            if (!decode_path(path_raw, request_data.path))
            {
                reject_status = 400;
                reject_body = "invalid request target";
                return HPE_USER;
            }
            auto conn = lock_connection();
            if (conn && conn->stream)
            {
                request_data.remote_addr = conn->stream->peer_address();
                request_data.remote_port = conn->stream->peer_port();
                request_data.secure = conn->stream->using_tls();
            }
            if (conn)
            {
                conn->cancel_phase_timer();
            }
            cancel_handler_timer();
            dispatch_request();
            return request_data.upgrade ? 0 : HPE_PAUSED;
        }

        void Http1Stream::dispatch_request()
        {
            auto conn = lock_connection();
            if (!conn)
            {
                return;
            }
            auto core = conn->lock_server();
            if (!core)
            {
                send_simple_error(*conn, 503, "server unavailable");
                return;
            }
#if SELENITE_HTTP_HAS_ZLIB
            RuntimeCpuPool* pool = core->options.cpu_pool;
            if (pool != nullptr && pool->enabled())
            {
                int plan_reject_status = 0;
                std::string plan_reject_body;
                RequestDecodePlan plan = plan_request_decode(request_data, plan_reject_status, plan_reject_body);
                if (plan.action == RequestDecodeAction::gzip || plan.action == RequestDecodeAction::deflate)
                {
                    request_data.content_encoding = plan.coding;
                    const bool gzip = plan.action == RequestDecodeAction::gzip;
                    const std::size_t job_bytes = estimate_request_decode_job_bytes(request_data.body, gzip, request_limits.max_body_bytes);
                    if (pool->admit_job(job_bytes, core->options.effective_io_workers, pool->cpu_budget(), core->options.cpu_decode_offload_min_bytes)
                        && submit_request_decode_job(
                            std::static_pointer_cast<HttpStream>(shared_from_this()), request_data, plan.action == RequestDecodeAction::gzip,
                            request_limits.max_body_bytes, *pool))
                    {
                        waiting_response = true;
                        response_started = false;
                        response_finished = false;
                        return;
                    }
                    request_data.content_encoding.clear();
                }
            }
#endif
            int reject_status = 0;
            std::string reject_body;
            if (!decode_request_body(request_data, request_limits, reject_status, reject_body))
            {
                waiting_response = true;
                response_started = false;
                response_finished = false;
                HttpHeaderList reject_headers;
                reject_headers.emplace_back("content-type", "text/plain");
                exchange_send_internal(*conn, reject_status, reject_headers, reject_body);
                notify_request_dispatched(*conn);
                return;
            }
            dispatch_ready_request(*conn, core);
        }

        void Http1Stream::dispatch_ready_request(HttpConnection& conn, const std::shared_ptr<HttpServerCore>& core)
        {
            waiting_response = true;
            response_started = false;
            response_finished = false;
            auto self = std::static_pointer_cast<Http1Stream>(shared_from_this());
            arm_handler_timer(core->snapshot()->handler_timeout_ms, [self]() { self->handle_handler_timeout(); });
            try
            {
                core->handler(std::static_pointer_cast<HttpExchange>(shared_from_this()));
            }
            catch (const std::exception&)
            {
                exchange_send_internal(conn, 500, {}, "internal server error");
            }
            catch (...)
            {
                exchange_send_internal(conn, 500, {}, "internal server error");
            }
            notify_request_dispatched(conn);
        }

        void Http1Stream::complete_request_decode(RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size)
        {
            (void)compressed_size;
            auto conn = lock_connection();
            if (!conn || conn->is_closed() || closed.load() || !conn->is_stream_active(this))
            {
                return;
            }
            if (outcome == RequestDecodeOutcome::cancelled)
            {
                return;
            }
            auto core = conn->lock_server();
            if (!core)
            {
                send_simple_error(*conn, 503, "server unavailable");
                return;
            }
            if (outcome != RequestDecodeOutcome::ok)
            {
                waiting_response = true;
                response_started = false;
                response_finished = false;
                HttpHeaderList reject_headers;
                reject_headers.emplace_back("content-type", "text/plain");
                const int reject_status = outcome == RequestDecodeOutcome::too_large ? 413 : 400;
                const std::string reject_body = outcome == RequestDecodeOutcome::too_large ? "payload too large" : "malformed compressed body";
                exchange_send_internal(*conn, reject_status, reject_headers, reject_body);
                notify_request_dispatched(*conn);
                return;
            }
            request_data.body = std::move(decoded);
            dispatch_ready_request(*conn, core);
        }

        void Http1Stream::notify_request_dispatched(HttpConnection& conn)
        {
            if (!conn.is_closed() && waiting_response)
            {
                conn.notify_request_dispatched();
            }
        }

        void Http1Stream::exchange_send_internal(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body)
        {
            if (!started.exchange(true))
            {
                finished.store(true);
                handle_send_action(conn, status, headers, body);
            }
        }

        void Http1Stream::send_simple_error(HttpConnection& conn, int status, const std::string& body)
        {
            if (conn.is_closed() || response_started)
            {
                conn.close_now(true);
                return;
            }
            response_started = true;
            response_finished = true;
            close_after_response = true;
            suppress_body = false;
            started.store(true);
            finished.store(true);
            HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            headers.emplace_back("content-length", std::to_string(body.size()));
            headers.emplace_back("connection", "close");
            std::string out;
            out.reserve(128 + body.size());
            out += "HTTP/1.1 ";
            out += std::to_string(status);
            out += ' ';
            out += reason_phrase(status);
            out += "\r\n";
            for (const auto& header : headers)
            {
                out += header.first;
                out += ": ";
                out += header.second;
                out += "\r\n";
            }
            out += "\r\n";
            out += body;
            conn.append_output(std::move(out));
            finish_queued = true;
            conn.cancel_phase_timer();
            cancel_handler_timer();
        }

        void Http1Stream::send_informational(int status)
        {
            auto conn = lock_connection();
            if (!conn || conn->is_closed() || response_started)
            {
                return;
            }
            std::string out = "HTTP/1.1 ";
            out += std::to_string(status);
            out += ' ';
            out += reason_phrase(status);
            out += "\r\n\r\n";
            conn->append_output(std::move(out));
        }

        void Http1Stream::handle_handler_timeout()
        {
            auto conn = lock_connection();
            if (!conn || conn->is_closed())
            {
                return;
            }
            cancel_handler_timer();
            cancel_cpu();
            notify_timeout();
            if (!response_started)
            {
                started.store(true);
                finished.store(true);
                closed.store(true);
                close_after_response = true;
                response_started = true;
                response_finished = true;
                suppress_body = false;
                HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                headers.emplace_back("content-length", "15");
                headers.emplace_back("connection", "close");
                std::string out = "HTTP/1.1 504 Gateway Timeout\r\n";
                for (const auto& header : headers)
                {
                    out += header.first;
                    out += ": ";
                    out += header.second;
                    out += "\r\n";
                }
                out += "\r\n";
                out += "handler timeout";
                conn->append_output(std::move(out));
                conn->pending_write_done();
            }
            else
            {
                conn->close_now(true);
            }
        }

        void Http1Stream::handle_send_action(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || response_started)
            {
                closed.store(true);
                return;
            }
            response_started = true;
            response_finished = true;
            cancel_handler_timer();
            bool no_body_status = (status >= 100 && status < 200) || status == 204 || status == 304;
            bool is_head = request_data.method == "HEAD";
            suppress_body = no_body_status || is_head;
            bool has_content_length = false;
            bool has_transfer_encoding = false;
            bool has_connection = false;
            for (const auto& header : headers)
            {
                if (header_name_is(header.first, "content-length"))
                {
                    std::uint64_t parsed_length = 0;
                    if (parse_content_length(header.second, parsed_length))
                    {
                        has_content_length = true;
                    }
                }
                else if (header_name_is(header.first, "transfer-encoding"))
                {
                    has_transfer_encoding = true;
                }
                else if (header_name_is(header.first, "connection"))
                {
                    has_connection = true;
                    if (has_token(header.second, "close"))
                    {
                        close_after_response = true;
                    }
                }
            }
            if (!request_data.keep_alive || request_data.upgrade)
            {
                close_after_response = true;
            }
            std::string head = build_response_head(
                status, headers, has_content_length, has_transfer_encoding, has_connection, no_body_status ? 0 : body.size(), false);
            if (!suppress_body && !body.empty())
            {
                head.reserve(head.size() + body.size());
                head += body;
            }
            conn.append_output(std::move(head));
            conn.pending_write_done();
        }

        void Http1Stream::handle_start_stream_action(HttpConnection& conn, int status, const HttpHeaderList& headers)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || response_started)
            {
                closed.store(true);
                return;
            }
            handle_start_stream_impl(conn, status, headers);
        }

        void Http1Stream::handle_start_stream_impl(HttpConnection& conn, int status, const HttpHeaderList& headers)
        {
            response_started = true;
            bool no_body_status = (status >= 100 && status < 200) || status == 204 || status == 304;
            suppress_body = no_body_status || request_data.method == "HEAD";
            bool has_content_length = false;
            bool has_transfer_encoding = false;
            bool has_connection = false;
            for (const auto& header : headers)
            {
                if (header_name_is(header.first, "content-length"))
                {
                    std::uint64_t parsed_length = 0;
                    if (parse_content_length(header.second, parsed_length))
                    {
                        has_content_length = true;
                    }
                }
                else if (header_name_is(header.first, "transfer-encoding"))
                {
                    has_transfer_encoding = true;
                }
                else if (header_name_is(header.first, "connection"))
                {
                    has_connection = true;
                    if (has_token(header.second, "close"))
                    {
                        close_after_response = true;
                    }
                }
            }
            if (!request_data.keep_alive || request_data.upgrade)
            {
                close_after_response = true;
            }
            if (!has_content_length && !no_body_status)
            {
                if (request_data.http_version == "1.1")
                {
                    response_chunked = true;
                }
                else
                {
                    response_close_delimited = true;
                    close_after_response = true;
                }
            }
            std::string head = build_response_head(
                status, headers, has_content_length, has_transfer_encoding, has_connection, 0, response_chunked || response_close_delimited);
            conn.append_output(std::move(head));
        }

        std::string Http1Stream::build_response_head(
            int status, const HttpHeaderList& headers, bool has_content_length, bool has_transfer_encoding, bool has_connection,
            std::size_t body_length, bool streaming)
        {
            std::string out;
            std::size_t reserve = 96;
            for (const auto& header : headers)
            {
                reserve += header.first.size() + header.second.size() + 4;
            }
            out.reserve(reserve);
            out += "HTTP/1.1 ";
            out += std::to_string(status);
            out += ' ';
            out += reason_phrase(status);
            out += "\r\n";
            bool no_body_status = (status >= 100 && status < 200) || status == 204 || status == 304;
            for (const auto& header : headers)
            {
                out += header.first;
                out += ": ";
                out += header.second;
                out += "\r\n";
            }
            if (!no_body_status)
            {
                if (streaming)
                {
                    if (response_chunked && !has_transfer_encoding)
                    {
                        out += "Transfer-Encoding: chunked\r\n";
                    }
                }
                else if (!has_content_length && !has_transfer_encoding)
                {
                    out += "Content-Length: ";
                    out += std::to_string(body_length);
                    out += "\r\n";
                }
            }
            if (!has_connection)
            {
                if (close_after_response)
                {
                    out += "Connection: close\r\n";
                }
                else if (request_data.http_version == "1.0")
                {
                    out += "Connection: keep-alive\r\n";
                }
            }
            out += "\r\n";
            return out;
        }

        void Http1Stream::handle_write_chunk_action(HttpConnection& conn, std::string data)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || !response_started || response_finished)
            {
                return;
            }
            handle_write_chunk_impl(conn, std::move(data));
        }

        void Http1Stream::handle_write_chunk_impl(HttpConnection& conn, std::string data)
        {
            if (suppress_body || data.empty())
            {
                return;
            }
            if (response_chunked)
            {
                std::string prefix = to_hex(data.size());
                prefix += "\r\n";
                data.insert(0, prefix);
                data += "\r\n";
                conn.append_output(std::move(data));
            }
            else
            {
                conn.append_output(std::move(data));
            }
        }

        void Http1Stream::handle_finish_stream_action(HttpConnection& conn, const std::string& final_chunk)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || response_finished)
            {
                closed.store(true);
                return;
            }
            if (!response_started)
            {
                start_stream_from_exchange(conn);
            }
            if (!response_started)
            {
                return;
            }
            if (!final_chunk.empty() && !suppress_body)
            {
                handle_write_chunk_impl(conn, final_chunk);
            }
            response_finished = true;
            cancel_handler_timer();
            if (response_chunked && !suppress_body)
            {
                conn.append_output("0\r\n\r\n");
            }
            conn.pending_write_done();
        }

        void Http1Stream::start_stream_from_exchange(HttpConnection& conn)
        {
            if (response_started)
            {
                return;
            }
            HttpHeaderList empty;
            handle_start_stream_action(conn, 200, empty);
        }

        void Http1Stream::handle_upgrade_action(
            HttpConnection& conn, const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || response_started)
            {
                closed.store(true);
                return;
            }
            response_started = true;
            response_finished = true;
            cancel_handler_timer();
            upgrade_queued = true;
            upgrade_protocol = subprotocol;
            upgrade_headers = extra_headers;
            upgrade_handler = std::move(on_upgraded);
            std::string output = "HTTP/1.1 101 Switching Protocols\r\n";
            output += "Upgrade: websocket\r\n";
            output += "Connection: Upgrade\r\n";
            for (const auto& header : extra_headers)
            {
                output += header.first;
                output += ": ";
                output += header.second;
                output += "\r\n";
            }
            if (!upgrade_protocol.empty())
            {
                output += "Sec-WebSocket-Protocol: ";
                output += upgrade_protocol;
                output += "\r\n";
            }
            output += "\r\n";
            conn.append_output(std::move(output));
            conn.pending_write_done();
        }

        std::string Http1Stream::to_hex(std::size_t value)
        {
            static const char hex[] = "0123456789abcdef";
            std::string out;
            if (value == 0)
            {
                out.push_back('0');
                return out;
            }
            char buffer[32];
            std::size_t count = 0;
            while (value > 0 && count < sizeof(buffer))
            {
                buffer[count++] = hex[value & 0x0F];
                value >>= 4;
            }
            out.reserve(count);
            while (count > 0)
            {
                out.push_back(buffer[--count]);
            }
            return out;
        }
    } // namespace http_detail
} // namespace selenite
