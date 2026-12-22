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

#if defined(SELENITE_ENABLE_BROTLI) && SELENITE_ENABLE_BROTLI
    #define SELENITE_HTTP_HAS_BROTLI 1
    #include <brotli/encode.h>
#else
    #define SELENITE_HTTP_HAS_BROTLI 0
#endif

#if defined(SELENITE_ENABLE_ZSTD) && SELENITE_ENABLE_ZSTD
    #define SELENITE_HTTP_HAS_ZSTD 1
    #include <zstd.h>
#else
    #define SELENITE_HTTP_HAS_ZSTD 0
#endif

namespace selenite
{
    namespace http_detail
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

        bool response_compression_available()
        {
            return SELENITE_HTTP_HAS_ZLIB != 0 || SELENITE_HTTP_HAS_BROTLI != 0 || SELENITE_HTTP_HAS_ZSTD != 0;
        }

        bool compression_codec_available(CompressionCodec codec)
        {
            switch (codec)
            {
                case CompressionCodec::gzip:
                case CompressionCodec::deflate:
                    return SELENITE_HTTP_HAS_ZLIB != 0;
                case CompressionCodec::brotli:
                    return SELENITE_HTTP_HAS_BROTLI != 0;
                case CompressionCodec::zstd:
                    return SELENITE_HTTP_HAS_ZSTD != 0;
                default:
                    return false;
            }
        }

        const char* compression_encoding_name(CompressionCodec codec)
        {
            switch (codec)
            {
                case CompressionCodec::gzip:
                    return "gzip";
                case CompressionCodec::deflate:
                    return "deflate";
                case CompressionCodec::brotli:
                    return "br";
                case CompressionCodec::zstd:
                    return "zstd";
                default:
                    return "";
            }
        }

        struct AcceptEncoding
        {
            bool header_present = false;
            bool not_acceptable = false;
            CompressionCodec codec = CompressionCodec::none;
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
            double brotli_q = compression_codec_available(CompressionCodec::brotli) ? lookup("br", 0.0) : 0.0;
            double zstd_q = compression_codec_available(CompressionCodec::zstd) ? lookup("zstd", 0.0) : 0.0;
            double gzip_q = compression_codec_available(CompressionCodec::gzip) ? lookup("gzip", 0.0) : 0.0;
            double deflate_q = compression_codec_available(CompressionCodec::deflate) ? lookup("deflate", 0.0) : 0.0;
            double best_q = 0.0;
            auto consider = [&](CompressionCodec codec, double quality) {
                if (quality > 0.0 && quality > best_q)
                {
                    best_q = quality;
                    result.codec = codec;
                }
            };
            consider(CompressionCodec::brotli, brotli_q);
            consider(CompressionCodec::zstd, zstd_q);
            consider(CompressionCodec::gzip, gzip_q);
            consider(CompressionCodec::deflate, deflate_q);
            if (identity_q <= 0.0 && result.codec == CompressionCodec::none)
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

