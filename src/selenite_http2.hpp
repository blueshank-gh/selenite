#pragma once

#include "selenite_http_internal.hpp"

#if SELENITE_ENABLE_HTTP2
    #if defined(_MSC_VER) && !defined(NGHTTP2_NO_SSIZE_T)
        #include <BaseTsd.h>
        #ifndef _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
            #define _SSIZE_T_DEFINED
        #endif
    #endif
    #include <nghttp2/nghttp2.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace selenite
{
    namespace http_detail
    {
#if SELENITE_ENABLE_HTTP2
    #if NGHTTP2_VERSION_NUM >= 0x013c00
        using Http2Size = nghttp2_ssize;
    #else
        using Http2Size = ssize_t;
    #endif

        inline constexpr std::uint32_t kHttp2HandlerTimeoutErrorCode = NGHTTP2_INTERNAL_ERROR;
        inline constexpr std::uint32_t kHttp2HandlerAbortErrorCode = NGHTTP2_CANCEL;

        struct Http2Connection;

        struct Http2Stream final : HttpStream
        {
            std::int32_t stream_id = 0;
            std::weak_ptr<Http2Connection> protocol;
            HttpServerTunables limits;

            bool headers_complete = false;
            bool seen_regular = false;
            bool header_invalid = false;
            bool forbidden_header = false;
            bool ws_upgrade_hint = false;
            bool ws_connection_hint = false;
            bool has_sec_websocket_key = false;

            bool has_method = false;
            bool has_scheme = false;
            bool has_path = false;
            bool has_authority = false;
            bool has_protocol = false;
            std::string method_value;
            std::string scheme_value;
            std::string path_value;
            std::string authority_value;
            std::string protocol_value;

            std::size_t header_bytes = 0;
            std::size_t header_list_size = 0;
            std::size_t header_count = 0;
            std::size_t host_count = 0;
            std::string host_value;
            std::size_t content_length_count = 0;
            std::uint64_t content_length_value = 0;
            bool content_length_valid = true;

            bool reject_set = false;
            int reject_status = 0;
            std::string reject_body;
            bool early_response_sent = false;
            bool dispatched = false;

            bool headers_submitted = false;
            bool response_finished_io = false;
            bool response_suppressed = false;
            bool streaming = false;
            bool out_eof = false;
            bool data_deferred = false;
            bool remote_reset = false;
            bool suppress_close_notify = false;
            bool local_reset = false;

            std::deque<std::string> out_chunks;
            std::size_t out_offset = 0;
            std::atomic<std::size_t> buffered_out_bytes{ 0 };

            std::atomic<bool> tunnel{ false };
            std::atomic<bool> tunnel_closed{ false };
            std::mutex tunnel_mutex;
            std::deque<std::string> tunnel_read_chunks;
            std::size_t tunnel_read_offset = 0;
            asio::mutable_buffer tunnel_read_buffer;
            std::function<void(const asio::error_code&, std::size_t)> tunnel_read_handler;
            bool tunnel_remote_eof = false;
            std::function<void()> tunnel_drain_callback;
            std::size_t tunnel_drain_bytes = 0;

            Http2Stream(std::weak_ptr<HttpConnection> conn, asio::io_context& io, std::int32_t id, std::weak_ptr<Http2Connection> proto);

            const HttpRequest& request() const override;
            bool upgrade_websocket(const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded) override;
            std::size_t pending_write_bytes() const override;
            bool is_drain_ready() const override;
            bool drain_resume_ready() const override;
            void notify_drain() override;

            bool tunnel_open() const;
            void tunnel_push_data(const std::uint8_t* data, std::size_t len);
            void tunnel_notify_eof();
            void tunnel_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            bool tunnel_write(const std::string& data);
            std::size_t tunnel_write_available() const;
            void tunnel_set_drain_callback(std::size_t bytes, std::function<void()> callback);
            void tunnel_finish();
            void tunnel_fail_reads();

            void add_header(
                const std::uint8_t* name, std::size_t namelen, const std::uint8_t* value, std::size_t valuelen, const HttpServerTunables& limits);
            void finalize_request_headers(HttpConnection& conn, const HttpServerTunables& options);

            void dispatch_request();
            void complete_request_decode(RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size) override;
            void handle_handler_timeout() override;
            void reset_outbound();
            void release_outbound_bytes();

            bool prepare_response_headers(
                int status, const HttpHeaderList& headers, bool add_content_length, std::size_t body_length, HttpHeaderList& normalized) const;

        protected:
            void handle_send_action(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body) override;
            void handle_start_stream_action(HttpConnection& conn, int status, const HttpHeaderList& headers) override;
            void handle_write_chunk_action(HttpConnection& conn, std::string data) override;
            void handle_finish_stream_action(HttpConnection& conn, const std::string& final_chunk) override;
            void handle_upgrade_action(
                HttpConnection& conn, const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded) override;
            void handle_abort_action(HttpConnection& conn) override;
            bool queue_write_chunk(const std::string& data) override;

        private:
            bool begin_streaming(HttpConnection& conn, int status, const HttpHeaderList& headers);
            bool tunnel_write_ready(std::size_t bytes) const;
            void append_outbound_reserved(const std::string& data);
            void append_outbound_unreserved(const std::string& data);
        };

        struct Http2Connection final : HttpProtocol, std::enable_shared_from_this<Http2Connection>
        {
            std::weak_ptr<HttpConnection> connection;
            nghttp2_session* session = nullptr;
            std::array<char, 16384> read_buffer{};
            bool reading = false;
            bool close_after_write = false;
            bool extended_connect_enabled = false;
            bool peer_goaway = false;
            bool local_goaway = false;
            bool shutting_down = false;
            int pending_session_error = 0;
            bool drain_notify_pending = false;
            HttpServerTunables tunables;
            std::size_t connection_buffer_limit = 0;
            std::size_t connection_body_limit = 0;
            std::size_t total_request_body_bytes = 0;
            std::atomic<std::size_t> total_buffered_out_bytes{ 0 };
            std::chrono::steady_clock::time_point stream_window_start;
            std::size_t streams_opened_in_window = 0;
            std::unordered_map<std::int32_t, std::shared_ptr<Http2Stream>> streams;

            explicit Http2Connection(std::weak_ptr<HttpConnection> conn);
            ~Http2Connection() override;
            void assert_on_io() const;

            void start() override;
            void begin_shutdown(long timeout_ms) override;
            void on_writes_drained(HttpConnection& conn) override;
            void on_connection_closed() override;
            void update_tunables(const HttpServerTunables& limits) override;
            void recompute_limits();
            void submit_settings_update(bool stream_limit_changed, bool header_list_changed);

            std::shared_ptr<Http2Stream> find_stream(std::int32_t stream_id) const;
            void start_read();
            void handle_read(const std::shared_ptr<HttpConnection>& conn, const asio::error_code& error, std::size_t bytes);
            void handle_recv_error(long error_code);
            void flush_send();
            void handle_session_error(int error_code);
            void maybe_close_after_write();
            void maybe_close_when_idle();
            bool consume_stream_open_quota();
            bool try_reserve_stream_write(Http2Stream& stream, std::size_t bytes);
            void add_buffered_unchecked(Http2Stream& stream, std::size_t bytes);
            void release_buffered(Http2Stream& stream, std::size_t bytes);
            void add_total_buffered(std::size_t bytes);
            void release_total_buffered(std::size_t bytes);
            std::size_t stream_write_available(const Http2Stream& stream) const;
            bool stream_drain_ready(const Http2Stream& stream) const;
            bool stream_drain_resume_ready(const Http2Stream& stream) const;
            void notify_drain_if_needed();
            void abort_all_streams();
            void cancel_connection_error(int h2_error);

            bool submit_buffered_response(
                Http2Stream& stream, int status, const HttpHeaderList& headers, const std::string& body, bool add_content_length, bool flush_now);
            bool begin_streaming_response(Http2Stream& stream, int status, const HttpHeaderList& headers);
            void send_early_error(Http2Stream& stream, int status, const std::string& body);
            void dispatch_stream(Http2Stream& stream);
            void complete_stream_decode(Http2Stream& stream, RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size);
            void dispatch_stream_handler(Http2Stream& stream, const std::shared_ptr<HttpServerCore>& core);
            void reset_stream(Http2Stream& stream, std::uint32_t error_code, bool suppress_close_notify);
            void remove_stream(const Http2Stream* stream, std::int32_t stream_id);

            static Http2Size send_callback(nghttp2_session* session, const std::uint8_t* data, std::size_t length, int flags, void* user_data);
            static int on_begin_headers_callback(nghttp2_session* session, const nghttp2_frame* frame, void* user_data);
            static int on_header_callback(
                nghttp2_session* session, const nghttp2_frame* frame, const std::uint8_t* name, std::size_t namelen, const std::uint8_t* value,
                std::size_t valuelen, std::uint8_t flags, void* user_data);
            static int on_frame_recv_callback(nghttp2_session* session, const nghttp2_frame* frame, void* user_data);
            static int on_data_chunk_recv_callback(
                nghttp2_session* session, std::uint8_t flags, std::int32_t stream_id, const std::uint8_t* data, std::size_t len, void* user_data);
            static int on_stream_close_callback(nghttp2_session* session, std::int32_t stream_id, std::uint32_t error_code, void* user_data);
            static Http2Size data_source_read_callback(
                nghttp2_session* session, std::int32_t stream_id, std::uint8_t* buf, std::size_t length, std::uint32_t* data_flags,
                nghttp2_data_source* source, void* user_data);

            Http2Size read_stream_data(Http2Stream& stream, std::uint8_t* buf, std::size_t length, std::uint32_t* data_flags);
            int handle_begin_headers(const nghttp2_frame* frame);
            int handle_frame_recv(const nghttp2_frame* frame);
            int handle_data_chunk(std::int32_t stream_id, const std::uint8_t* data, std::size_t len);
            int handle_stream_close(std::int32_t stream_id, std::uint32_t error_code);
        };
#endif
    } // namespace http_detail
} // namespace selenite
