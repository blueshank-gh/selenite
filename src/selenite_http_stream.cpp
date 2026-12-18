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
                        if (setup_stream_compression(
                                *this, plan.gzip, pool, core->options.effective_io_workers, pool != nullptr ? pool->cpu_budget() : 0,
                                core->options.cpu_stream_offload_min_bytes, 512 * 1024))
                        {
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
                const StreamCompressionResult outcome = stream_compression_write(*this, data);
                if (outcome == StreamCompressionResult::error)
                {
                    abort();
                    return false;
                }
                return outcome == StreamCompressionResult::ok;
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
                const StreamCompressionResult outcome = stream_compression_finish(*this, final_chunk);
                if (outcome == StreamCompressionResult::error)
                {
                    abort();
                    return false;
                }
                if (outcome != StreamCompressionResult::ok)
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
            stream_compression_cancel(*this);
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
    } // namespace http_detail
} // namespace selenite
