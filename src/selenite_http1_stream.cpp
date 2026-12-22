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
        Http1Stream::Http1Stream(std::weak_ptr<HttpConnection> conn, asio::io_context& io, HttpRequest req)
            : HttpStream(std::move(conn), io, std::move(req))
        {
            request_data.headers.reserve(8);
        }

        void Http1Stream::reset_for_request(HttpConnection& conn)
        {
            if (cpu_cancel || compression_pipeline)
            {
                cancel_cpu();
                compression_pipeline.reset();
            }
            if (close_callback || timeout_callback || drain_callback)
            {
                close_callback = nullptr;
                timeout_callback = nullptr;
                drain_callback = nullptr;
            }
            drain_callback_set.store(false, std::memory_order_relaxed);
            drain_pending = false;
            closed.store(false, std::memory_order_relaxed);
            started.store(false, std::memory_order_relaxed);
            finished.store(false, std::memory_order_relaxed);
            upgraded.store(false, std::memory_order_relaxed);
            close_notified.store(false, std::memory_order_relaxed);
            timeout_notified.store(false, std::memory_order_relaxed);
            handler_deadline_ns.store(0, std::memory_order_relaxed);
            request_data.method.clear();
            request_data.target.clear();
            request_data.path.clear();
            request_data.query.clear();
            request_data.http_version.clear();
            request_data.headers.clear();
            request_data.body.clear();
            request_data.content_encoding.clear();
            request_data.remote_addr.clear();
            request_data.remote_port = 0;
            request_data.keep_alive = true;
            request_data.upgrade = false;
            request_data.secure = false;
            request_data.extended_connect = false;
            request_data.protocol.clear();
            raw_url.clear();
            header_name.clear();
            header_value.clear();
            header_phase = HeaderPhase::none;
            header_bytes = 0;
            header_count = 0;
            host_count = 0;
            host_value.clear();
            content_length_count = 0;
            content_length_value = 0;
            transfer_encoding_count = 0;
            transfer_encoding_value.clear();
            connection_close = false;
            connection_keep_alive = false;
            connection_upgrade = false;
            has_upgrade = false;
            has_expect_header = false;
            has_content_encoding = false;
            has_transfer_encoding = false;
            content_length_valid = true;
            body_expected = false;
            waiting_response = false;
            reject_keep_alive = false;
            reject_status = 0;
            reject_body.clear();
            response_started = false;
            response_finished = false;
            response_chunked = false;
            response_close_delimited = false;
            suppress_body = false;
            close_after_response = false;
            finish_queued = false;
            upgrade_queued = false;
            upgrade_index = 0;
            upgrade_protocol.clear();
            upgrade_headers.clear();
            upgrade_handler = nullptr;
            const auto& limits = conn.current_tunables();
            if (limits)
            {
                capture_request_limits(*limits);
            }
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
                    if (has_token(header_value, "upgrade"))
                    {
                        connection_upgrade = true;
                    }
                }
                else if (header_name_is(header_name, "upgrade"))
                {
                    has_upgrade = true;
                }
                else if (header_name_is(header_name, "expect"))
                {
                    has_expect_header = true;
                }
                else if (header_name_is(header_name, "content-encoding"))
                {
                    has_content_encoding = true;
                }
                request_data.headers.emplace_back(std::move(header_name), std::move(header_value));
            }
            header_name.clear();
            header_value.clear();
            header_phase = HeaderPhase::none;
        }

        int Http1Stream::on_headers_complete(llhttp_t* parser_ptr)
        {
            finalize_header();
            const char* method_name = llhttp_method_name(static_cast<llhttp_method_t>(parser_ptr->method));
            if (method_name != nullptr && (std::strcmp(method_name, "CONNECT") == 0 || std::strcmp(method_name, "TRACE") == 0))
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
            const std::string* expect_header = has_expect_header ? request_data.find_header("expect") : nullptr;
            if (expect_header != nullptr)
            {
                std::string expect = trim_ows(*expect_header);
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
            }
            body_expected = has_transfer_encoding || content_length_value > 0;
            if (body_expected)
            {
                auto conn = lock_connection();
                if (conn)
                {
                    const auto& limits = conn->current_tunables();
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
            request_data.upgrade = has_upgrade && connection_upgrade;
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

        int Http1Stream::on_message_complete(llhttp_t* parser_ptr, HttpConnection& conn)
        {
            finalize_header();
            request_data.method = llhttp_method_name(static_cast<llhttp_method_t>(parser_ptr->method));
            request_data.http_version.clear();
            request_data.http_version.push_back(static_cast<char>('0' + (parser_ptr->http_major % 10)));
            request_data.http_version.push_back('.');
            request_data.http_version.push_back(static_cast<char>('0' + (parser_ptr->http_minor % 10)));
            request_data.target = std::move(raw_url);
            std::string_view path_view(request_data.target);
            if (path_view.rfind("http://", 0) == 0 || path_view.rfind("https://", 0) == 0)
            {
                std::size_t scheme = path_view.find("://") + 3;
                std::size_t slash = path_view.find('/', scheme);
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
                reject_status = 400;
                reject_body = "invalid request target";
                return HPE_USER;
            }
            if (conn.stream)
            {
                request_data.remote_addr = conn.stream->peer_address();
                request_data.remote_port = conn.stream->peer_port();
                request_data.secure = conn.stream->using_tls();
            }
            conn.cancel_phase_timer();
            cancel_handler_timer();
            dispatch_request(conn);
            return request_data.upgrade ? 0 : HPE_PAUSED;
        }

        void Http1Stream::dispatch_request(HttpConnection& conn)
        {
            auto core = conn.lock_server();
            if (!core)
            {
                send_simple_error(conn, 503, "server unavailable");
                return;
            }
#if SELENITE_HTTP_HAS_ZLIB
            RuntimeCpuPool* pool = core->options.cpu_pool;
            if (has_content_encoding && pool != nullptr && pool->enabled())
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
            if (has_content_encoding)
            {
                int reject_status = 0;
                std::string reject_body;
                if (!decode_request_body(request_data, request_limits, reject_status, reject_body))
                {
                    waiting_response = true;
                    response_started = false;
                    response_finished = false;
                    HttpHeaderList reject_headers;
                    reject_headers.emplace_back("content-type", "text/plain");
                    exchange_send_internal(conn, reject_status, reject_headers, reject_body);
                    notify_request_dispatched(conn);
                    return;
                }
            }
            dispatch_ready_request(conn, core);
        }

        void Http1Stream::dispatch_ready_request(HttpConnection& conn, const std::shared_ptr<HttpServerCore>& core)
        {
            waiting_response = true;
            response_started = false;
            response_finished = false;
            const auto& limits = conn.current_tunables();
            const long timeout_ms = limits ? limits->handler_timeout_ms : 30000;
            const auto dispatched_at = std::chrono::steady_clock::now();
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
            if (!finished.load() && !closed.load() && timeout_ms > 0)
            {
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - dispatched_at).count();
                const long remaining = timeout_ms - static_cast<long>(elapsed);
                if (remaining <= 0)
                {
                    handle_handler_timeout();
                }
                else
                {
                    const std::uint64_t deadline = static_cast<std::uint64_t>(
                                                       std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count())
                        + static_cast<std::uint64_t>(remaining) * 1000000ull;
                    handler_deadline_ns.store(deadline, std::memory_order_release);
                    conn.note_handler_deadline(deadline);
                }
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

        void Http1Stream::prepare_send_payload(
            int status, const HttpHeaderList& headers, const std::string& body, std::string& out, bool& suppress, bool& close_after)
        {
            const bool no_body_status = (status >= 100 && status < 200) || status == 204 || status == 304;
            suppress = no_body_status || request_data.method == "HEAD";
            close_after = !request_data.keep_alive || request_data.upgrade;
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
                        close_after = true;
                    }
                }
            }
            build_response_head(
                out, status, headers, has_content_length, has_transfer_encoding, has_connection, no_body_status ? 0 : body.size(), false,
                close_after);
            if (!suppress && !body.empty())
            {
                out.append(body);
            }
        }

        void Http1Stream::apply_prepared_send(HttpConnection& conn, std::string wire, bool suppress, bool close_after)
        {
            if (conn.is_closed() || !conn.is_stream_active(this) || response_started)
            {
                closed.store(true);
                return;
            }
            response_started = true;
            response_finished = true;
            cancel_handler_timer();
            suppress_body = suppress;
            close_after_response = close_after;
            if (!conn.writing && conn.write_chunks.empty() && conn.write_offset == 0)
            {
                conn.active_write = std::move(wire);
                conn.pending_write_bytes += conn.active_write.size();
                conn.start_write();
            }
            else
            {
                conn.append_output(std::move(wire));
            }
            conn.pending_write_done();
        }

        ConnectionAction Http1Stream::make_send_action(std::shared_ptr<HttpStream> self, int status, HttpHeaderList&& headers, std::string&& body)
        {
            std::string wire;
            bool suppress = false;
            bool close_after = false;
            prepare_send_payload(status, headers, body, wire, suppress, close_after);
            return [self = std::move(self), wire = std::move(wire), suppress, close_after](HttpConnection& conn) mutable {
                static_cast<Http1Stream&>(*self).apply_prepared_send(conn, std::move(wire), suppress, close_after);
            };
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
            std::string out;
            bool suppress = false;
            bool close_after = false;
            prepare_send_payload(status, headers, body, out, suppress, close_after);
            suppress_body = suppress;
            close_after_response = close_after;
            if (!conn.writing && conn.write_chunks.empty() && conn.write_offset == 0)
            {
                conn.active_write = std::move(out);
                conn.pending_write_bytes += conn.active_write.size();
                conn.start_write();
            }
            else
            {
                conn.append_output(std::move(out));
            }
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
            std::string head;
            build_response_head(
                head, status, headers, has_content_length, has_transfer_encoding, has_connection, 0, response_chunked || response_close_delimited,
                close_after_response);
            conn.append_output(std::move(head));
        }

        void Http1Stream::build_response_head(
            std::string& out, int status, const HttpHeaderList& headers, bool has_content_length, bool has_transfer_encoding, bool has_connection,
            std::size_t body_length, bool streaming, bool close_connection)
        {
            const bool no_body_status = (status >= 100 && status < 200) || status == 204 || status == 304;
            std::size_t reserve = 160;
            if (!streaming && !no_body_status)
            {
                reserve += body_length;
            }
            for (const auto& header : headers)
            {
                reserve += header.first.size() + header.second.size() + 4;
            }
            out.reserve(out.size() + reserve);
            char number[32];
            out += "HTTP/1.1 ";
            auto status_result = std::to_chars(number, number + sizeof(number), status);
            out.append(number, status_result.ptr);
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
                    auto length_result = std::to_chars(number, number + sizeof(number), body_length);
                    out.append(number, length_result.ptr);
                    out += "\r\n";
                }
            }
            if (!has_connection)
            {
                if (close_connection)
                {
                    out += "Connection: close\r\n";
                }
                else if (request_data.http_version == "1.0")
                {
                    out += "Connection: keep-alive\r\n";
                }
            }
            out += "\r\n";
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
