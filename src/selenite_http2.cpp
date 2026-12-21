#include "selenite_http2.hpp"
#include "selenite_io_pool.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
    #define SELENITE_HTTP_HAS_ZLIB 1
#else
    #define SELENITE_HTTP_HAS_ZLIB 0
#endif

namespace selenite
{
    namespace http_detail
    {
#if SELENITE_ENABLE_HTTP2
        namespace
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

            bool valid_lower_header_name(const std::string& name)
            {
                if (name.empty())
                {
                    return false;
                }
                for (unsigned char c : name)
                {
                    if (c >= 'A' && c <= 'Z')
                    {
                        return false;
                    }
                    if (!token_char(c))
                    {
                        return false;
                    }
                }
                return true;
            }

            bool normalize_header_name(const std::string& name, std::string& out)
            {
                out.clear();
                out.reserve(name.size());
                if (name.empty())
                {
                    return false;
                }
                for (unsigned char c : name)
                {
                    if (c >= 'A' && c <= 'Z')
                    {
                        out.push_back(static_cast<char>(c - 'A' + 'a'));
                        continue;
                    }
                    if (!token_char(c))
                    {
                        return false;
                    }
                    out.push_back(static_cast<char>(c));
                }
                return true;
            }

            bool valid_field_value(const std::string& value, bool reject_edge_whitespace)
            {
                if (reject_edge_whitespace && !value.empty())
                {
                    char first = value.front();
                    char last = value.back();
                    if (first == ' ' || first == '\t' || last == ' ' || last == '\t')
                    {
                        return false;
                    }
                }
                for (unsigned char c : value)
                {
                    if (c == 0 || c == '\r' || c == '\n' || c == 0x7f)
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

            bool valid_method_token(const std::string& method)
            {
                if (method.empty())
                {
                    return false;
                }
                for (unsigned char c : method)
                {
                    if (!token_char(c))
                    {
                        return false;
                    }
                }
                return true;
            }

            bool valid_scheme(const std::string& scheme)
            {
                if (scheme.empty())
                {
                    return false;
                }
                for (unsigned char c : scheme)
                {
                    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))
                    {
                        return false;
                    }
                }
                return true;
            }

            bool forbidden_request_header(const std::string& name)
            {
                return name == "connection" || name == "keep-alive" || name == "proxy-connection" || name == "transfer-encoding" || name == "upgrade";
            }

            bool forbidden_response_header(const std::string& name)
            {
                return name == "connection" || name == "keep-alive" || name == "proxy-connection" || name == "transfer-encoding" || name == "upgrade";
            }

            bool no_body_status(int status)
            {
                return (status >= 100 && status < 200) || status == 204 || status == 304;
            }

            constexpr std::size_t kHttp2ConnectionBufferFloor = 16 * 1024 * 1024;
            constexpr std::uint32_t kHttp2LocalStreamWindow = 256 * 1024;
            constexpr std::int32_t kHttp2LocalConnectionWindow = 1024 * 1024;
            constexpr long kHttp2StreamOpenWindowMs = 1000;

            std::size_t saturating_mul(std::size_t a, std::size_t b)
            {
                if (a == 0 || b == 0)
                {
                    return 0;
                }
                if (a > std::numeric_limits<std::size_t>::max() / b)
                {
                    return std::numeric_limits<std::size_t>::max();
                }
                return a * b;
            }
        } // namespace

        Http2Stream::Http2Stream(std::weak_ptr<HttpConnection> conn, asio::io_context& io, std::int32_t id, std::weak_ptr<Http2Connection> proto)
            : HttpStream(std::move(conn), io, HttpRequest())
            , stream_id(id)
            , protocol(std::move(proto))
        {
        }

        const HttpRequest& Http2Stream::request() const
        {
            return request_data;
        }

        void Http2Stream::release_outbound_bytes()
        {
            std::size_t remaining = buffered_out_bytes.exchange(0);
            if (remaining > 0)
            {
                if (auto proto = protocol.lock())
                {
                    proto->release_total_buffered(remaining);
                }
            }
        }

        void Http2Stream::reset_outbound()
        {
            out_chunks.clear();
            out_offset = 0;
            release_outbound_bytes();
            out_eof = true;
            data_deferred = false;
        }

        void Http2Stream::append_outbound_reserved(const std::string& data)
        {
            if (data.empty())
            {
                return;
            }
            out_chunks.push_back(data);
        }

        void Http2Stream::append_outbound_unreserved(const std::string& data)
        {
            if (data.empty())
            {
                return;
            }
            buffered_out_bytes.fetch_add(data.size());
            if (auto proto = protocol.lock())
            {
                proto->add_total_buffered(data.size());
            }
            out_chunks.push_back(data);
        }

        std::size_t Http2Stream::pending_write_bytes() const
        {
            auto conn = connection.lock();
            std::size_t conn_pending = conn ? conn->pending_write_bytes.load() : 0;
            return conn_pending + buffered_out_bytes.load() + pipeline_pending_bytes();
        }

        bool Http2Stream::is_drain_ready() const
        {
            if (auto proto = protocol.lock())
            {
                return proto->stream_drain_ready(*this);
            }
            return true;
        }

        bool Http2Stream::drain_resume_ready() const
        {
            if (auto proto = protocol.lock())
            {
                return proto->stream_drain_resume_ready(*this);
            }
            return true;
        }

        std::size_t Http2Stream::tunnel_write_available() const
        {
            auto proto = protocol.lock();
            return proto ? proto->stream_write_available(*this) : 0;
        }

        bool Http2Stream::tunnel_write_ready(std::size_t bytes) const
        {
            return tunnel_write_available() >= bytes;
        }

        bool Http2Stream::tunnel_open() const
        {
            return tunnel.load() && !tunnel_closed.load() && !closed.load();
        }

        void Http2Stream::notify_drain()
        {
            std::function<void()> callback;
            {
                std::lock_guard<std::mutex> lock(tunnel_mutex);
                if (tunnel.load() && !tunnel_closed.load() && tunnel_drain_callback && tunnel_write_ready(tunnel_drain_bytes))
                {
                    callback = std::move(tunnel_drain_callback);
                    tunnel_drain_callback = nullptr;
                    tunnel_drain_bytes = 0;
                }
            }
            if (callback)
            {
                callback();
            }
            HttpStream::notify_drain();
        }

        void Http2Stream::tunnel_push_data(const std::uint8_t* data, std::size_t len)
        {
            if (len == 0)
            {
                return;
            }
            std::function<void(const asio::error_code&, std::size_t)> handler;
            std::size_t copied = 0;
            {
                std::lock_guard<std::mutex> lock(tunnel_mutex);
                if (!tunnel.load() || tunnel_closed.load())
                {
                    return;
                }
                if (tunnel_read_handler && tunnel_read_buffer.size() > 0)
                {
                    copied = std::min(len, tunnel_read_buffer.size());
                    std::memcpy(tunnel_read_buffer.data(), data, copied);
                    handler = std::move(tunnel_read_handler);
                    tunnel_read_buffer = asio::mutable_buffer();
                    if (copied < len)
                    {
                        tunnel_read_chunks.emplace_back(reinterpret_cast<const char*>(data + copied), len - copied);
                    }
                }
                else
                {
                    tunnel_read_chunks.emplace_back(reinterpret_cast<const char*>(data), len);
                }
            }
            if (handler)
            {
                asio::post(*stream_io, [handler = std::move(handler), copied]() mutable { handler(asio::error_code(), copied); });
            }
        }

        void Http2Stream::tunnel_notify_eof()
        {
            std::function<void(const asio::error_code&, std::size_t)> handler;
            {
                std::lock_guard<std::mutex> lock(tunnel_mutex);
                if (tunnel_closed.load())
                {
                    return;
                }
                tunnel_remote_eof = true;
                if (tunnel_read_handler && tunnel_read_chunks.empty())
                {
                    handler = std::move(tunnel_read_handler);
                    tunnel_read_buffer = asio::mutable_buffer();
                }
            }
            if (handler)
            {
                asio::post(*stream_io, [handler = std::move(handler)]() mutable { handler(asio::error::eof, 0); });
            }
        }

        void Http2Stream::tunnel_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
        {
            std::function<void(const asio::error_code&, std::size_t)> complete;
            asio::error_code ec;
            std::size_t bytes = 0;
            {
                std::lock_guard<std::mutex> lock(tunnel_mutex);
                if (tunnel_closed.load())
                {
                    ec = asio::error::operation_aborted;
                    complete = std::move(handler);
                }
                else if (buffer.size() == 0)
                {
                    complete = std::move(handler);
                }
                else
                {
                    while (!tunnel_read_chunks.empty() && bytes < buffer.size())
                    {
                        std::string& chunk = tunnel_read_chunks.front();
                        std::size_t available = chunk.size() - tunnel_read_offset;
                        std::size_t take = std::min(available, buffer.size() - bytes);
                        std::memcpy(static_cast<char*>(buffer.data()) + bytes, chunk.data() + tunnel_read_offset, take);
                        bytes += take;
                        tunnel_read_offset += take;
                        if (tunnel_read_offset == chunk.size())
                        {
                            tunnel_read_chunks.pop_front();
                            tunnel_read_offset = 0;
                        }
                    }
                    if (bytes > 0)
                    {
                        complete = std::move(handler);
                    }
                    else if (tunnel_remote_eof)
                    {
                        ec = asio::error::eof;
                        complete = std::move(handler);
                    }
                    else
                    {
                        tunnel_read_buffer = buffer;
                        tunnel_read_handler = std::move(handler);
                        return;
                    }
                }
            }
            asio::post(*stream_io, [complete = std::move(complete), ec, bytes]() mutable { complete(ec, bytes); });
        }