        CompressionPlan plan_response_compression(
            const HttpRequest& request, int status, const HttpHeaderList& headers, const HttpServerTunables& options, bool streaming,
            std::size_t body_size)
        {
            CompressionPlan plan;
            plan.headers = headers;
            if (!options.compression || !response_compression_available() || no_body_status(status) || request.method == "HEAD")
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
            if (accept.codec == CompressionCodec::none)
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
            plan.codec = accept.codec;
            remove_headers(plan.headers, "content-length");
            plan.headers.emplace_back("content-encoding", compression_encoding_name(plan.codec));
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

        struct HttpCompressionState
        {
            CompressionCodec codec = CompressionCodec::none;
#if SELENITE_HTTP_HAS_ZLIB
            z_stream stream{};
            bool initialized = false;
#endif
#if SELENITE_HTTP_HAS_BROTLI
            BrotliEncoderState* brotli = nullptr;
#endif
#if SELENITE_HTTP_HAS_ZSTD
            ZSTD_CCtx* zstd = nullptr;
#endif

            ~HttpCompressionState()
            {
#if SELENITE_HTTP_HAS_ZLIB
                if (initialized)
                {
                    deflateEnd(&stream);
                }
#endif
#if SELENITE_HTTP_HAS_BROTLI
                if (brotli != nullptr)
                {
                    BrotliEncoderDestroyInstance(brotli);
                }
#endif
#if SELENITE_HTTP_HAS_ZSTD
                if (zstd != nullptr)
                {
                    ZSTD_freeCCtx(zstd);
                }
#endif
            }
        };

        bool init_compression_state(HttpCompressionState& state, CompressionCodec codec)
        {
            state.codec = codec;
            switch (codec)
            {
                case CompressionCodec::gzip:
                case CompressionCodec::deflate:
#if SELENITE_HTTP_HAS_ZLIB
                {
                    std::memset(&state.stream, 0, sizeof(state.stream));
                    const bool gzip = codec == CompressionCodec::gzip;
                    int window_bits = gzip ? (15 + 16) : 15;
                    int rc = deflateInit2(&state.stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
                    if (rc != Z_OK)
                    {
                        return false;
                    }
                    state.initialized = true;
                    return true;
                }
#else
                    return false;
#endif
                case CompressionCodec::brotli:
#if SELENITE_HTTP_HAS_BROTLI
                {
                    state.brotli = BrotliEncoderCreateInstance(nullptr, nullptr, nullptr);
                    if (state.brotli == nullptr)
                    {
                        return false;
                    }
                    if (BrotliEncoderSetParameter(state.brotli, BROTLI_PARAM_QUALITY, 4) == BROTLI_FALSE)
                    {
                        BrotliEncoderDestroyInstance(state.brotli);
                        state.brotli = nullptr;
                        return false;
                    }
                    return true;
                }
#else
                    return false;
#endif
                case CompressionCodec::zstd:
#if SELENITE_HTTP_HAS_ZSTD
                {
                    state.zstd = ZSTD_createCCtx();
                    if (state.zstd == nullptr)
                    {
                        return false;
                    }
                    if (ZSTD_isError(ZSTD_initCStream(state.zstd, 3)) != 0)
                    {
                        ZSTD_freeCCtx(state.zstd);
                        state.zstd = nullptr;
                        return false;
                    }
                    return true;
                }
#else
                    return false;
#endif
                default:
                    return false;
            }
        }

#if SELENITE_HTTP_HAS_ZLIB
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
#endif

#if SELENITE_HTTP_HAS_BROTLI
        bool run_brotli(
            HttpCompressionState& state, const std::string& input, bool finish, std::string& out,
            const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
        {
            out.clear();
            const uint8_t* next_in = reinterpret_cast<const uint8_t*>(input.data());
            std::size_t available_in = input.size();
            unsigned char buffer[16384];
            const BrotliEncoderOperation operation = finish ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_FLUSH;
            for (;;)
            {
                if (cancel && cancel->is_cancelled())
                {
                    return false;
                }
                std::size_t available_out = sizeof(buffer);
                uint8_t* next_out = buffer;
                std::size_t total_out = 0;
                if (BrotliEncoderCompressStream(state.brotli, operation, &available_in, &next_in, &available_out, &next_out, &total_out)
                    == BROTLI_FALSE)
                {
                    return false;
                }
                const std::size_t produced = sizeof(buffer) - available_out;
                if (produced > 0)
                {
                    out.append(reinterpret_cast<char*>(buffer), produced);
                }
                if (finish)
                {
                    if (BrotliEncoderIsFinished(state.brotli) != BROTLI_FALSE)
                    {
                        return true;
                    }
                    if (produced == 0 && available_in == 0 && BrotliEncoderHasMoreOutput(state.brotli) == BROTLI_FALSE)
                    {
                        return false;
                    }
                }
                else if (available_in == 0 && BrotliEncoderHasMoreOutput(state.brotli) == BROTLI_FALSE)
                {
                    return true;
                }
            }
        }
#endif

#if SELENITE_HTTP_HAS_ZSTD
        bool run_zstd(
            HttpCompressionState& state, const std::string& input, bool finish, std::string& out,
            const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
        {
            out.clear();
            ZSTD_inBuffer in{ input.data(), input.size(), 0 };
            unsigned char buffer[16384];
            const ZSTD_EndDirective operation = finish ? ZSTD_e_end : ZSTD_e_flush;
            for (;;)
            {
                if (cancel && cancel->is_cancelled())
                {
                    return false;
                }
                ZSTD_outBuffer output{ buffer, sizeof(buffer), 0 };
                const std::size_t remaining = ZSTD_compressStream2(state.zstd, &output, &in, operation);
                if (ZSTD_isError(remaining))
                {
                    return false;
                }
                if (output.pos > 0)
                {
                    out.append(reinterpret_cast<char*>(buffer), output.pos);
                }
                if (remaining == 0 && in.pos == in.size)
                {
                    return true;
                }
                if (output.pos == 0 && in.pos == in.size)
                {
                    return false;
                }
            }
        }
#endif

        bool run_compression(
            HttpCompressionState& state, const std::string& input, bool finish, std::string& out,
            const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
        {
            switch (state.codec)
            {
                case CompressionCodec::gzip:
                case CompressionCodec::deflate:
#if SELENITE_HTTP_HAS_ZLIB
                    return run_deflate(state.stream, input, finish ? Z_FINISH : Z_SYNC_FLUSH, out, cancel);
#else
                    return false;
#endif
                case CompressionCodec::brotli:
#if SELENITE_HTTP_HAS_BROTLI
                    return run_brotli(state, input, finish, out, cancel);
#else
                    return false;
#endif
                case CompressionCodec::zstd:
#if SELENITE_HTTP_HAS_ZSTD
                    return run_zstd(state, input, finish, out, cancel);
#else
                    return false;
#endif
                default:
                    return false;
            }
        }

#if SELENITE_HTTP_HAS_ZLIB
        struct ReusableDeflate
        {
            z_stream stream{};
            int window_bits = 0;
            bool initialized = false;

            ~ReusableDeflate()
            {
                if (initialized)
                {
                    deflateEnd(&stream);
                }
            }
        };
#endif

        bool compress_buffer(CompressionCodec codec, const std::string& input, std::string& out, const std::shared_ptr<RuntimeCpuCancel>& cancel)
        {
            out.clear();
#if SELENITE_HTTP_HAS_ZLIB
            if (codec == CompressionCodec::gzip || codec == CompressionCodec::deflate)
            {
                thread_local ReusableDeflate cache;
                const int window_bits = codec == CompressionCodec::gzip ? (15 + 16) : 15;
                if (!cache.initialized || cache.window_bits != window_bits)
                {
                    if (cache.initialized)
                    {
                        deflateEnd(&cache.stream);
                        cache.initialized = false;
                    }
                    std::memset(&cache.stream, 0, sizeof(cache.stream));
                    if (deflateInit2(&cache.stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK)
                    {
                        return false;
                    }
                    cache.window_bits = window_bits;
                    cache.initialized = true;
                }
                else if (deflateReset(&cache.stream) != Z_OK)
                {
                    return false;
                }
                cache.stream.next_in = nullptr;
                cache.stream.avail_in = 0;
                cache.stream.next_out = nullptr;
                cache.stream.avail_out = 0;
                bool ok = run_deflate(cache.stream, input, Z_FINISH, out, cancel);
                if (!ok)
                {
                    out.clear();
                }
                return ok;
            }
#endif
            HttpCompressionState state;
            if (!init_compression_state(state, codec))
            {
                return false;
            }
            bool ok = run_compression(state, input, true, out, cancel);
            if (!ok)
            {
                out.clear();
            }
            return ok;
        }

#if SELENITE_HTTP_HAS_ZLIB
        enum class InflateResult
        {
            ok,
            malformed,
            too_large,
            cancelled
        };

        struct ReusableInflate
        {
            z_stream stream{};
            int window_bits = 0;
            bool initialized = false;

            ~ReusableInflate()
            {
                if (initialized)
                {
                    inflateEnd(&stream);
                }
            }
        };

        InflateResult inflate_buffer(
            const std::string& input, bool gzip, std::size_t cap, std::string& out, const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr)
        {
            out.clear();
            thread_local ReusableInflate cache;
            const int window_bits = gzip ? (15 + 16) : 15;
            if (!cache.initialized || cache.window_bits != window_bits)
            {
                if (cache.initialized)
                {
                    inflateEnd(&cache.stream);
                    cache.initialized = false;
                }
                std::memset(&cache.stream, 0, sizeof(cache.stream));
                if (inflateInit2(&cache.stream, window_bits) != Z_OK)
                {
                    return InflateResult::malformed;
                }
                cache.window_bits = window_bits;
                cache.initialized = true;
            }
            else if (inflateReset(&cache.stream) != Z_OK)
            {
                return InflateResult::malformed;
            }
            z_stream& stream = cache.stream;
            stream.next_in = nullptr;
            stream.avail_in = 0;
            stream.next_out = nullptr;
            stream.avail_out = 0;
            if (gzip && input.size() >= 4)
            {
                const unsigned char* tail = reinterpret_cast<const unsigned char*>(input.data() + input.size() - 4);
                const std::size_t isize = static_cast<std::size_t>(tail[0]) | (static_cast<std::size_t>(tail[1]) << 8)
                    | (static_cast<std::size_t>(tail[2]) << 16) | (static_cast<std::size_t>(tail[3]) << 24);
                std::size_t hint = isize;
                if (cap > 0 && hint > cap)
                {
                    hint = cap;
                }
                const std::size_t ratio_limit = input.size() <= (std::numeric_limits<std::size_t>::max() - 1024) / 1024
                    ? input.size() * 1024 + 1024
                    : std::numeric_limits<std::size_t>::max();
                if (hint > ratio_limit)
                {
                    hint = ratio_limit;
                }
                if (hint > 0)
                {
                    out.reserve(hint);
                }
            }
            std::size_t offset = 0;
            const std::size_t total = input.size();
            unsigned char buffer[16384];
            bool finished = false;
            for (;;)
            {
                if (cancel && cancel->is_cancelled())
                {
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
                    return InflateResult::malformed;
                }
                std::size_t produced = sizeof(buffer) - stream.avail_out;
                if (produced > 0)
                {
                    if (cap > 0 && (out.size() >= cap || produced > cap - out.size()))
                    {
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
                            return InflateResult::malformed;
                        }
                        if (inflateReset(&stream) != Z_OK)
                        {
                            return InflateResult::malformed;
                        }
                        continue;
                    }
                    finished = true;
                    break;
                }
                if (rc == Z_BUF_ERROR)
                {
                    return InflateResult::malformed;
                }
                if (stream.avail_in == 0 && offset >= total && produced < sizeof(buffer))
                {
                    return InflateResult::malformed;
                }
            }
            if (!finished)
            {
                out.clear();
                return InflateResult::malformed;
            }
            return InflateResult::ok;
        }
#endif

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
                    const bool ok = run_compression(*state, input, finish, output, cancel);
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
                CompressionCodec codec, RuntimeCpuPool* pool_ptr, std::size_t io, std::size_t budget, std::size_t min_bytes, std::size_t max_bytes)
                : pool(pool_ptr)
                , io_workers(io)
                , cpu_budget(budget)
                , min_chunk_bytes(min_bytes)
                , max_queued_bytes(max_bytes > 0 ? max_bytes : kStreamMaxQueuedBytes)
            {
                auto created = std::make_unique<HttpCompressionState>();
                if (init_compression_state(*created, codec))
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
                    if (!run_compression(*state, item.input, item.finish, output, nullptr))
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
                    if (!run_compression(*state, data, false, output, nullptr))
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
                    if (!run_compression(*state, final_chunk, true, output, nullptr))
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

        bool setup_stream_compression(
            HttpStream& stream, CompressionCodec codec, RuntimeCpuPool* pool, std::size_t io_workers, std::size_t cpu_budget,
            std::size_t min_chunk_bytes, std::size_t max_queued_bytes)
        {
            auto pipeline = std::make_shared<StreamCompressionPipeline>(codec, pool, io_workers, cpu_budget, min_chunk_bytes, max_queued_bytes);
            if (!pipeline->initialized)
            {
                return false;
            }
            stream.compression_pipeline = std::move(pipeline);
            stream.mark_drain_notify_needed();
            return true;
        }

        StreamCompressionResult stream_compression_write(HttpStream& stream, const std::string& data)
        {
            if (!stream.compression_pipeline)
            {
                return StreamCompressionResult::error;
            }
            const StreamCompressionPipeline::Outcome outcome = stream.compression_pipeline->write_chunk(stream, data);
            if (outcome == StreamCompressionPipeline::Outcome::ok)
            {
                return StreamCompressionResult::ok;
            }
            if (outcome == StreamCompressionPipeline::Outcome::queue_full)
            {
                return StreamCompressionResult::queue_full;
            }
            return StreamCompressionResult::error;
        }

        StreamCompressionResult stream_compression_finish(HttpStream& stream, const std::string& final_chunk)
        {
            if (!stream.compression_pipeline)
            {
                return StreamCompressionResult::error;
            }
            const StreamCompressionPipeline::Outcome outcome = stream.compression_pipeline->finish_stream(stream, final_chunk);
            if (outcome == StreamCompressionPipeline::Outcome::ok)
            {
                return StreamCompressionResult::ok;
            }
            if (outcome == StreamCompressionPipeline::Outcome::queue_full)
            {
                return StreamCompressionResult::queue_full;
            }
            return StreamCompressionResult::error;
        }

        void stream_compression_cancel(HttpStream& stream)
        {
            if (stream.compression_pipeline)
            {
                stream.compression_pipeline->cancel();
            }
        }

        std::size_t HttpStream::pipeline_pending_bytes() const
        {
            if (compression_pipeline)
            {
                return compression_pipeline->pending_bytes();
            }
            return 0;
        }

        void HttpStream::pipeline_abort_if_error()
        {
            bool has_error = false;
            if (compression_pipeline)
            {
                has_error = compression_pipeline->has_error();
            }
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
            if (compression_pipeline)
            {
                compression_pipeline->flush_on_shard(*this);
                if (compression_pipeline->has_error())
                {
                    pipeline_abort_if_error();
                    return;
                }
            }
            notify_drain_callback_only();
        }

        void HttpStream::pipeline_complete_job(
            std::uint64_t seq, std::size_t reservation, bool finish, std::unique_ptr<HttpCompressionState> state, std::string output, bool ok)
        {
            if (closed.load())
            {
                return;
            }
            if (!compression_pipeline)
            {
                return;
            }
            compression_pipeline->complete_job(*this, seq, reservation, finish, std::move(state), std::move(output), ok);
            pipeline_flush_on_shard();
        }

    } // namespace http_detail
} // namespace selenite
