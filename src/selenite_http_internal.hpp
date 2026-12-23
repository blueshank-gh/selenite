#pragma once

#include "selenite_http_server.hpp"
#include "selenite_inline_callback.hpp"

#include <llhttp.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace selenite
{
    struct RuntimeCpuCancel;
    struct RuntimeCpuPool;

    namespace http_detail
    {
        std::uint64_t timeout_deadline_ns(long ms);
        std::string to_lower(std::string value);
        std::string trim_ows(const std::string& value);
        std::vector<std::string> split_tokens(const std::string& value);
        bool has_token(const std::string& value, const char* wanted);
        const char* reason_phrase(int status);
        bool hex_value(char c, int& out);
        bool decode_path(std::string_view raw, std::string& out);
        bool valid_host_header(const std::string& value);
        bool parse_content_length(const std::string& value, std::uint64_t& out);

        inline bool header_name_is(const std::string& name, const char* lower)
        {
            const std::size_t length = std::char_traits<char>::length(lower);
            if (name.size() != length)
            {
                return false;
            }
            for (std::size_t i = 0; i < length; ++i)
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

        bool decode_request_body(HttpRequest& request, const HttpServerTunables& options, int& reject_status, std::string& reject_body);

        enum class CompressionAction
        {
            none,
            compress,
            reject_406
        };

        enum class CompressionCodec
        {
            none,
            gzip,
            deflate,
            brotli,
            zstd
        };

        struct CompressionPlan
        {
            CompressionAction action = CompressionAction::none;
            CompressionCodec codec = CompressionCodec::none;
            HttpHeaderList headers;
        };

        bool response_compression_available();
        CompressionPlan plan_response_compression(
            const HttpRequest& request, int status, const HttpHeaderList& headers, const HttpServerTunables& options, bool streaming,
            std::size_t body_size);
        std::string plain_406_body();
        HttpHeaderList plain_error_headers();
        void set_header(HttpHeaderList& headers, const std::string& name, const std::string& value);
        bool compress_buffer(
            CompressionCodec codec, const std::string& input, std::string& out, const std::shared_ptr<RuntimeCpuCancel>& cancel = nullptr);

        enum class StreamCompressionResult
        {
            ok,
            queue_full,
            error
        };

        enum class RequestDecodeAction
        {
            none,
            identity,
            gzip,
            deflate,
            reject
        };

        struct RequestDecodePlan
        {
            RequestDecodeAction action = RequestDecodeAction::none;
            std::string coding;
        };

        enum class RequestDecodeOutcome
        {
            ok,
            malformed,
            too_large,
            cancelled
        };

        RequestDecodePlan plan_request_decode(const HttpRequest& request, int& reject_status, std::string& reject_body);
        std::size_t estimate_request_decode_job_bytes(const std::string& body, bool gzip, std::size_t cap);

        struct HttpCompressionState;
        struct StreamCompressionPipeline;
        struct HttpServerCore;
        struct HttpConnection;
        struct HttpStream;
        struct HttpActionScheduler;

        using ConnectionAction = InlineCallback<void(HttpConnection&)>;

        struct HttpHeaderSpan
        {
            using value_type = std::pair<std::string, std::string>;
            const value_type* data = nullptr;
            std::size_t count = 0;

            const value_type* begin() const
            {
                return data;
            }

            const value_type* end() const
            {
                return data + count;
            }

            std::size_t size() const
            {
                return count;
            }

            bool empty() const
            {
                return count == 0;
            }
        };

        struct HttpProtocol
        {
            virtual ~HttpProtocol() = default;
            virtual void start() = 0;

            virtual void begin_shutdown(long timeout_ms)
            {
                (void)timeout_ms;
            }

            virtual void on_request_dispatched(HttpConnection& conn)
            {
                (void)conn;
            }

            virtual void on_writes_drained(HttpConnection& conn)
            {
                (void)conn;
            }

            virtual void on_connection_closed()
            {
            }

            virtual void update_tunables(const HttpServerTunables&)
            {
            }
        };

        struct HttpStream : HttpExchange
        {
            std::weak_ptr<HttpConnection> connection;
            HttpRequest request_data;
            std::atomic<bool> closed{ false };
            std::atomic<bool> started{ false };
            std::atomic<bool> finished{ false };
            std::atomic<bool> upgraded{ false };
            std::atomic<bool> close_notified{ false };
            std::atomic<bool> timeout_notified{ false };
            std::mutex callback_mutex;
            std::function<void()> close_callback;
            std::function<void()> timeout_callback;
            std::function<void()> combined_callback;
            std::function<void()> drain_callback;
            std::atomic<bool> drain_callback_set{ false };
            bool drain_pending = false;
            asio::io_context* stream_io = nullptr;
            std::atomic<std::uint64_t> handler_deadline_ns{ 0 };
            std::shared_ptr<StreamCompressionPipeline> compression_pipeline;
            std::mutex cpu_mutex;
            std::shared_ptr<RuntimeCpuCancel> cpu_cancel;

            HttpStream(std::weak_ptr<HttpConnection> conn, asio::io_context& io);
            ~HttpStream() override;

            const HttpRequest& request() const override;
            bool send(int status, const HttpHeaderList& headers, const std::string& body) override;
            bool send(int status, HttpHeaderList&& headers, std::string&& body) override;
            bool send_view(int status, HttpHeaderList&& headers, std::string_view body) override;
            bool send_direct(int status, std::pair<std::string, std::string>* headers, std::size_t header_count, std::string_view body) override;
            bool send_impl(int status, HttpHeaderList headers, std::string body);
            bool start_stream(int status, const HttpHeaderList& headers) override;
            bool write_chunk(const std::string& data) override;
            bool finish_stream(const std::string& final_chunk) override;
            bool upgrade_websocket(const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded) override;
            bool is_closed() const override;
            bool is_started() const override;
            bool is_finished() const override;
            std::size_t pending_write_bytes() const override;
            bool is_drain_ready() const override;
            virtual bool drain_resume_ready() const;
            void set_close_callback(std::function<void()> callback) override;
            void set_timeout_callback(std::function<void()> callback) override;
            void set_close_and_timeout_callback(std::function<void()> callback) override;
            void set_drain_callback(std::function<void()> callback) override;
            void abort() override;

            void notify_close();
            void notify_timeout();
            virtual void notify_drain();
            virtual void handle_handler_timeout() = 0;
            void assert_on_io() const;
            std::shared_ptr<HttpConnection> lock_connection() const;
            std::shared_ptr<HttpServerCore> lock_server() const;
            void arm_handler_timer(long ms);
            void cancel_handler_timer();
            void set_cpu_cancel(const std::shared_ptr<RuntimeCpuCancel>& cancel);
            void clear_cpu_cancel();
            void cancel_cpu();
            std::size_t pipeline_pending_bytes() const;
            bool pipeline_emit_chunk(const std::string& data);
            void pipeline_emit_finish(const std::string& final_chunk);
            void pipeline_schedule_flush();
            void pipeline_flush_on_shard();
            void pipeline_complete_job(
                std::uint64_t seq, std::size_t reservation, bool finish, std::unique_ptr<HttpCompressionState> state, std::string output, bool ok);
            void pipeline_abort_if_error();
            void notify_drain_callback_only();
            void mark_drain_notify_needed();
            void complete_send_action(HttpConnection& conn, int status, HttpHeaderList headers, std::string body);
            virtual void complete_request_decode(RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size) = 0;

        protected:
            virtual ConnectionAction make_send_action(std::shared_ptr<HttpStream> self, int status, HttpHeaderList&& headers, std::string&& body);
            virtual void handle_send_action(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body) = 0;
            virtual void handle_send_action_view(HttpConnection& conn, int status, HttpHeaderSpan headers, std::string_view body);

            virtual bool supports_direct_send() const
            {
                return false;
            }

            virtual void handle_start_stream_action(HttpConnection& conn, int status, const HttpHeaderList& headers) = 0;
            virtual void handle_write_chunk_action(HttpConnection& conn, std::string data) = 0;
            virtual void handle_finish_stream_action(HttpConnection& conn, const std::string& final_chunk) = 0;
            virtual void handle_upgrade_action(
                HttpConnection& conn, const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded)
                = 0;
            virtual void handle_abort_action(HttpConnection& conn);
            virtual bool queue_write_chunk(const std::string& data);
        };

        bool setup_stream_compression(
            HttpStream& stream, CompressionCodec codec, RuntimeCpuPool* pool, std::size_t io_workers, std::size_t cpu_budget,
            std::size_t min_chunk_bytes, std::size_t max_queued_bytes);
        StreamCompressionResult stream_compression_write(HttpStream& stream, const std::string& data);
        StreamCompressionResult stream_compression_finish(HttpStream& stream, const std::string& final_chunk);
        void stream_compression_cancel(HttpStream& stream);

        bool submit_request_decode_job(
            const std::shared_ptr<HttpStream>& stream, HttpRequest& request, bool gzip, std::size_t cap, RuntimeCpuPool& pool);

        struct Http1Stream final : HttpStream
        {
            HttpServerTunables request_limits;
            std::string raw_url;
            std::string header_name;
            std::string header_value;
            enum class HeaderPhase
            {
                none,
                name,
                value
            };
            HeaderPhase header_phase = HeaderPhase::none;
            std::size_t header_bytes = 0;
            std::size_t header_count = 0;
            std::size_t host_count = 0;
            std::string host_value;
            std::size_t content_length_count = 0;
            std::uint64_t content_length_value = 0;
            std::size_t transfer_encoding_count = 0;
            std::string transfer_encoding_value;
            bool connection_close = false;
            bool connection_keep_alive = false;
            bool connection_upgrade = false;
            bool has_upgrade = false;
            bool has_expect_header = false;
            bool has_content_encoding = false;
            bool has_transfer_encoding = false;
            bool content_length_valid = true;
            bool body_expected = false;
            bool waiting_response = false;
            bool reject_keep_alive = false;
            int reject_status = 0;
            std::string reject_body;

            bool response_started = false;
            bool response_finished = false;
            bool response_chunked = false;
            bool response_close_delimited = false;
            bool suppress_body = false;
            bool close_after_response = false;
            bool finish_queued = false;
            bool upgrade_queued = false;
            std::size_t upgrade_index = 0;
            std::string upgrade_protocol;
            HttpHeaderList upgrade_headers;
            UpgradeHandler upgrade_handler;

            Http1Stream(std::weak_ptr<HttpConnection> conn, asio::io_context& io);

            HttpRequest* mutable_request_for_handler() override
            {
                return &request_data;
            }

            void capture_request_limits(const HttpServerTunables& limits);
            void on_message_begin();
            bool on_url(const char* at, std::size_t len);
            bool on_header_field(const char* at, std::size_t len);
            bool on_header_value(const char* at, std::size_t len);
            int on_headers_complete(llhttp_t* parser_ptr);
            int on_body(const char* at, std::size_t len);
            int on_message_complete(llhttp_t* parser_ptr, HttpConnection& conn);

            void dispatch_request(HttpConnection& conn);
            void dispatch_ready_request(HttpConnection& conn, const std::shared_ptr<HttpServerCore>& core);
            void complete_request_decode(RequestDecodeOutcome outcome, std::string& decoded, std::size_t compressed_size) override;
            void exchange_send_internal(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body);
            void send_simple_error(HttpConnection& conn, int status, const std::string& body);
            void send_informational(int status);
            void handle_handler_timeout() override;
            void notify_request_dispatched(HttpConnection& conn);

        protected:
            void handle_send_action(HttpConnection& conn, int status, const HttpHeaderList& headers, const std::string& body) override;
            void handle_send_action_view(HttpConnection& conn, int status, HttpHeaderSpan headers, std::string_view body) override;

            bool supports_direct_send() const override
            {
                return true;
            }

            void handle_start_stream_action(HttpConnection& conn, int status, const HttpHeaderList& headers) override;
            void handle_write_chunk_action(HttpConnection& conn, std::string data) override;
            void handle_finish_stream_action(HttpConnection& conn, const std::string& final_chunk) override;
            void handle_upgrade_action(
                HttpConnection& conn, const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded) override;

        private:
            bool append_header_checked(const char* at, std::size_t len);
            void finalize_header();
            void handle_start_stream_impl(HttpConnection& conn, int status, const HttpHeaderList& headers);
            void handle_write_chunk_impl(HttpConnection& conn, std::string data);
            void start_stream_from_exchange(HttpConnection& conn);
            void prepare_send_payload(int status, HttpHeaderSpan headers, std::string_view body, std::string& out, bool& suppress, bool& close_after);
            void build_response_head(
                std::string& out, int status, HttpHeaderSpan headers, bool has_content_length, bool has_transfer_encoding, bool has_connection,
                std::size_t body_length, bool streaming, bool close_connection);
            std::string to_hex(std::size_t value);
        };

        struct Http1Connection final : HttpProtocol, std::enable_shared_from_this<Http1Connection>
        {
            std::weak_ptr<HttpConnection> connection;
            llhttp_t parser;
            std::string incoming;
            std::array<char, 16384> read_buffer{};
            std::shared_ptr<Http1Stream> current_stream;
            bool reading = false;
            bool monitor_read = false;
            bool upgraded = false;
            bool parsing_paused = false;
            HttpConnection* active_connection = nullptr;

            explicit Http1Connection(std::weak_ptr<HttpConnection> conn);
            void start() override;
            void begin_shutdown(long timeout_ms) override;
            void on_request_dispatched(HttpConnection& conn) override;
            void on_writes_drained(HttpConnection& conn) override;
            void on_connection_closed() override;

            bool is_waiting_response() const;
            void ensure_stream();
            void handle_read(const asio::error_code& error, std::size_t bytes);
            void start_read();
            void start_read(HttpConnection& conn);
            void start_wait_read();
            void start_wait_read(HttpConnection& conn);
            void process_input(HttpConnection& conn);
            void complete_upgrade();

            void on_message_begin();
            bool on_url(const char* at, std::size_t len);
            bool on_header_field(const char* at, std::size_t len);
            bool on_header_value(const char* at, std::size_t len);
            int on_headers_complete(llhttp_t* parser_ptr);
            int on_body(const char* at, std::size_t len);
            int on_message_complete(llhttp_t* parser_ptr);

            static const llhttp_settings_t& llhttp_settings();
        };

        std::shared_ptr<HttpProtocol> create_http2_protocol(std::weak_ptr<HttpConnection> conn);

        struct HttpConnection : std::enable_shared_from_this<HttpConnection>
        {
            std::weak_ptr<HttpServerCore> server;
            std::shared_ptr<SocketStream> stream;
            asio::io_context& io_context;
            std::atomic<std::uint64_t> phase_deadline_ns{ 0 };
            std::atomic<std::uint64_t> write_deadline_ns{ 0 };
            std::atomic<std::uint64_t> handler_deadline_ns{ 0 };

            std::vector<std::string> write_chunks;
            std::string active_write;
            std::size_t write_offset = 0;
            bool writing = false;
            std::uint64_t write_generation = 0;
            std::atomic<std::size_t> pending_write_bytes{ 0 };

            std::atomic<bool> closed{ false };
            bool action_scheduled = false;
            std::size_t action_head = 0;
            std::mutex action_mutex;
            std::vector<ConnectionAction> actions;
            std::shared_ptr<HttpActionScheduler> action_scheduler;

            mutable std::mutex streams_mutex;
            std::atomic<const HttpStream*> sole_stream_raw{ nullptr };
            std::shared_ptr<HttpStream> sole_stream;
            std::unordered_map<const HttpStream*, std::shared_ptr<HttpStream>> active_streams;

            std::shared_ptr<HttpProtocol> protocol;
            mutable std::shared_ptr<const HttpServerTunables> cached_limits;
            std::atomic<bool> response_compression_enabled{ false };
            std::atomic<bool> drain_notify_needed{ false };
            bool inline_io = false;
            std::thread::id io_owner_thread;

            HttpConnection(std::weak_ptr<HttpServerCore> owner, std::shared_ptr<SocketStream> socket_stream);
            ~HttpConnection();

            asio::io_context& io();
            bool on_io_thread() const;
            void assert_on_io() const;
            void start();
            void post_action(ConnectionAction fn);
            void run_actions();
            std::shared_ptr<HttpServerCore> lock_server() const;
            bool is_closed() const;
            void apply_tunables(const std::shared_ptr<const HttpServerTunables>& limits);
            const std::shared_ptr<const HttpServerTunables>& current_tunables() const;

            void register_stream(const std::shared_ptr<HttpStream>& stream_ptr);
            void unregister_stream(const HttpStream* raw);
            bool is_stream_active(const HttpStream* raw) const;
            std::vector<std::shared_ptr<HttpStream>> take_active_streams();
            void snapshot_active_streams(std::shared_ptr<HttpStream>& single, std::vector<std::shared_ptr<HttpStream>>& streams) const;
            void note_handler_deadline(std::uint64_t deadline);
            void process_handler_timeouts();

            bool can_buffer_bytes(std::size_t bytes);
            void append_output(std::string data);
            void start_write();
            void on_write_done(const asio::error_code& error, std::size_t bytes);
            void notify_drain_streams();
            void pending_write_done();
            void notify_writes_drained();

            void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);

            void arm_phase_timer(long ms, std::function<void()> on_timeout);
            void arm_phase_close_timer(long ms);
            void cancel_phase_timer();
            long cap_idle_timeout(long timeout_ms) const;
            long max_header_timeout() const;
            long keep_alive_timeout() const;
            void arm_write_timer();
            void cancel_write_timer();

            void close_now(bool notify);
            void force_close();
            void begin_shutdown(long timeout_ms);
            std::shared_ptr<SocketStream> handoff_for_upgrade(const HttpStream* active);
            void notify_request_dispatched();
        };

        struct HttpServerCore : std::enable_shared_from_this<HttpServerCore>
        {
            asio::io_context& io;
            HttpServerOptions options;
            HttpServer::Handler handler;
            std::atomic<bool> stopped{ false };
            mutable std::mutex tunables_mutex;
            std::shared_ptr<const HttpServerTunables> tunables;
            std::mutex connections_mutex;
            std::unordered_set<std::shared_ptr<HttpConnection>> connections;
            std::atomic<std::size_t> active_connections{ 0 };
            std::mutex action_scheduler_mutex;
            std::unordered_map<asio::io_context*, std::weak_ptr<HttpActionScheduler>> action_schedulers;
            std::mutex upgraded_mutex;
            std::vector<std::weak_ptr<SocketStream>> upgraded_streams;

            HttpServerCore(asio::io_context& context, HttpServerOptions opts, HttpServer::Handler request_handler);
            ~HttpServerCore();

            std::shared_ptr<const HttpServerTunables> snapshot() const;
            std::shared_ptr<HttpActionScheduler> get_action_scheduler(asio::io_context& context);
            bool configure(const HttpServerTunablesPatch& patch, std::string& error_code);
            void add_connection(const std::shared_ptr<HttpConnection>& conn);
            void remove_connection(const HttpConnection* raw);
            void track_upgraded_stream(const std::shared_ptr<SocketStream>& stream);
            void close_upgraded_streams();
            void begin_shutdown(long timeout_ms);
            void force_close_all(bool notify);
            void start_timeout_sweeper();
            void stop_timeout_sweeper();
            void on_timeout_sweep(const asio::error_code& error);
            asio::steady_timer timeout_sweep_timer;
            std::atomic<bool> timeout_sweeper_running{ false };
        };

        struct HttpActionScheduler : std::enable_shared_from_this<HttpActionScheduler>
        {
            asio::io_context& io;
            std::mutex mutex;
            std::vector<std::shared_ptr<HttpConnection>> pending;
            bool scheduled = false;

            explicit HttpActionScheduler(asio::io_context& context)
                : io(context)
            {
            }

            void schedule(const std::shared_ptr<HttpConnection>& conn);
            void drain();
        };

        struct ResponseCompressJob final : RuntimeCpuJob
        {
            std::shared_ptr<HttpStream> stream;
            std::weak_ptr<HttpConnection> connection;
            std::shared_ptr<RuntimeCpuCancel> cancel;
            int status = 0;
            CompressionCodec codec = CompressionCodec::none;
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
                const bool ok = compress_buffer(codec, body, compressed, cancel);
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

    } // namespace http_detail
} // namespace selenite