        bool Http2Stream::tunnel_write(const std::string& data)
        {
            if (data.empty())
            {
                return true;
            }
            if (!tunnel_open())
            {
                return false;
            }
            return queue_write_chunk(data);
        }

        void Http2Stream::tunnel_set_drain_callback(std::size_t bytes, std::function<void()> callback)
        {
            bool call_now = false;
            {
                std::lock_guard<std::mutex> lock(tunnel_mutex);
                if (!tunnel.load() || tunnel_closed.load() || tunnel_write_ready(bytes))
                {
                    call_now = true;
                }
                else
                {
                    tunnel_drain_bytes = bytes;
                    tunnel_drain_callback = std::move(callback);
                }
            }
            if (call_now && callback)
            {
                callback();
            }
        }

        void Http2Stream::tunnel_finish()
        {
            if (!tunnel.load())
            {
                return;
            }
            auto conn = connection.lock();
            if (!conn)
            {
                return;
            }
            auto self = std::static_pointer_cast<Http2Stream>(shared_from_this());
            conn->post_action([self](HttpConnection& c) { self->handle_finish_stream_action(c, std::string()); });
        }

        void Http2Stream::tunnel_fail_reads()
        {
            std::function<void(const asio::error_code&, std::size_t)> handler;
            {
                std::lock_guard<std::mutex> lock(tunnel_mutex);
                tunnel_closed.store(true);
                tunnel_read_chunks.clear();
                tunnel_read_offset = 0;
                tunnel_read_buffer = asio::mutable_buffer();
                handler = std::move(tunnel_read_handler);
                tunnel_drain_callback = nullptr;
                tunnel_drain_bytes = 0;
            }
            if (handler)
            {
                asio::post(*stream_io, [handler = std::move(handler)]() mutable { handler(asio::error::operation_aborted, 0); });
            }
        }

        bool Http2Stream::queue_write_chunk(const std::string& data)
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
            auto proto = protocol.lock();
            if (!proto)
            {
                closed.store(true);
                return false;
            }
            if (!proto->try_reserve_stream_write(*this, data.size()))
            {
                return false;
            }
            auto self = std::static_pointer_cast<Http2Stream>(shared_from_this());
            conn->post_action([self, data](HttpConnection& c) mutable { self->handle_write_chunk_action(c, std::move(data)); });
            return true;
        }

        bool Http2Stream::upgrade_websocket(const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded)
        {
            if (!request_data.extended_connect)
            {
                return false;
            }
            return HttpStream::upgrade_websocket(subprotocol, extra_headers, std::move(on_upgraded));
        }

        void Http2Stream::add_header(
            const std::uint8_t* name, std::size_t namelen, const std::uint8_t* value, std::size_t valuelen, const HttpServerTunables& limits)
        {
            if (headers_complete || reject_set || header_invalid)
            {
                return;
            }
            ++header_count;
            if (limits.max_headers > 0 && header_count > limits.max_headers)
            {
                reject_set = true;
                reject_status = 431;
                reject_body = "too many headers";
                return;
            }
            if (limits.max_header_name_bytes > 0 && namelen > limits.max_header_name_bytes)
            {
                reject_set = true;
                reject_status = 431;
                reject_body = "request header name too large";
                return;
            }
            const bool is_path = namelen == 5 && std::memcmp(name, ":path", 5) == 0;
            if (is_path)
            {
                if (limits.max_url_bytes > 0 && valuelen > limits.max_url_bytes)
                {
                    reject_set = true;
                    reject_status = 414;
                    reject_body = "uri too long";
                    return;
                }
            }
            else if (limits.max_header_value_bytes > 0 && valuelen > limits.max_header_value_bytes)
            {
                reject_set = true;
                reject_status = 431;
                reject_body = "request header value too large";
                return;
            }
            header_list_size += namelen + valuelen + 32;
            if (limits.max_header_list_size > 0 && header_list_size > limits.max_header_list_size)
            {
                reject_set = true;
                reject_status = 431;
                reject_body = "request headers too large";
                return;
            }
            header_bytes += namelen + valuelen;
            if (limits.max_header_bytes > 0 && header_bytes > limits.max_header_bytes)
            {
                reject_set = true;
                reject_status = 431;
                reject_body = "request headers too large";
                return;
            }
            std::string hname(reinterpret_cast<const char*>(name), namelen);
            std::string hvalue(reinterpret_cast<const char*>(value), valuelen);
            if (hname.empty())
            {
                header_invalid = true;
                return;
            }
            if (hname.front() == ':')
            {
                if (seen_regular)
                {
                    header_invalid = true;
                    return;
                }
                if (!valid_field_value(hvalue, true))
                {
                    header_invalid = true;
                    return;
                }
                if (hname == ":method")
                {
                    if (has_method)
                    {
                        header_invalid = true;
                        return;
                    }
                    has_method = true;
                    method_value = std::move(hvalue);
                }
                else if (hname == ":scheme")
                {
                    if (has_scheme)
                    {
                        header_invalid = true;
                        return;
                    }
                    has_scheme = true;
                    scheme_value = std::move(hvalue);
                }
                else if (hname == ":path")
                {
                    if (has_path)
                    {
                        header_invalid = true;
                        return;
                    }
                    has_path = true;
                    path_value = std::move(hvalue);
                }
                else if (hname == ":authority")
                {
                    if (has_authority)
                    {
                        header_invalid = true;
                        return;
                    }
                    has_authority = true;
                    authority_value = std::move(hvalue);
                }
                else if (hname == ":protocol")
                {
                    if (has_protocol)
                    {
                        header_invalid = true;
                        return;
                    }
                    has_protocol = true;
                    protocol_value = std::move(hvalue);
                }
                else
                {
                    header_invalid = true;
                }
                return;
            }
            seen_regular = true;
            if (!valid_lower_header_name(hname) || !valid_field_value(hvalue, true))
            {
                header_invalid = true;
                return;
            }
            if (forbidden_request_header(hname))
            {
                forbidden_header = true;
                if (hname == "upgrade" && has_token(hvalue, "websocket"))
                {
                    ws_upgrade_hint = true;
                }
                if (hname == "connection" && has_token(hvalue, "upgrade"))
                {
                    ws_connection_hint = true;
                }
            }
            if (hname == "sec-websocket-key")
            {
                has_sec_websocket_key = true;
            }
            if (hname == "te")
            {
                if (to_lower(trim_ows(hvalue)) != "trailers")
                {
                    header_invalid = true;
                    return;
                }
            }
            if (hname == "host")
            {
                ++host_count;
                host_value = trim_ows(hvalue);
            }
            else if (hname == "content-length")
            {
                ++content_length_count;
                std::uint64_t parsed = 0;
                if (!parse_content_length(hvalue, parsed))
                {
                    content_length_valid = false;
                }
                content_length_value = parsed;
            }
            request_data.headers.emplace_back(std::move(hname), std::move(hvalue));
        }

        void Http2Stream::finalize_request_headers(HttpConnection& conn, const HttpServerTunables& options)
        {
            if (headers_complete)
            {
                return;
            }
            headers_complete = true;
            if (header_invalid || reject_set)
            {
                return;
            }
            if (ws_upgrade_hint || has_sec_websocket_key || ws_connection_hint)
            {
                reject_set = true;
                reject_status = 400;
                reject_body = "websocket requires http/1.1";
                return;
            }
            if (forbidden_header)
            {
                header_invalid = true;
                return;
            }
            if (!has_method || !valid_method_token(method_value))
            {
                header_invalid = true;
                return;
            }
            request_data.method = method_value;
            request_data.http_version = "2";
            bool extended_connect = false;
            if (has_protocol)
            {
                if (method_value == "CONNECT" && to_lower(protocol_value) == "websocket")
                {
                    extended_connect = true;
                }
                else
                {
                    header_invalid = true;
                    return;
                }
            }
            if (!extended_connect && (method_value == "CONNECT" || method_value == "TRACE"))
            {
                reject_set = true;
                reject_status = 405;
                reject_body = "method not allowed";
                return;
            }
            if (!has_scheme || !valid_scheme(scheme_value))
            {
                header_invalid = true;
                return;
            }
            if (extended_connect)
            {
                if (!conn.stream || !conn.stream->using_tls())
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "websocket extended connect requires tls";
                    return;
                }
                if (scheme_value != "https")
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "websocket extended connect requires https";
                    return;
                }
                request_data.extended_connect = true;
                request_data.protocol = "websocket";
            }
            if (!has_path || path_value.empty() || !valid_field_value(path_value, true))
            {
                header_invalid = true;
                return;
            }
            for (unsigned char c : path_value)
            {
                if (c <= 0x20 || c == 0x7f)
                {
                    header_invalid = true;
                    return;
                }
            }
            if (has_authority)
            {
                if (authority_value.empty() || !valid_host_header(authority_value))
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "invalid host";
                    return;
                }
            }
            if (host_count > 1)
            {
                reject_set = true;
                reject_status = 400;
                reject_body = "duplicate host";
                return;
            }
            if (host_count == 1)
            {
                if (!valid_host_header(host_value))
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "invalid host";
                    return;
                }
                if (has_authority && host_value != authority_value)
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "invalid host";
                    return;
                }
            }
            if (!has_authority && host_count == 0)
            {
                reject_set = true;
                reject_status = 400;
                reject_body = "missing host";
                return;
            }
            if (content_length_count > 1)
            {
                reject_set = true;
                reject_status = 400;
                reject_body = "multiple content-length";
                return;
            }
            if (content_length_count == 1)
            {
                if (!content_length_valid)
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "invalid content-length";
                    return;
                }
                if (options.max_body_bytes > 0 && content_length_value > static_cast<std::uint64_t>(options.max_body_bytes))
                {
                    reject_set = true;
                    reject_status = 413;
                    reject_body = "payload too large";
                    return;
                }
                if (extended_connect && content_length_value != 0)
                {
                    reject_set = true;
                    reject_status = 400;
                    reject_body = "websocket connect must not have a body";
                    return;
                }
            }
            if (has_authority && host_count == 0)
            {
                request_data.headers.emplace_back("host", authority_value);
            }
            request_data.target = std::move(path_value);
            std::string_view path_view(request_data.target);
            if (path_view.rfind("http://", 0) == 0 || path_view.rfind("https://", 0) == 0)
            {
                std::size_t scheme_pos = path_view.find("://") + 3;
                std::size_t slash = path_view.find('/', scheme_pos);
                path_view = slash == std::string_view::npos ? std::string_view("/") : path_view.substr(slash);
            }
            std::size_t question = path_view.find('?');
            if (question != std::string_view::npos)
            {
                request_data.query.assign(path_view.substr(question + 1));
                path_view = path_view.substr(0, question);
            }
            if (path_view.empty())
            {
                path_view = "/";
            }
            if (!decode_path(path_view, request_data.path))
            {
                reject_set = true;
                reject_status = 400;
                reject_body = "invalid request target";
                return;
            }
            request_data.keep_alive = true;
            request_data.upgrade = false;
            if (conn.stream)
            {
                request_data.remote_addr = conn.stream->peer_address();
                request_data.remote_port = conn.stream->peer_port();
                request_data.secure = conn.stream->using_tls();
            }
        }

        void Http2Stream::dispatch_request()
        {
            if (auto proto = protocol.lock())
            {
                proto->dispatch_stream(*this);
            }
        }

        void Http2Stream::complete_request_decode(RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size)
        {
            auto conn = lock_connection();
            if (!conn || conn->is_closed() || closed.load() || !conn->is_stream_active(this))
            {
                return;
            }
            if (outcome == RequestDecodeOutcome::cancelled)
            {
                return;
            }
            if (auto proto = protocol.lock())
            {
                proto->complete_stream_decode(*this, outcome, decoded, compressed_size);
            }
        }

        bool Http2Stream::prepare_response_headers(
            int status, const HttpHeaderList& headers, bool add_content_length, std::size_t body_length, HttpHeaderList& normalized) const
        {
            normalized.clear();
            if (status < 100 || status > 599)
            {
                return false;
            }
            bool skip_content_length = (status >= 100 && status < 200) || status == 204;
            bool has_content_length = false;
            std::size_t content_length_count = 0;
            for (const auto& header : headers)
            {
                std::string name;
                if (!normalize_header_name(header.first, name))
                {
                    return false;
                }
                if (forbidden_response_header(name))
                {
                    continue;
                }
                if (!valid_field_value(header.second, false))
                {
                    return false;
                }
                if (name == "content-length")
                {
                    if (skip_content_length)
                    {
                        continue;
                    }
                    ++content_length_count;
                    std::uint64_t parsed = 0;
                    if (content_length_count > 1 || !parse_content_length(header.second, parsed))
                    {
                        return false;
                    }
                    has_content_length = true;
                }
                normalized.emplace_back(std::move(name), header.second);
            }
            if (add_content_length && !no_body_status(status) && !has_content_length)
            {
                normalized.emplace_back("content-length", std::to_string(body_length));
            }
            return true;
        }

        void Http2Stream::handle_send_action(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || headers_submitted || closed.load())
            {
                closed.store(true);
                return;
            }
            auto proto = protocol.lock();
            if (!proto)
            {
                closed.store(true);
                return;
            }
            proto->submit_buffered_response(*this, status, headers, body, true, true);
        }

        bool Http2Stream::begin_streaming(HttpConnection& conn, int status, const HttpHeaderList& headers)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || headers_submitted || closed.load())
            {
                closed.store(true);
                return false;
            }
            auto proto = protocol.lock();
            if (!proto)
            {
                closed.store(true);
                return false;
            }
            return proto->begin_streaming_response(*this, status, headers);
        }

        void Http2Stream::handle_start_stream_action(HttpConnection& conn, int status, const HttpHeaderList& headers)
        {
            if (!begin_streaming(conn, status, headers))
            {
                return;
            }
            if (auto proto = protocol.lock())
            {
                proto->flush_send();
            }
        }

        void Http2Stream::handle_write_chunk_action(HttpConnection& conn, std::string data)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || closed.load())
            {
                return;
            }
            if (data.empty())
            {
                return;
            }
            auto proto = protocol.lock();
            if (!proto)
            {
                return;
            }
            if (!headers_submitted || response_suppressed || response_finished_io)
            {
                proto->release_buffered(*this, data.size());
                return;
            }
            append_outbound_reserved(data);
            if (data_deferred)
            {
                int rv = nghttp2_session_resume_data(proto->session, stream_id);
                if (rv == 0 || rv == NGHTTP2_ERR_INVALID_ARGUMENT)
                {
                    data_deferred = false;
                }
            }
            proto->flush_send();
        }

        void Http2Stream::handle_finish_stream_action(HttpConnection& conn, const std::string& final_chunk)
        {
            if (conn.is_closed() || !conn.is_stream_active(this))
            {
                closed.store(true);
                return;
            }
            if (response_finished_io)
            {
                cancel_handler_timer();
                return;
            }
            auto proto = protocol.lock();
            if (!proto)
            {
                closed.store(true);
                return;
            }
            if (!headers_submitted)
            {
                HttpHeaderList empty;
                if (!proto->begin_streaming_response(*this, 200, empty))
                {
                    proto->flush_send();
                    return;
                }
            }
            cancel_handler_timer();
            if (response_suppressed)
            {
                response_finished_io = true;
                return;
            }
            if (!final_chunk.empty())
            {
                append_outbound_unreserved(final_chunk);
            }
            out_eof = true;
            response_finished_io = true;
            if (data_deferred)
            {
                int rv = nghttp2_session_resume_data(proto->session, stream_id);
                if (rv == 0 || rv == NGHTTP2_ERR_INVALID_ARGUMENT)
                {
                    data_deferred = false;
                }
            }
            proto->flush_send();
        }

        namespace
        {
            class Http2WsTransport final : public WsTransport, public std::enable_shared_from_this<Http2WsTransport>
            {
            public:
                explicit Http2WsTransport(std::shared_ptr<Http2Stream> stream_ptr)
                    : stream(std::move(stream_ptr))
                    , io_context(*stream->stream_io)
                {
                }

                asio::io_context& io() override
                {
                    return io_context;
                }

                bool is_open() const override
                {
                    return !closed.load() && stream->tunnel_open();
                }

                void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler) override
                {
                    stream->tunnel_read_some(buffer, std::move(handler));
                }

                void async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler) override
                {
                    std::string data(static_cast<const char*>(buffer.data()), buffer.size());
                    start_write_async(std::move(data), std::move(handler));
                }

                void async_write(
                    const std::array<asio::const_buffer, 2>& buffers, std::function<void(const asio::error_code&, std::size_t)> handler) override
                {
                    std::string data;
                    data.reserve(buffers[0].size() + buffers[1].size());
                    data.append(static_cast<const char*>(buffers[0].data()), buffers[0].size());
                    data.append(static_cast<const char*>(buffers[1].data()), buffers[1].size());
                    start_write_async(std::move(data), std::move(handler));
                }

                void close() override
                {
                    if (closed.exchange(true))
                    {
                        return;
                    }
                    auto self = shared_from_this();
                    asio::post(io_context, [self]() { self->finish(); });
                }

                void on_stream_closed()
                {
                    closed.store(true);
                    stream->tunnel_fail_reads();
                    fail_write(asio::error::operation_aborted);
                }

            private:
                static constexpr std::size_t k_write_chunk_bytes = 16 * 1024;

                void start_write_async(std::string data, std::function<void(const asio::error_code&, std::size_t)> handler)
                {
                    auto self = shared_from_this();
                    if (io_context.get_executor().running_in_this_thread())
                    {
                        start_write(std::move(data), std::move(handler));
                        return;
                    }
                    asio::post(io_context, [self, data = std::move(data), handler = std::move(handler)]() mutable {
                        self->start_write(std::move(data), std::move(handler));
                    });
                }

                void start_write(std::string data, std::function<void(const asio::error_code&, std::size_t)> handler)
                {
                    if (closed.load() || !stream->tunnel_open())
                    {
                        asio::post(io_context, [handler = std::move(handler)]() mutable { handler(asio::error::operation_aborted, 0); });
                        return;
                    }
                    write_data = std::move(data);
                    write_offset = 0;
                    write_total = write_data.size();
                    write_handler = std::move(handler);
                    write_active = true;
                    pump_write();
                }

                void pump_write()
                {
                    if (!write_active)
                    {
                        return;
                    }
                    while (write_offset < write_data.size())
                    {
                        std::size_t remaining = write_data.size() - write_offset;
                        std::size_t available = stream->tunnel_write_available();
                        if (available == 0)
                        {
                            if (!stream->tunnel_open())
                            {
                                complete_write(asio::error::operation_aborted, 0);
                                return;
                            }
                            std::weak_ptr<Http2WsTransport> weak = weak_from_this();
                            stream->tunnel_set_drain_callback(1, [weak]() {
                                if (auto active = weak.lock())
                                {
                                    active->pump_write();
                                }
                            });
                            return;
                        }
                        std::size_t chunk_size = std::min(remaining, std::min(k_write_chunk_bytes, available));
                        if (!stream->tunnel_write(std::string(write_data.data() + write_offset, chunk_size)))
                        {
                            if (!stream->tunnel_open())
                            {
                                complete_write(asio::error::operation_aborted, 0);
                                return;
                            }
                            std::weak_ptr<Http2WsTransport> weak = weak_from_this();
                            stream->tunnel_set_drain_callback(1, [weak]() {
                                if (auto active = weak.lock())
                                {
                                    active->pump_write();
                                }
                            });
                            return;
                        }
                        write_offset += chunk_size;
                    }
                    complete_write(asio::error_code(), write_total);
                }

                void complete_write(const asio::error_code& ec, std::size_t bytes)
                {
                    if (!write_active)
                    {
                        return;
                    }
                    auto handler = std::move(write_handler);
                    write_handler = nullptr;
                    write_active = false;
                    write_data.clear();
                    write_offset = 0;
                    write_total = 0;
                    if (handler)
                    {
                        asio::post(io_context, [handler = std::move(handler), ec, bytes]() mutable { handler(ec, bytes); });
                    }
                }

                void fail_write(const asio::error_code& ec)
                {
                    if (write_active)
                    {
                        complete_write(ec, 0);
                    }
                }

                void finish()
                {
                    stream->tunnel_finish();
                    stream->tunnel_fail_reads();
                    fail_write(asio::error::operation_aborted);
                }

                std::shared_ptr<Http2Stream> stream;
                asio::io_context& io_context;
                std::atomic<bool> closed{ false };
                std::string write_data;
                std::size_t write_offset = 0;
                std::size_t write_total = 0;
                std::function<void(const asio::error_code&, std::size_t)> write_handler;
                bool write_active = false;
            };
        } // namespace

        void Http2Stream::handle_upgrade_action(
            HttpConnection& conn, const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || closed.load())
            {
                return;
            }
            if (!request_data.extended_connect)
            {
                cancel_handler_timer();
                suppress_close_notify = true;
                if (auto proto = protocol.lock())
                {
                    proto->reset_stream(*this, kHttp2HandlerAbortErrorCode, true);
                    proto->flush_send();
                }
                return;
            }
            cancel_handler_timer();
            auto proto = protocol.lock();
            if (!proto)
            {
                suppress_close_notify = true;
                return;
            }
            HttpHeaderList headers = extra_headers;
            if (!subprotocol.empty())
            {
                headers.emplace_back("sec-websocket-protocol", subprotocol);
            }
            tunnel.store(true);
            suppress_close_notify = false;
            if (!proto->begin_streaming_response(*this, 200, headers))
            {
                tunnel.store(false);
                return;
            }
            proto->flush_send();
            auto self = std::static_pointer_cast<Http2Stream>(shared_from_this());
            auto transport = std::make_shared<Http2WsTransport>(self);
            set_close_callback([weak_transport = std::weak_ptr<Http2WsTransport>(transport)]() {
                if (auto active = weak_transport.lock())
                {
                    active->on_stream_closed();
                }
            });
            try
            {
                if (on_upgraded)
                {
                    on_upgraded(transport, std::string());
                }
                else
                {
                    transport->close();
                }
            }
            catch (...)
            {
                transport->close();
            }
        }

        void Http2Stream::handle_abort_action(HttpConnection& conn)
        {
            if (conn.is_closed() || !conn.is_stream_active(this))
            {
                return;
            }
            cancel_handler_timer();
            suppress_close_notify = true;
            if (auto proto = protocol.lock())
            {
                proto->reset_stream(*this, kHttp2HandlerAbortErrorCode, true);
                proto->flush_send();
            }
        }

        void Http2Stream::handle_handler_timeout()
        {
            auto conn = lock_connection();
            if (!conn || conn->is_closed() || !conn->is_stream_active(this))
            {
                return;
            }
            cancel_handler_timer();
            cancel_cpu();
            notify_timeout();
            suppress_close_notify = true;
            closed.store(true);
            if (auto proto = protocol.lock())
            {
                proto->reset_stream(*this, kHttp2HandlerTimeoutErrorCode, true);
                proto->flush_send();
            }
        }

        Http2Connection::Http2Connection(std::weak_ptr<HttpConnection> conn)
            : connection(std::move(conn))
        {
        }

        void Http2Connection::assert_on_io() const
        {
            if (auto conn = connection.lock())
            {
                conn->assert_on_io();
            }
        }

        Http2Connection::~Http2Connection()
        {
            if (session)
            {
                nghttp2_session_del(session);
                session = nullptr;
            }
        }

        std::shared_ptr<Http2Stream> Http2Connection::find_stream(std::int32_t stream_id) const
        {
            auto it = streams.find(stream_id);
            if (it == streams.end())
            {
                return nullptr;
            }
            return it->second;
        }

        void Http2Connection::start()
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            if (auto core = conn->lock_server())
            {
                tunables = *core->snapshot();
            }
            recompute_limits();
            stream_window_start = std::chrono::steady_clock::now();
            streams_opened_in_window = 0;
            nghttp2_session_callbacks* callbacks = nullptr;
            if (nghttp2_session_callbacks_new(&callbacks) != 0)
            {
                conn->close_now(true);
                return;
            }
    #if NGHTTP2_VERSION_NUM >= 0x013c00
            nghttp2_session_callbacks_set_send_callback2(callbacks, &Http2Connection::send_callback);
    #else
            nghttp2_session_callbacks_set_send_callback(callbacks, &Http2Connection::send_callback);
    #endif
            nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, &Http2Connection::on_begin_headers_callback);
            nghttp2_session_callbacks_set_on_header_callback(callbacks, &Http2Connection::on_header_callback);
            nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, &Http2Connection::on_frame_recv_callback);
            nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, &Http2Connection::on_data_chunk_recv_callback);
            nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, &Http2Connection::on_stream_close_callback);

            nghttp2_option* option = nullptr;
            nghttp2_option_new(&option);
            nghttp2_option_set_no_http_messaging(option, 1);
            int rv = nghttp2_session_server_new2(&session, callbacks, this, option);
            if (option)
            {
                nghttp2_option_del(option);
            }
            nghttp2_session_callbacks_del(callbacks);
            if (rv != 0)
            {
                session = nullptr;
                conn->close_now(true);
                return;
            }

            extended_connect_enabled = conn->stream && conn->stream->using_tls();
            std::vector<nghttp2_settings_entry> settings;
            auto add_setting = [&settings](nghttp2_settings_id id, std::uint32_t value) {
                nghttp2_settings_entry entry{};
                entry.settings_id = id;
                entry.value = value;
                settings.push_back(entry);
            };
            std::size_t header_list_limit = tunables.max_header_list_size == 0 ? 0xFFFFFFFFu
                                                                               : std::min<std::size_t>(tunables.max_header_list_size, 0xFFFFFFFFu);
            add_setting(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, static_cast<std::uint32_t>(header_list_limit));
            if (tunables.max_concurrent_streams > 0)
            {
                add_setting(
                    NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS,
                    static_cast<std::uint32_t>(std::min<std::size_t>(tunables.max_concurrent_streams, 0xFFFFFFFFu)));
            }
            add_setting(NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, static_cast<std::uint32_t>(kHttp2LocalStreamWindow));
            add_setting(NGHTTP2_SETTINGS_ENABLE_PUSH, 0);
            if (extended_connect_enabled)
            {
                add_setting(static_cast<nghttp2_settings_id>(0x08), 1);
            }
            rv = nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, settings.data(), settings.size());
            if (rv != 0)
            {
                nghttp2_session_del(session);
                session = nullptr;
                conn->close_now(true);
                return;
            }
            rv = nghttp2_session_set_local_window_size(session, NGHTTP2_FLAG_NONE, 0, kHttp2LocalConnectionWindow);
            if (rv != 0)
            {
                nghttp2_session_del(session);
                session = nullptr;
                conn->close_now(true);
                return;
            }
            flush_send();
            if (conn->is_closed() || !session)
            {
                return;
            }
            start_read();
        }

        void Http2Connection::begin_shutdown(long timeout_ms)
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed() || !session || local_goaway)
            {
                return;
            }
            shutting_down = true;
            local_goaway = true;
            std::int32_t last_stream_id = nghttp2_session_get_last_proc_stream_id(session);
            for (const auto& entry : streams)
            {
                if (entry.first > last_stream_id)
                {
                    last_stream_id = entry.first;
                }
            }
            int rv = nghttp2_submit_goaway(session, NGHTTP2_FLAG_NONE, last_stream_id, NGHTTP2_NO_ERROR, nullptr, 0);
            if (rv != 0)
            {
                handle_session_error(rv);
                return;
            }
            if (timeout_ms > 0)
            {
                auto self = shared_from_this();
                conn->arm_phase_timer(timeout_ms, [self]() {
                    if (auto locked = self->connection.lock())
                    {
                        locked->close_now(true);
                    }
                });
            }
            flush_send();
            if (timeout_ms <= 0)
            {
                close_after_write = true;
                maybe_close_after_write();
                return;
            }
            maybe_close_when_idle();
        }

        void Http2Connection::recompute_limits()
        {
            const std::size_t effective_streams = tunables.max_concurrent_streams > 0 ? tunables.max_concurrent_streams : 100;
            if (tunables.stream_buffer_bytes > 0)
            {
                std::size_t product = saturating_mul(tunables.stream_buffer_bytes, effective_streams);
                connection_buffer_limit = std::max(tunables.stream_buffer_bytes, std::min(product, kHttp2ConnectionBufferFloor));
            }
            else
            {
                connection_buffer_limit = kHttp2ConnectionBufferFloor;
            }
            if (tunables.max_body_bytes > 0)
            {
                std::size_t product = saturating_mul(tunables.max_body_bytes, effective_streams);
                connection_body_limit = std::max(tunables.max_body_bytes, std::min(product, kHttp2ConnectionBufferFloor));
            }
            else
            {
                connection_body_limit = kHttp2ConnectionBufferFloor;
            }
        }

        void Http2Connection::submit_settings_update(bool stream_limit_changed, bool header_list_changed)
        {
            if (!session)
            {
                return;
            }
            std::vector<nghttp2_settings_entry> settings;
            auto add_setting = [&settings](nghttp2_settings_id id, std::uint32_t value) {
                nghttp2_settings_entry entry{};
                entry.settings_id = id;
                entry.value = value;
                settings.push_back(entry);
            };
            if (header_list_changed)
            {
                const std::size_t header_list_limit = tunables.max_header_list_size == 0
                    ? 0xFFFFFFFFu
                    : std::min<std::size_t>(tunables.max_header_list_size, 0xFFFFFFFFu);
                add_setting(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, static_cast<std::uint32_t>(header_list_limit));
            }
            if (stream_limit_changed && tunables.max_concurrent_streams > 0)
            {
                add_setting(
                    NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS,
                    static_cast<std::uint32_t>(std::min<std::size_t>(tunables.max_concurrent_streams, 0xFFFFFFFFu)));
            }
            if (settings.empty())
            {
                return;
            }
            int rv = nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, settings.data(), settings.size());
            if (rv != 0)
            {
                pending_session_error = rv;
            }
        }

        void Http2Connection::update_tunables(const HttpServerTunables& limits)
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            const bool stream_limit_changed = limits.max_concurrent_streams != tunables.max_concurrent_streams;
            const bool header_list_changed = limits.max_header_list_size != tunables.max_header_list_size;
            tunables = limits;
            recompute_limits();
            if (!session || (!stream_limit_changed && !header_list_changed))
            {
                return;
            }
            submit_settings_update(stream_limit_changed, header_list_changed);
            flush_send();
        }

        void Http2Connection::add_total_buffered(std::size_t bytes)
        {
            if (bytes > 0)
            {
                total_buffered_out_bytes.fetch_add(bytes);
            }
        }

        void Http2Connection::release_total_buffered(std::size_t bytes)
        {
            if (bytes == 0)
            {
                return;
            }
            std::size_t current = total_buffered_out_bytes.load();
            for (;;)
            {
                std::size_t next = current > bytes ? current - bytes : 0;
                if (total_buffered_out_bytes.compare_exchange_weak(current, next))
                {
                    break;
                }
            }
        }

        std::size_t Http2Connection::stream_write_available(const Http2Stream& stream) const
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return 0;
            }
            std::size_t available = std::numeric_limits<std::size_t>::max();
            if (tunables.stream_buffer_bytes > 0)
            {
                std::size_t buffered = stream.buffered_out_bytes.load();
                std::size_t remaining = buffered < tunables.stream_buffer_bytes ? tunables.stream_buffer_bytes - buffered : 0;
                available = std::min(available, remaining);
            }
            if (tunables.write_high_water > 0)
            {
                std::size_t pending = conn->pending_write_bytes.load();
                std::size_t remaining = pending < tunables.write_high_water ? tunables.write_high_water - pending : 0;
                available = std::min(available, remaining);
            }
            if (connection_buffer_limit > 0)
            {
                std::size_t buffered = total_buffered_out_bytes.load();
                std::size_t remaining = buffered < connection_buffer_limit ? connection_buffer_limit - buffered : 0;
                available = std::min(available, remaining);
            }
            return available;
        }

        bool Http2Connection::try_reserve_stream_write(Http2Stream& stream, std::size_t bytes)
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return false;
            }
            if (tunables.stream_buffer_bytes > 0)
            {
                std::size_t current = stream.buffered_out_bytes.load();
                if (current + bytes > tunables.stream_buffer_bytes)
                {
                    return false;
                }
            }
            if (tunables.write_high_water > 0)
            {
                std::size_t conn_pending = conn->pending_write_bytes.load();
                if (conn_pending + bytes > tunables.write_high_water)
                {
                    return false;
                }
            }
            if (connection_buffer_limit > 0 && bytes > 0)
            {
                std::size_t current = total_buffered_out_bytes.load();
                for (;;)
                {
                    if (current + bytes > connection_buffer_limit)
                    {
                        return false;
                    }
                    if (total_buffered_out_bytes.compare_exchange_weak(current, current + bytes))
                    {
                        break;
                    }
                }
            }
            if (bytes > 0)
            {
                stream.buffered_out_bytes.fetch_add(bytes);
            }
            return true;
        }

        void Http2Connection::add_buffered_unchecked(Http2Stream& stream, std::size_t bytes)
        {
            if (bytes == 0)
            {
                return;
            }
            stream.buffered_out_bytes.fetch_add(bytes);
            add_total_buffered(bytes);
        }

        void Http2Connection::release_buffered(Http2Stream& stream, std::size_t bytes)
        {
            if (bytes == 0)
            {
                return;
            }
            std::size_t current = stream.buffered_out_bytes.load();
            for (;;)
            {
                std::size_t next = current > bytes ? current - bytes : 0;
                if (stream.buffered_out_bytes.compare_exchange_weak(current, next))
                {
                    break;
                }
            }
            release_total_buffered(bytes);
        }

        bool Http2Connection::stream_drain_ready(const Http2Stream& stream) const
        {
            auto conn = connection.lock();
            if (!conn)
            {
                return true;
            }
            if (stream.pipeline_pending_bytes() > 256 * 1024)
            {
                return false;
            }
            std::size_t buffered = stream.buffered_out_bytes.load();
            if (tunables.stream_buffer_bytes > 0 && buffered > tunables.stream_buffer_bytes / 2)
            {
                return false;
            }
            if (connection_buffer_limit > 0 && total_buffered_out_bytes.load() > connection_buffer_limit / 2)
            {
                return false;
            }
            if (tunables.write_high_water > 0 && conn->pending_write_bytes.load() > tunables.write_high_water / 2)
            {
                return false;
            }
            return true;
        }

        bool Http2Connection::stream_drain_resume_ready(const Http2Stream& stream) const
        {
            return stream_drain_ready(stream);
        }

        void Http2Connection::notify_drain_if_needed()
        {
            if (!drain_notify_pending)
            {
                return;
            }
            drain_notify_pending = false;
            if (auto conn = connection.lock())
            {
                if (!conn->is_closed())
                {
                    conn->notify_drain_streams();
                }
            }
        }

        bool Http2Connection::consume_stream_open_quota()
        {
            auto now = std::chrono::steady_clock::now();
            if (now - stream_window_start >= std::chrono::milliseconds(kHttp2StreamOpenWindowMs))
            {
                stream_window_start = now;
                streams_opened_in_window = 0;
            }
            std::size_t limit = tunables.max_concurrent_streams > 0 ? std::max<std::size_t>(100, saturating_mul(tunables.max_concurrent_streams, 4))
                                                                    : 400;
            if (streams_opened_in_window >= limit)
            {
                return false;
            }
            ++streams_opened_in_window;
            return true;
        }

        void Http2Connection::abort_all_streams()
        {
            auto conn = connection.lock();
            std::vector<std::shared_ptr<Http2Stream>> snapshot;
            snapshot.reserve(streams.size());
            for (auto& entry : streams)
            {
                snapshot.push_back(entry.second);
            }
            streams.clear();
            for (auto& stream : snapshot)
            {
                stream->cancel_handler_timer();
                stream->closed.store(true);
                stream->reset_outbound();
                if (conn && !conn->is_closed())
                {
                    conn->unregister_stream(stream.get());
                }
                stream->notify_close();
            }
        }

        void Http2Connection::cancel_connection_error(int h2_error)
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            abort_all_streams();
            if (session)
            {
                nghttp2_session_terminate_session(session, static_cast<std::uint32_t>(h2_error));
                int rv = nghttp2_session_send(session);
                (void)rv;
            }
            close_after_write = true;
            maybe_close_after_write();
        }

        void Http2Connection::maybe_close_when_idle()
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            if ((peer_goaway || local_goaway) && streams.empty())
            {
                if (conn->pending_write_bytes.load() == 0 && !conn->writing)
                {
                    conn->close_now(true);
                }
            }
        }

        void Http2Connection::on_writes_drained()
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            if (close_after_write)
            {
                conn->close_now(true);
                return;
            }
            if ((peer_goaway || local_goaway) && streams.empty())
            {
                conn->close_now(true);
            }
        }

        void Http2Connection::on_connection_closed()
        {
            assert_on_io();
            if (session)
            {
                nghttp2_session_del(session);
                session = nullptr;
            }
            for (auto& entry : streams)
            {
                entry.second->cancel_handler_timer();
                entry.second->reset_outbound();
            }
            streams.clear();
            reading = false;
        }

        void Http2Connection::start_read()
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed() || reading || !session || close_after_write)
            {
                return;
            }
            reading = true;
            auto self = shared_from_this();
            conn->async_read_some(
                asio::buffer(read_buffer), [self, conn](const asio::error_code& error, std::size_t bytes) { self->handle_read(conn, error, bytes); });
        }

        void Http2Connection::handle_read(const std::shared_ptr<HttpConnection>& conn, const asio::error_code& error, std::size_t bytes)
        {
            if (conn)
            {
                conn->assert_on_io();
            }
            reading = false;
            if (!conn || conn->is_closed())
            {
                return;
            }
            if (error || bytes == 0)
            {
                conn->close_now(true);
                return;
            }
            if (!session)
            {
                conn->close_now(true);
                return;
            }
            drain_notify_pending = false;
    #if NGHTTP2_VERSION_NUM >= 0x013c00
            nghttp2_ssize consumed = nghttp2_session_mem_recv2(session, reinterpret_cast<const std::uint8_t*>(read_buffer.data()), bytes);
    #else
            Http2Size consumed = nghttp2_session_mem_recv(session, reinterpret_cast<const std::uint8_t*>(read_buffer.data()), bytes);
    #endif
            if (consumed < 0)
            {
                handle_recv_error(static_cast<long>(consumed));
                return;
            }
            if (pending_session_error != 0)
            {
                int code = pending_session_error;
                pending_session_error = 0;
                handle_session_error(code);
                return;
            }
            flush_send();
            if (conn->is_closed() || !session)
            {
                return;
            }
            if (pending_session_error != 0)
            {
                int code = pending_session_error;
                pending_session_error = 0;
                handle_session_error(code);
                return;
            }
            if (close_after_write)
            {
                maybe_close_after_write();
                return;
            }
            if ((peer_goaway || local_goaway) && streams.empty())
            {
                maybe_close_when_idle();
                if (conn->is_closed())
                {
                    return;
                }
            }
            if (nghttp2_session_want_read(session))
            {
                start_read();
            }
            else if (!nghttp2_session_want_write(session))
            {
                conn->close_now(true);
            }
        }

        void Http2Connection::handle_recv_error(long error_code)
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            if (error_code == NGHTTP2_ERR_EOF)
            {
                conn->close_now(true);
                return;
            }
            cancel_connection_error(NGHTTP2_PROTOCOL_ERROR);
        }

        void Http2Connection::maybe_close_after_write()
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            if (conn->pending_write_bytes.load() == 0 && !conn->writing)
            {
                conn->close_now(true);
            }
        }

        void Http2Connection::flush_send()
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed() || !session)
            {
                return;
            }
            if (pending_session_error != 0)
            {
                int code = pending_session_error;
                pending_session_error = 0;
                handle_session_error(code);
                return;
            }
            int rv = nghttp2_session_send(session);
            if (rv != 0)
            {
                handle_session_error(rv);
                return;
            }
            notify_drain_if_needed();
            if (pending_session_error != 0)
            {
                int code = pending_session_error;
                pending_session_error = 0;
                handle_session_error(code);
            }
        }

        void Http2Connection::handle_session_error(int error_code)
        {
            (void)error_code;
            cancel_connection_error(NGHTTP2_INTERNAL_ERROR);
        }

        Http2Size Http2Connection::send_callback(nghttp2_session*, const std::uint8_t* data, std::size_t length, int, void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            auto conn = self->connection.lock();
            if (!conn || conn->is_closed())
            {
                return NGHTTP2_ERR_CALLBACK_FAILURE;
            }
            conn->append_output(std::string(reinterpret_cast<const char*>(data), length));
            return static_cast<Http2Size>(length);
        }

        int Http2Connection::on_begin_headers_callback(nghttp2_session*, const nghttp2_frame* frame, void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            return self->handle_begin_headers(frame);
        }

        int Http2Connection::handle_begin_headers(const nghttp2_frame* frame)
        {
            assert_on_io();
            if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
            {
                return 0;
            }
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return 0;
            }
            if (shutting_down || local_goaway || peer_goaway)
            {
                return 0;
            }
            if (tunables.max_concurrent_streams > 0 && streams.size() >= tunables.max_concurrent_streams)
            {
                return 0;
            }
            if (!consume_stream_open_quota())
            {
                return 0;
            }
            std::int32_t stream_id = frame->hd.stream_id;
            if (streams.find(stream_id) != streams.end())
            {
                return 0;
            }
            auto stream = std::make_shared<Http2Stream>(connection, conn->io(), stream_id, weak_from_this());
            if (auto core = conn->lock_server())
            {
                stream->limits = *core->snapshot();
            }
            else
            {
                stream->limits = tunables;
            }
            conn->register_stream(stream);
            streams.emplace(stream_id, std::move(stream));
            return 0;
        }

        int Http2Connection::on_header_callback(
            nghttp2_session*, const nghttp2_frame* frame, const std::uint8_t* name, std::size_t namelen, const std::uint8_t* value,
            std::size_t valuelen, std::uint8_t, void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
            {
                return 0;
            }
            auto stream = self->find_stream(frame->hd.stream_id);
            if (!stream)
            {
                return 0;
            }
            stream->add_header(name, namelen, value, valuelen, stream->limits);
            return 0;
        }

        int Http2Connection::on_frame_recv_callback(nghttp2_session*, const nghttp2_frame* frame, void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            return self->handle_frame_recv(frame);
        }

        int Http2Connection::handle_frame_recv(const nghttp2_frame* frame)
        {
            assert_on_io();
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return 0;
            }
            if (frame->hd.type == NGHTTP2_HEADERS)
            {
                if (frame->headers.cat == NGHTTP2_HCAT_REQUEST)
                {
                    auto stream = find_stream(frame->hd.stream_id);
                    if (!stream)
                    {
                        if (session)
                        {
                            int rv = nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, frame->hd.stream_id, NGHTTP2_REFUSED_STREAM);
                            if (rv != 0)
                            {
                                pending_session_error = rv;
                            }
                        }
                        return 0;
                    }
                    stream->finalize_request_headers(*conn, stream->limits);
                    if (stream->header_invalid)
                    {
                        reset_stream(*stream, NGHTTP2_PROTOCOL_ERROR, true);
                        return 0;
                    }
                    if (stream->reject_set)
                    {
                        send_early_error(*stream, stream->reject_status, stream->reject_body);
                        return 0;
                    }
                    if (stream->request_data.extended_connect)
                    {
                        if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0)
                        {
                            send_early_error(*stream, 400, "websocket connect must remain open");
                            return 0;
                        }
                        dispatch_stream(*stream);
                        return 0;
                    }
                    if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0)
                    {
                        dispatch_stream(*stream);
                    }
                    return 0;
                }
                if (frame->headers.cat == NGHTTP2_HCAT_HEADERS)
                {
                    auto stream = find_stream(frame->hd.stream_id);
                    if (stream && !stream->dispatched)
                    {
                        if (stream->reject_set)
                        {
                            if (!stream->early_response_sent)
                            {
                                send_early_error(*stream, stream->reject_status, stream->reject_body);
                            }
                        }
                        else if (!stream->header_invalid && (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0)
                        {
                            dispatch_stream(*stream);
                        }
                    }
                }
                return 0;
            }
            if (frame->hd.type == NGHTTP2_DATA)
            {
                auto stream = find_stream(frame->hd.stream_id);
                if (!stream)
                {
                    return 0;
                }
                if (stream->reject_set)
                {
                    if (!stream->early_response_sent)
                    {
                        send_early_error(*stream, stream->reject_status, stream->reject_body);
                    }
                    return 0;
                }
                if (stream->tunnel.load())
                {
                    if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0)
                    {
                        stream->tunnel_notify_eof();
                    }
                    return 0;
                }
                if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0 && !stream->dispatched && !stream->header_invalid)
                {
                    dispatch_stream(*stream);
                }
                return 0;
            }
            if (frame->hd.type == NGHTTP2_RST_STREAM)
            {
                auto stream = find_stream(frame->hd.stream_id);
                if (stream)
                {
                    stream->remote_reset = true;
                }
                return 0;
            }
            if (frame->hd.type == NGHTTP2_SETTINGS || frame->hd.type == NGHTTP2_WINDOW_UPDATE)
            {
                if (session)
                {
                    for (auto& entry : streams)
                    {
                        auto& stream = *entry.second;
                        if (stream.data_deferred && (!stream.out_chunks.empty() || stream.out_eof))
                        {
                            int rv = nghttp2_session_resume_data(session, stream.stream_id);
                            if (rv == 0 || rv == NGHTTP2_ERR_INVALID_ARGUMENT)
                            {
                                stream.data_deferred = false;
                            }
                        }
                    }
                }
                return 0;
            }
            if (frame->hd.type == NGHTTP2_GOAWAY)
            {
                peer_goaway = true;
                return 0;
            }
            return 0;
        }

        int Http2Connection::on_data_chunk_recv_callback(
            nghttp2_session*, std::uint8_t, std::int32_t stream_id, const std::uint8_t* data, std::size_t len, void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            return self->handle_data_chunk(stream_id, data, len);
        }

        int Http2Connection::handle_data_chunk(std::int32_t stream_id, const std::uint8_t* data, std::size_t len)
        {
            auto stream = find_stream(stream_id);
            if (!stream || stream->headers_complete == false)
            {
                return 0;
            }
            if (stream->tunnel.load())
            {
                stream->tunnel_push_data(data, len);
                return 0;
            }
            if (stream->reject_set || stream->header_invalid || stream->dispatched)
            {
                return 0;
            }
            if ((stream->limits.max_body_bytes > 0 && stream->request_data.body.size() + len > stream->limits.max_body_bytes)
                || (connection_body_limit > 0 && total_request_body_bytes + len > connection_body_limit))
            {
                stream->reject_set = true;
                stream->reject_status = 413;
                stream->reject_body = "payload too large";
                total_request_body_bytes -= stream->request_data.body.size();
                stream->request_data.body.clear();
                return 0;
            }
            stream->request_data.body.append(reinterpret_cast<const char*>(data), len);
            total_request_body_bytes += len;
            return 0;
        }

        int Http2Connection::on_stream_close_callback(nghttp2_session*, std::int32_t stream_id, std::uint32_t error_code, void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            return self->handle_stream_close(stream_id, error_code);
        }

        int Http2Connection::handle_stream_close(std::int32_t stream_id, std::uint32_t error_code)
        {
            auto it = streams.find(stream_id);
            if (it == streams.end())
            {
                return 0;
            }
            auto stream = it->second;
            streams.erase(it);
            stream->cancel_handler_timer();
            stream->cancel_cpu();
            stream->closed.store(true);
            if (!stream->suppress_close_notify && !stream->response_finished_io)
            {
                stream->notify_close();
            }
            std::size_t body_bytes = stream->request_data.body.size();
            if (body_bytes > 0)
            {
                total_request_body_bytes -= body_bytes;
                stream->request_data.body.clear();
            }
            stream->reset_outbound();
            if (auto conn = connection.lock())
            {
                conn->unregister_stream(stream.get());
                if (!conn->is_closed())
                {
                    conn->notify_drain_streams();
                }
            }
            (void)error_code;
            return 0;
        }

        Http2Size Http2Connection::data_source_read_callback(
            nghttp2_session*, std::int32_t stream_id, std::uint8_t* buf, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source*,
            void* user_data)
        {
            auto* self = static_cast<Http2Connection*>(user_data);
            auto stream = self->find_stream(stream_id);
            if (!stream)
            {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                return 0;
            }
            return self->read_stream_data(*stream, buf, length, data_flags);
        }

        Http2Size Http2Connection::read_stream_data(Http2Stream& stream, std::uint8_t* buf, std::size_t length, std::uint32_t* data_flags)
        {
            std::size_t written = 0;
            while (written < length && !stream.out_chunks.empty())
            {
                const std::string& front = stream.out_chunks.front();
                std::size_t available = front.size() - stream.out_offset;
                std::size_t take = std::min(available, length - written);
                std::memcpy(buf + written, front.data() + stream.out_offset, take);
                written += take;
                stream.out_offset += take;
                if (stream.out_offset >= front.size())
                {
                    stream.out_chunks.pop_front();
                    stream.out_offset = 0;
                }
            }
            if (written > 0)
            {
                release_buffered(stream, written);
                drain_notify_pending = true;
            }
            if (stream.out_eof && stream.out_chunks.empty())
            {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                return static_cast<Http2Size>(written);
            }
            if (length == 0)
            {
                stream.data_deferred = true;
                return NGHTTP2_ERR_DEFERRED;
            }
            if (written == 0)
            {
                stream.data_deferred = true;
                return NGHTTP2_ERR_DEFERRED;
            }
            return static_cast<Http2Size>(written);
        }

        void Http2Connection::send_early_error(Http2Stream& stream, int status, const std::string& body)
        {
            if (stream.early_response_sent)
            {
                return;
            }
            stream.early_response_sent = true;
            stream.reject_set = true;
            stream.reject_status = status;
            HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            headers.emplace_back("content-length", std::to_string(body.size()));
            stream.started.store(true);
            stream.finished.store(true);
            submit_buffered_response(stream, status, headers, body, false, false);
        }

        bool Http2Connection::submit_buffered_response(
            Http2Stream& stream, int status, const HttpHeaderList& headers, const std::string& body, bool add_content_length, bool flush_now)
        {
            if (!session)
            {
                return false;
            }
            stream.cancel_handler_timer();
            HttpHeaderList normalized;
            if (!stream.prepare_response_headers(status, headers, add_content_length, no_body_status(status) ? 0 : body.size(), normalized))
            {
                reset_stream(stream, NGHTTP2_INTERNAL_ERROR, true);
                if (flush_now)
                {
                    flush_send();
                }
                return false;
            }
            stream.headers_submitted = true;
            stream.response_finished_io = true;
            stream.response_suppressed = no_body_status(status) || stream.request_data.method == "HEAD";
            std::string status_text = std::to_string(status);
            std::string status_name = ":status";
            std::vector<nghttp2_nv> nva;
            nva.reserve(normalized.size() + 1);
            auto push_nv = [&nva](const std::string& name, const std::string& value) {
                nghttp2_nv nv{};
                nv.name = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(name.data()));
                nv.namelen = name.size();
                nv.value = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(value.data()));
                nv.valuelen = value.size();
                nv.flags = NGHTTP2_NV_FLAG_NONE;
                nva.push_back(nv);
            };
            push_nv(status_name, status_text);
            for (const auto& header : normalized)
            {
                push_nv(header.first, header.second);
            }
    #if NGHTTP2_VERSION_NUM >= 0x013c00
            nghttp2_data_provider2 provider{};
    #else
            nghttp2_data_provider provider{};
    #endif
            provider.source.ptr = nullptr;
            provider.read_callback = &Http2Connection::data_source_read_callback;
            int rv = 0;
            if (stream.response_suppressed || body.empty())
            {
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                rv = nghttp2_submit_response2(session, stream.stream_id, nva.data(), nva.size(), nullptr);
    #else
                rv = nghttp2_submit_response(session, stream.stream_id, nva.data(), nva.size(), nullptr);
    #endif
            }
            else
            {
                stream.release_outbound_bytes();
                stream.out_chunks.clear();
                stream.out_offset = 0;
                stream.out_chunks.push_back(body);
                stream.buffered_out_bytes.fetch_add(body.size());
                add_total_buffered(body.size());
                stream.out_eof = true;
                stream.data_deferred = false;
                stream.streaming = false;
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                rv = nghttp2_submit_response2(session, stream.stream_id, nva.data(), nva.size(), &provider);
    #else
                rv = nghttp2_submit_response(session, stream.stream_id, nva.data(), nva.size(), &provider);
    #endif
            }
            if (rv != 0)
            {
                handle_session_error(rv);
                return false;
            }
            if (flush_now)
            {
                flush_send();
            }
            return true;
        }

        bool Http2Connection::begin_streaming_response(Http2Stream& stream, int status, const HttpHeaderList& headers)
        {
            if (!session)
            {
                return false;
            }
            HttpHeaderList normalized;
            if (!stream.prepare_response_headers(status, headers, false, 0, normalized))
            {
                reset_stream(stream, NGHTTP2_INTERNAL_ERROR, true);
                return false;
            }
            stream.headers_submitted = true;
            stream.streaming = true;
            stream.response_suppressed = no_body_status(status) || stream.request_data.method == "HEAD";
            std::string status_text = std::to_string(status);
            std::string status_name = ":status";
            std::vector<nghttp2_nv> nva;
            nva.reserve(normalized.size() + 1);
            auto push_nv = [&nva](const std::string& name, const std::string& value) {
                nghttp2_nv nv{};
                nv.name = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(name.data()));
                nv.namelen = name.size();
                nv.value = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(value.data()));
                nv.valuelen = value.size();
                nv.flags = NGHTTP2_NV_FLAG_NONE;
                nva.push_back(nv);
            };
            push_nv(status_name, status_text);
            for (const auto& header : normalized)
            {
                push_nv(header.first, header.second);
            }
            int rv = 0;
            if (stream.response_suppressed)
            {
                stream.response_finished_io = true;
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                rv = nghttp2_submit_response2(session, stream.stream_id, nva.data(), nva.size(), nullptr);
    #else
                rv = nghttp2_submit_response(session, stream.stream_id, nva.data(), nva.size(), nullptr);
    #endif
            }
            else
            {
                stream.out_chunks.clear();
                stream.out_offset = 0;
                stream.out_eof = false;
                stream.data_deferred = false;
                stream.response_finished_io = false;
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                nghttp2_data_provider2 provider{};
    #else
                nghttp2_data_provider provider{};
    #endif
                provider.source.ptr = nullptr;
                provider.read_callback = &Http2Connection::data_source_read_callback;
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                rv = nghttp2_submit_response2(session, stream.stream_id, nva.data(), nva.size(), &provider);
    #else
                rv = nghttp2_submit_response(session, stream.stream_id, nva.data(), nva.size(), &provider);
    #endif
            }
            if (rv != 0)
            {
                handle_session_error(rv);
                return false;
            }
            return true;
        }

        void Http2Connection::dispatch_stream(Http2Stream& stream)
        {
            assert_on_io();
            if (stream.dispatched || stream.closed.load() || stream.header_invalid || stream.reject_set)
            {
                return;
            }
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            auto core = conn->lock_server();
            if (!core)
            {
                stream.send(503, {}, "server unavailable");
                return;
            }
    #if SELENITE_HTTP_HAS_ZLIB
            RuntimeCpuPool* pool = core->options.cpu_pool;
            if (pool != nullptr && pool->enabled())
            {
                int plan_reject_status = 0;
                std::string plan_reject_body;
                RequestDecodePlan plan = plan_request_decode(stream.request_data, plan_reject_status, plan_reject_body);
                if (plan.action == RequestDecodeAction::gzip || plan.action == RequestDecodeAction::deflate)
                {
                    stream.request_data.content_encoding = plan.coding;
                    const bool gzip = plan.action == RequestDecodeAction::gzip;
                    const std::size_t job_bytes = estimate_request_decode_job_bytes(stream.request_data.body, gzip, stream.limits.max_body_bytes);
                    if (pool->admit_job(job_bytes, core->options.effective_io_workers, pool->cpu_budget(), core->options.cpu_decode_offload_min_bytes)
                        && submit_request_decode_job(
                            std::static_pointer_cast<HttpStream>(stream.shared_from_this()), stream.request_data,
                            plan.action == RequestDecodeAction::gzip, stream.limits.max_body_bytes, *pool))
                    {
                        stream.dispatched = true;
                        return;
                    }
                    stream.request_data.content_encoding.clear();
                }
            }
    #endif
            std::size_t compressed_body_size = stream.request_data.body.size();
            int reject_status = 0;
            std::string reject_body;
            if (!decode_request_body(stream.request_data, stream.limits, reject_status, reject_body))
            {
                stream.dispatched = true;
                send_early_error(stream, reject_status, reject_body);
                return;
            }
            std::size_t decoded_body_size = stream.request_data.body.size();
            if (decoded_body_size >= compressed_body_size)
            {
                total_request_body_bytes += decoded_body_size - compressed_body_size;
            }
            else
            {
                total_request_body_bytes -= compressed_body_size - decoded_body_size;
            }
            dispatch_stream_handler(stream, core);
        }

        void Http2Connection::dispatch_stream_handler(Http2Stream& stream, const std::shared_ptr<HttpServerCore>& core)
        {
            stream.dispatched = true;
            const long timeout_ms = stream.limits.handler_timeout_ms;
            const auto dispatched_at = std::chrono::steady_clock::now();
            try
            {
                core->handler(stream.shared_from_this());
            }
            catch (...)
            {
                if (stream.started.load() && !stream.finished.load())
                {
                    stream.abort();
                }
                else if (!stream.started.load())
                {
                    stream.send(500, {}, "internal server error");
                }
            }
            if (!stream.finished.load() && !stream.closed.load() && timeout_ms > 0)
            {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - dispatched_at).count();
                const long remaining = timeout_ms - static_cast<long>(elapsed);
                auto self = std::static_pointer_cast<Http2Stream>(stream.shared_from_this());
                if (remaining <= 0)
                {
                    self->handle_handler_timeout();
                }
                else
                {
                    stream.arm_handler_timer(remaining, [self]() { self->handle_handler_timeout(); });
                }
            }
        }

        void Http2Connection::complete_stream_decode(
            Http2Stream& stream, RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size)
        {
            assert_on_io();
            if (stream.closed.load())
            {
                return;
            }
            auto conn = connection.lock();
            if (!conn || conn->is_closed() || !conn->is_stream_active(&stream))
            {
                return;
            }
            if (outcome == RequestDecodeOutcome::cancelled)
            {
                return;
            }
            if (outcome != RequestDecodeOutcome::ok)
            {
                stream.dispatched = true;
                const int reject_status = outcome == RequestDecodeOutcome::too_large ? 413 : 400;
                const std::string reject_body = outcome == RequestDecodeOutcome::too_large ? "payload too large" : "malformed compressed body";
                send_early_error(stream, reject_status, reject_body);
                return;
            }
            auto core = conn->lock_server();
            if (!core)
            {
                stream.send(503, {}, "server unavailable");
                return;
            }
            stream.request_data.body = std::move(decoded);
            const std::size_t decoded_body_size = stream.request_data.body.size();
            if (decoded_body_size >= compressed_size)
            {
                total_request_body_bytes += decoded_body_size - compressed_size;
            }
            else
            {
                total_request_body_bytes -= compressed_size - decoded_body_size;
            }
            dispatch_stream_handler(stream, core);
        }

        void Http2Connection::reset_stream(Http2Stream& stream, std::uint32_t error_code, bool suppress_close_notify)
        {
            assert_on_io();
            stream.local_reset = true;
            if (suppress_close_notify)
            {
                stream.suppress_close_notify = true;
            }
            stream.cancel_handler_timer();
            stream.cancel_cpu();
            stream.closed.store(true);
            stream.reset_outbound();
            if (auto conn = connection.lock())
            {
                if (!conn->is_closed())
                {
                    conn->notify_drain_streams();
                }
            }
            if (!session)
            {
                return;
            }
            int rv = nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, stream.stream_id, error_code);
            if (rv != 0)
            {
                pending_session_error = rv;
            }
        }

        std::shared_ptr<HttpProtocol> create_http2_protocol(std::weak_ptr<HttpConnection> conn)
        {
            return std::make_shared<Http2Connection>(std::move(conn));
        }
#else
        std::shared_ptr<HttpProtocol> create_http2_protocol(std::weak_ptr<HttpConnection>)
        {
            return nullptr;
        }
#endif
    } // namespace http_detail
} // namespace selenite
