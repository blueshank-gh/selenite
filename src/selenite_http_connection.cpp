#include "selenite_http_internal.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

namespace selenite
{
    namespace http_detail
    {
        std::uint64_t timeout_deadline_ns(long ms)
        {
            return static_cast<std::uint64_t>(
                       std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count())
                + static_cast<std::uint64_t>(ms) * 1000000ull;
        }

        namespace
        {
            std::uint64_t steady_now_ns()
            {
                return static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            }

            void dispatch_connection_work(const std::shared_ptr<HttpConnection>& conn, std::function<void()> job)
            {
                asio::io_context& target = conn->io();
                if (conn->on_io_thread())
                {
                    try
                    {
                        job();
                    }
                    catch (...)
                    {
                    }
                    return;
                }
                try
                {
                    asio::post(target, [conn, job = std::move(job)]() mutable {
                        try
                        {
                            job();
                        }
                        catch (...)
                        {
                        }
                    });
                }
                catch (...)
                {
                }
            }
        } // namespace

        HttpConnection::HttpConnection(std::weak_ptr<HttpServerCore> owner, std::shared_ptr<SocketStream> socket_stream)
            : server(std::move(owner))
            , stream(std::move(socket_stream))
            , io_context(stream->io())
            , io_owner_thread(std::this_thread::get_id())
        {
            if (auto core = server.lock())
            {
                inline_io = core->options.inline_io;
                cached_limits = core->snapshot();
                response_compression_enabled.store(cached_limits && cached_limits->compression, std::memory_order_relaxed);
                action_scheduler = core->get_action_scheduler(io_context);
            }
        }

        HttpConnection::~HttpConnection()
        {
            std::vector<std::shared_ptr<HttpStream>> streams = take_active_streams();
            for (auto& stream_ptr : streams)
            {
                if (stream_ptr)
                {
                    stream_ptr->cancel_handler_timer();
                }
            }
            if (protocol)
            {
                protocol->on_connection_closed();
            }
            phase_deadline_ns.store(0, std::memory_order_relaxed);
            write_deadline_ns.store(0, std::memory_order_relaxed);
            handler_deadline_ns.store(0, std::memory_order_relaxed);
        }

        asio::io_context& HttpConnection::io()
        {
            return io_context;
        }

        bool HttpConnection::on_io_thread() const
        {
            if (io_context.stopped() || io_context.get_executor().running_in_this_thread())
            {
                return true;
            }
            return inline_io && std::this_thread::get_id() == io_owner_thread;
        }

        void HttpConnection::assert_on_io() const
        {
            assert(on_io_thread());
        }

        bool HttpConnection::is_closed() const
        {
            return closed.load();
        }

        std::shared_ptr<HttpServerCore> HttpConnection::lock_server() const
        {
            return server.lock();
        }

        void HttpConnection::apply_tunables(const std::shared_ptr<const HttpServerTunables>& limits)
        {
            if (!limits)
            {
                return;
            }
            post_action([limits](HttpConnection& conn) {
                conn.cached_limits = limits;
                conn.response_compression_enabled.store(limits->compression, std::memory_order_relaxed);
                if (conn.protocol)
                {
                    conn.protocol->update_tunables(*limits);
                }
            });
        }

        const std::shared_ptr<const HttpServerTunables>& HttpConnection::current_tunables() const
        {
            return cached_limits;
        }

        void HttpConnection::start()
        {
            auto self = shared_from_this();
            if (!stream)
            {
                self->close_now(true);
                return;
            }
            stream->async_handshake([self](const asio::error_code& error) {
                if (error || self->closed.load())
                {
                    self->close_now(true);
                    return;
                }
                std::string alpn = self->stream ? self->stream->alpn_protocol() : std::string();
                if (alpn == "h2")
                {
                    self->protocol = create_http2_protocol(self);
                    if (!self->protocol)
                    {
                        self->close_now(true);
                        return;
                    }
                }
                else
                {
                    self->protocol = std::make_shared<Http1Connection>(self);
                }
                self->protocol->start();
            });
        }

        void HttpConnection::post_action(ConnectionAction fn)
        {
            bool schedule = false;
            {
                std::lock_guard<std::mutex> lock(action_mutex);
                if (closed.load())
                {
                    return;
                }
                actions.push_back(std::move(fn));
                if (!action_scheduled)
                {
                    action_scheduled = true;
                    schedule = true;
                }
            }
            if (schedule)
            {
                auto self = shared_from_this();
                if (action_scheduler)
                {
                    action_scheduler->schedule(self);
                }
                else
                {
                    asio::post(io_context, [self]() { self->run_actions(); });
                }
            }
        }

        void HttpActionScheduler::schedule(const std::shared_ptr<HttpConnection>& conn)
        {
            bool post_now = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                pending.push_back(conn);
                if (!scheduled)
                {
                    scheduled = true;
                    post_now = true;
                }
            }
            if (post_now)
            {
                auto self = shared_from_this();
                asio::post(io, [self = std::move(self)]() { self->drain(); });
            }
        }

        void HttpActionScheduler::drain()
        {
            std::vector<std::shared_ptr<HttpConnection>> batch;
            for (;;)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (pending.empty())
                    {
                        scheduled = false;
                        pending.swap(batch);
                        return;
                    }
                    batch.swap(pending);
                }
                for (auto& conn : batch)
                {
                    if (conn)
                    {
                        conn->run_actions();
                    }
                }
                batch.clear();
            }
        }

        std::shared_ptr<HttpActionScheduler> HttpServerCore::get_action_scheduler(asio::io_context& context)
        {
            std::lock_guard<std::mutex> lock(action_scheduler_mutex);
            auto it = action_schedulers.find(&context);
            if (it != action_schedulers.end())
            {
                if (auto existing = it->second.lock())
                {
                    return existing;
                }
            }
            auto scheduler = std::make_shared<HttpActionScheduler>(context);
            action_schedulers[&context] = scheduler;
            return scheduler;
        }

        void HttpConnection::run_actions()
        {
            assert_on_io();
            for (;;)
            {
                ConnectionAction fn;
                bool has_action = false;
                {
                    std::lock_guard<std::mutex> lock(action_mutex);
                    if (action_head < actions.size())
                    {
                        fn = std::move(actions[action_head]);
                        ++action_head;
                        has_action = true;
                    }
                    if (action_head >= actions.size())
                    {
                        actions.clear();
                        action_head = 0;
                        action_scheduled = false;
                    }
                }
                if (!has_action)
                {
                    break;
                }
                if (closed.load())
                {
                    continue;
                }
                try
                {
                    fn(*this);
                }
                catch (const std::exception&)
                {
                    close_now(true);
                    return;
                }
            }
        }

        void HttpConnection::register_stream(const std::shared_ptr<HttpStream>& stream_ptr)
        {
            if (!stream_ptr)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(streams_mutex);
            if (!sole_stream && active_streams.empty())
            {
                sole_stream = stream_ptr;
                sole_stream_raw.store(stream_ptr.get(), std::memory_order_release);
                return;
            }
            if (sole_stream)
            {
                sole_stream_raw.store(nullptr, std::memory_order_release);
                active_streams.emplace(sole_stream.get(), std::move(sole_stream));
            }
            active_streams[stream_ptr.get()] = stream_ptr;
        }

        void HttpConnection::unregister_stream(const HttpStream* raw)
        {
            if (!raw)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(streams_mutex);
            if (sole_stream && sole_stream.get() == raw)
            {
                sole_stream_raw.store(nullptr, std::memory_order_release);
                sole_stream.reset();
                return;
            }
            active_streams.erase(raw);
        }

        bool HttpConnection::is_stream_active(const HttpStream* raw) const
        {
            if (!raw)
            {
                return false;
            }
            if (sole_stream_raw.load(std::memory_order_acquire) == raw)
            {
                return true;
            }
            std::lock_guard<std::mutex> lock(streams_mutex);
            if (sole_stream && sole_stream.get() == raw)
            {
                return true;
            }
            return active_streams.find(raw) != active_streams.end();
        }

        std::vector<std::shared_ptr<HttpStream>> HttpConnection::take_active_streams()
        {
            std::vector<std::shared_ptr<HttpStream>> streams;
            std::lock_guard<std::mutex> lock(streams_mutex);
            if (sole_stream)
            {
                sole_stream_raw.store(nullptr, std::memory_order_release);
                streams.push_back(std::move(sole_stream));
                sole_stream.reset();
            }
            if (!active_streams.empty())
            {
                streams.reserve(streams.size() + active_streams.size());
                for (const auto& entry : active_streams)
                {
                    streams.push_back(entry.second);
                }
                active_streams.clear();
            }
            return streams;
        }

        void HttpConnection::snapshot_active_streams(std::shared_ptr<HttpStream>& single, std::vector<std::shared_ptr<HttpStream>>& streams) const
        {
            std::lock_guard<std::mutex> lock(streams_mutex);
            if (sole_stream)
            {
                single = sole_stream;
                return;
            }
            if (active_streams.size() == 1)
            {
                single = active_streams.begin()->second;
                return;
            }
            if (!active_streams.empty())
            {
                streams.reserve(active_streams.size());
                for (const auto& entry : active_streams)
                {
                    streams.push_back(entry.second);
                }
            }
        }

        void HttpConnection::note_handler_deadline(std::uint64_t deadline)
        {
            if (deadline == 0)
            {
                return;
            }
            std::uint64_t current = handler_deadline_ns.load(std::memory_order_relaxed);
            while (current == 0 || deadline < current)
            {
                if (handler_deadline_ns.compare_exchange_weak(current, deadline, std::memory_order_release, std::memory_order_relaxed))
                {
                    return;
                }
            }
        }

        void HttpConnection::process_handler_timeouts()
        {
            assert_on_io();
            if (closed.load())
            {
                return;
            }
            std::shared_ptr<HttpStream> single;
            std::vector<std::shared_ptr<HttpStream>> streams;
            snapshot_active_streams(single, streams);
            const std::uint64_t now = steady_now_ns();
            auto handle_stream = [&](const std::shared_ptr<HttpStream>& stream_ptr) {
                if (!stream_ptr || closed.load())
                {
                    return;
                }
                std::uint64_t deadline = stream_ptr->handler_deadline_ns.load(std::memory_order_acquire);
                if (deadline != 0 && deadline <= now
                    && stream_ptr->handler_deadline_ns.compare_exchange_strong(deadline, 0, std::memory_order_acq_rel))
                {
                    stream_ptr->handle_handler_timeout();
                }
            };
            if (single)
            {
                handle_stream(single);
            }
            for (const auto& stream_ptr : streams)
            {
                handle_stream(stream_ptr);
            }
            std::uint64_t next = 0;
            auto consider = [&](const std::shared_ptr<HttpStream>& stream_ptr) {
                if (!stream_ptr)
                {
                    return;
                }
                const std::uint64_t deadline = stream_ptr->handler_deadline_ns.load(std::memory_order_acquire);
                if (deadline != 0 && (next == 0 || deadline < next))
                {
                    next = deadline;
                }
            };
            if (single)
            {
                consider(single);
            }
            for (const auto& stream_ptr : streams)
            {
                consider(stream_ptr);
            }
            if (next != 0)
            {
                note_handler_deadline(next);
            }
        }

        bool HttpConnection::can_buffer_bytes(std::size_t bytes)
        {
            std::size_t limit = 1024 * 1024;
            const auto& limits = current_tunables();
            if (limits)
            {
                limit = limits->write_high_water;
            }
            return limit == 0 || pending_write_bytes.load() + bytes <= limit;
        }

        void HttpConnection::append_output(std::string data)
        {
            if (data.empty() || closed.load())
            {
                return;
            }
            pending_write_bytes += data.size();
            write_chunks.push_back(std::move(data));
            if (!writing)
            {
                start_write();
            }
        }

        void HttpConnection::start_write()
        {
            assert_on_io();
            if (closed.load())
            {
                return;
            }
            if (write_offset >= active_write.size())
            {
                if (write_chunks.empty())
                {
                    return;
                }
                if (!stream)
                {
                    close_now(true);
                    return;
                }
                constexpr std::size_t kCoalesceLimit = 64 * 1024;
                std::size_t take_count = 0;
                std::size_t take_bytes = 0;
                while (take_count < write_chunks.size())
                {
                    const std::size_t part_bytes = write_chunks[take_count].size();
                    if (take_count > 0 && take_bytes + part_bytes > kCoalesceLimit)
                    {
                        break;
                    }
                    take_bytes += part_bytes;
                    ++take_count;
                }
                if (take_count == 1)
                {
                    std::string& first = write_chunks.front();
                    if (active_write.capacity() >= first.size())
                    {
                        active_write.assign(first.data(), first.size());
                    }
                    else
                    {
                        active_write = std::move(first);
                    }
                }
                else
                {
                    active_write.clear();
                    active_write.reserve(take_bytes);
                    for (std::size_t index = 0; index < take_count; ++index)
                    {
                        active_write.append(write_chunks[index]);
                    }
                }
                if (take_count >= write_chunks.size())
                {
                    write_chunks.clear();
                }
                else
                {
                    write_chunks.erase(write_chunks.begin(), write_chunks.begin() + static_cast<std::ptrdiff_t>(take_count));
                }
                write_offset = 0;
            }
            if (!stream)
            {
                close_now(true);
                return;
            }
            writing = true;
            const std::uint64_t generation = ++write_generation;
            auto self = shared_from_this();
            stream->async_write_some(
                asio::buffer(active_write.data() + write_offset, active_write.size() - write_offset),
                [self](const asio::error_code& error, std::size_t bytes) { self->on_write_done(error, bytes); });
            if (writing && write_generation == generation && !closed.load(std::memory_order_relaxed))
            {
                arm_write_timer();
            }
        }

        void HttpConnection::on_write_done(const asio::error_code& error, std::size_t bytes)
        {
            assert_on_io();
            if (closed.load())
            {
                return;
            }
            if (error)
            {
                close_now(true);
                return;
            }
            write_offset += bytes;
            if (write_offset < active_write.size())
            {
                start_write();
                return;
            }
            std::size_t chunk_size = active_write.size();
            if (active_write.capacity() > 64 * 1024)
            {
                active_write = std::string();
            }
            else
            {
                active_write.clear();
            }
            write_offset = 0;
            std::size_t current = pending_write_bytes.load();
            if (current >= chunk_size)
            {
                pending_write_bytes.store(current - chunk_size);
            }
            else
            {
                pending_write_bytes.store(0);
            }
            notify_drain_streams();
            if (!write_chunks.empty())
            {
                start_write();
                return;
            }
            writing = false;
            cancel_write_timer();
            notify_writes_drained();
        }

        void HttpConnection::notify_drain_streams()
        {
            if (!drain_notify_needed.load(std::memory_order_acquire))
            {
                return;
            }
            std::shared_ptr<HttpStream> single;
            std::vector<std::shared_ptr<HttpStream>> streams;
            snapshot_active_streams(single, streams);
            if (single)
            {
                single->notify_drain();
                return;
            }
            for (auto& stream_ptr : streams)
            {
                stream_ptr->notify_drain();
            }
        }

        void HttpConnection::pending_write_done()
        {
            if (!writing && write_chunks.empty())
            {
                notify_writes_drained();
            }
        }

        void HttpConnection::notify_writes_drained()
        {
            if (closed.load())
            {
                return;
            }
            if (HttpProtocol* current_protocol = protocol.get())
            {
                current_protocol->on_writes_drained(*this);
            }
        }

        void HttpConnection::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
        {
            if (stream)
            {
                stream->async_read_some(buffer, std::move(handler));
                return;
            }
            auto self = shared_from_this();
            asio::post(io_context, [self, handler = std::move(handler)]() mutable {
                asio::error_code ec = asio::error::operation_aborted;
                handler(ec, 0);
            });
        }

        void HttpConnection::arm_phase_timer(long ms, std::function<void()> on_timeout)
        {
            assert_on_io();
            (void)on_timeout;
            if (ms <= 0)
            {
                phase_deadline_ns.store(0, std::memory_order_release);
                return;
            }
            phase_deadline_ns.store(timeout_deadline_ns(ms), std::memory_order_release);
        }

        void HttpConnection::arm_phase_close_timer(long ms)
        {
            assert_on_io();
            if (ms <= 0)
            {
                phase_deadline_ns.store(0, std::memory_order_release);
                return;
            }
            phase_deadline_ns.store(timeout_deadline_ns(ms), std::memory_order_release);
        }

        void HttpConnection::cancel_phase_timer()
        {
            phase_deadline_ns.store(0, std::memory_order_release);
        }

        long HttpConnection::cap_idle_timeout(long timeout_ms) const
        {
            const auto& limits = current_tunables();
            if (!limits)
            {
                return timeout_ms;
            }
            long idle = limits->idle_timeout_ms;
            if (idle <= 0)
            {
                return timeout_ms;
            }
            if (timeout_ms <= 0 || idle < timeout_ms)
            {
                return idle;
            }
            return timeout_ms;
        }

        long HttpConnection::max_header_timeout() const
        {
            const auto& limits = current_tunables();
            return cap_idle_timeout(limits ? limits->header_timeout_ms : 30000);
        }

        long HttpConnection::keep_alive_timeout() const
        {
            const auto& limits = current_tunables();
            return cap_idle_timeout(limits ? limits->keep_alive_timeout_ms : 60000);
        }

        void HttpConnection::arm_write_timer()
        {
            assert_on_io();
            long ms = 30000;
            if (const auto& limits = current_tunables())
            {
                ms = limits->write_timeout_ms;
            }
            if (ms <= 0)
            {
                write_deadline_ns.store(0, std::memory_order_release);
                return;
            }
            write_deadline_ns.store(timeout_deadline_ns(ms), std::memory_order_release);
        }

        void HttpConnection::cancel_write_timer()
        {
            write_deadline_ns.store(0, std::memory_order_release);
        }

        void HttpConnection::close_now(bool notify)
        {
            assert_on_io();
            if (closed.exchange(true))
            {
                return;
            }
            phase_deadline_ns.store(0, std::memory_order_relaxed);
            write_deadline_ns.store(0, std::memory_order_relaxed);
            handler_deadline_ns.store(0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(action_mutex);
                actions.clear();
                action_head = 0;
                action_scheduled = false;
            }
            if (stream)
            {
                stream->close();
            }
            std::vector<std::shared_ptr<HttpStream>> streams = take_active_streams();
            for (auto& stream_ptr : streams)
            {
                stream_ptr->closed.store(true);
                stream_ptr->cancel_cpu();
                stream_ptr->cancel_handler_timer();
            }
            if (protocol)
            {
                protocol->on_connection_closed();
            }
            if (notify)
            {
                for (auto& stream_ptr : streams)
                {
                    stream_ptr->notify_close();
                }
            }
            if (auto owner = server.lock())
            {
                owner->remove_connection(this);
            }
        }

        void HttpConnection::begin_shutdown(long timeout_ms)
        {
            assert_on_io();
            if (closed.load())
            {
                return;
            }
            if (protocol)
            {
                protocol->begin_shutdown(timeout_ms);
            }
            else
            {
                close_now(true);
            }
        }

        void HttpConnection::force_close()
        {
            assert_on_io();
            if (closed.exchange(true))
            {
                return;
            }
            phase_deadline_ns.store(0, std::memory_order_relaxed);
            write_deadline_ns.store(0, std::memory_order_relaxed);
            handler_deadline_ns.store(0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(action_mutex);
                actions.clear();
                action_head = 0;
                action_scheduled = false;
            }
            if (stream)
            {
                stream->close();
            }
            std::vector<std::shared_ptr<HttpStream>> streams = take_active_streams();
            for (auto& stream_ptr : streams)
            {
                stream_ptr->closed.store(true);
                stream_ptr->cancel_cpu();
                stream_ptr->cancel_handler_timer();
            }
            if (protocol)
            {
                protocol->on_connection_closed();
            }
        }

        std::shared_ptr<SocketStream> HttpConnection::handoff_for_upgrade(const HttpStream* active)
        {
            assert_on_io();
            if (closed.load())
            {
                return nullptr;
            }
            closed.store(true);
            phase_deadline_ns.store(0, std::memory_order_relaxed);
            write_deadline_ns.store(0, std::memory_order_relaxed);
            handler_deadline_ns.store(0, std::memory_order_relaxed);
            write_chunks.clear();
            active_write.clear();
            write_offset = 0;
            pending_write_bytes.store(0);
            writing = false;
            {
                std::lock_guard<std::mutex> lock(action_mutex);
                actions.clear();
                action_head = 0;
                action_scheduled = false;
            }
            unregister_stream(active);
            auto stream_keep = std::move(stream);
            if (stream_keep)
            {
                asio::error_code cancel_ec;
                stream_keep->lowest_layer().cancel(cancel_ec);
            }
            if (auto owner = server.lock())
            {
                owner->remove_connection(this);
            }
            return stream_keep;
        }

        void HttpConnection::notify_request_dispatched()
        {
            if (closed.load())
            {
                return;
            }
            if (HttpProtocol* current_protocol = protocol.get())
            {
                current_protocol->on_request_dispatched(*this);
            }
        }

        Http1Connection::Http1Connection(std::weak_ptr<HttpConnection> conn)
            : connection(std::move(conn))
        {
            llhttp_init(&parser, HTTP_REQUEST, &llhttp_settings());
            parser.data = this;
        }

        const llhttp_settings_t& Http1Connection::llhttp_settings()
        {
            static const llhttp_settings_t settings = []() {
                llhttp_settings_t s;
                llhttp_settings_init(&s);
                s.on_message_begin = [](llhttp_t* parser) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    conn->on_message_begin();
                    return 0;
                };
                s.on_url = [](llhttp_t* parser, const char* at, size_t length) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    return conn->on_url(at, length) ? 0 : HPE_USER;
                };
                s.on_header_field = [](llhttp_t* parser, const char* at, size_t length) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    return conn->on_header_field(at, length) ? 0 : HPE_USER;
                };
                s.on_header_value = [](llhttp_t* parser, const char* at, size_t length) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    return conn->on_header_value(at, length) ? 0 : HPE_USER;
                };
                s.on_headers_complete = [](llhttp_t* parser) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    return conn->on_headers_complete(parser);
                };
                s.on_body = [](llhttp_t* parser, const char* at, size_t length) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    return conn->on_body(at, length);
                };
                s.on_message_complete = [](llhttp_t* parser) -> int {
                    auto* conn = static_cast<Http1Connection*>(parser->data);
                    return conn->on_message_complete(parser);
                };
                return s;
            }();
            return settings;
        }

        bool Http1Connection::is_waiting_response() const
        {
            return current_stream && current_stream->waiting_response;
        }

        void Http1Connection::ensure_stream()
        {
            if (current_stream)
            {
                return;
            }
            std::shared_ptr<HttpConnection> hold;
            HttpConnection* conn = active_connection;
            if (!conn)
            {
                hold = connection.lock();
                conn = hold.get();
            }
            if (!conn)
            {
                return;
            }
            current_stream = std::make_shared<Http1Stream>(connection, conn->io());
            const auto& limits = conn->current_tunables();
            if (limits)
            {
                current_stream->capture_request_limits(*limits);
            }
            conn->register_stream(current_stream);
        }

        void Http1Connection::start()
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            conn->arm_phase_close_timer(conn->max_header_timeout());
            start_read();
        }

        void Http1Connection::begin_shutdown(long timeout_ms)
        {
            (void)timeout_ms;
            auto conn = connection.lock();
            if (conn)
            {
                conn->close_now(true);
            }
        }

        void Http1Connection::on_request_dispatched(HttpConnection& conn)
        {
            if (conn.is_closed() || upgraded)
            {
                return;
            }
            if (is_waiting_response())
            {
                start_wait_read(conn);
            }
        }

        void Http1Connection::on_writes_drained(HttpConnection& conn)
        {
            if (conn.is_closed())
            {
                return;
            }
            if (current_stream && current_stream->upgrade_queued)
            {
                complete_upgrade();
                return;
            }
            if (!current_stream || !current_stream->response_finished)
            {
                return;
            }
            if (!current_stream->waiting_response)
            {
                return;
            }
            auto stream_ptr = current_stream;
            if (stream_ptr->close_after_response || !stream_ptr->request_data.keep_alive || stream_ptr->request_data.upgrade)
            {
                conn.close_now(true);
                return;
            }
            stream_ptr->cancel_handler_timer();
            stream_ptr->waiting_response = false;
            monitor_read = false;
            stream_ptr->closed.store(true);
            conn.unregister_stream(stream_ptr.get());
            current_stream.reset();
            if (stream_ptr->response_close_delimited)
            {
                conn.close_now(true);
                return;
            }
            parsing_paused = false;
            llhttp_resume(&parser);
            if (!incoming.empty())
            {
                conn.arm_phase_close_timer(conn.max_header_timeout());
                process_input(conn);
            }
            else
            {
                conn.arm_phase_close_timer(conn.keep_alive_timeout());
                start_read(conn);
            }
        }

        void Http1Connection::on_connection_closed()
        {
            current_stream.reset();
        }

        void Http1Connection::handle_read(const asio::error_code& error, std::size_t bytes)
        {
            reading = false;
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            if (monitor_read)
            {
                if (error)
                {
                    conn->close_now(true);
                    return;
                }
                if (bytes > 0)
                {
                    incoming.append(read_buffer.data(), bytes);
                    std::size_t limit = 65536;
                    if (const auto& limits = conn->current_tunables())
                    {
                        const std::size_t max_header_bytes = limits->max_header_bytes;
                        limit = max_header_bytes > 0 ? max_header_bytes * 2 + 65536 : 0;
                    }
                    if (limit > 0 && incoming.size() > limit)
                    {
                        conn->close_now(true);
                        return;
                    }
                }
                if (is_waiting_response() && !conn->is_closed() && !upgraded)
                {
                    start_wait_read(*conn);
                }
                return;
            }
            if (error)
            {
                conn->close_now(true);
                return;
            }
            if (bytes == 0)
            {
                start_read(*conn);
                return;
            }
            incoming.append(read_buffer.data(), bytes);
            process_input(*conn);
            if (is_waiting_response() && !conn->is_closed() && !upgraded && !reading)
            {
                start_wait_read(*conn);
            }
        }

        void Http1Connection::start_read()
        {
            auto conn = connection.lock();
            if (!conn)
            {
                return;
            }
            start_read(*conn);
        }

        void Http1Connection::start_read(HttpConnection& conn)
        {
            if (conn.is_closed() || reading || is_waiting_response() || upgraded)
            {
                return;
            }
            reading = true;
            monitor_read = false;
            if (!conn.stream)
            {
                conn.close_now(true);
                return;
            }
            auto self = shared_from_this();
            conn.stream->async_read_some(
                asio::buffer(read_buffer), [self](const asio::error_code& error, std::size_t bytes) { self->handle_read(error, bytes); });
        }

        void Http1Connection::start_wait_read()
        {
            auto conn = connection.lock();
            if (!conn)
            {
                return;
            }
            start_wait_read(*conn);
        }

        void Http1Connection::start_wait_read(HttpConnection& conn)
        {
            if (conn.is_closed() || reading || !is_waiting_response() || upgraded)
            {
                return;
            }
            reading = true;
            monitor_read = true;
            if (!conn.stream)
            {
                conn.close_now(true);
                return;
            }
            auto self = shared_from_this();
            conn.stream->async_read_some(
                asio::buffer(read_buffer), [self](const asio::error_code& error, std::size_t bytes) { self->handle_read(error, bytes); });
        }

        void Http1Connection::process_input(HttpConnection& conn)
        {
            struct ActiveScope
            {
                HttpConnection*& slot;
                HttpConnection* previous;

                ActiveScope(HttpConnection*& slot, HttpConnection& value)
                    : slot(slot)
                    , previous(slot)
                {
                    slot = &value;
                }

                ~ActiveScope()
                {
                    slot = previous;
                }
            } active_scope(active_connection, conn);

            if (conn.is_closed() || is_waiting_response() || upgraded)
            {
                return;
            }
            while (!incoming.empty() && !conn.is_closed() && !is_waiting_response() && !upgraded)
            {
                const char* data = incoming.data();
                std::size_t len = incoming.size();
                llhttp_errno_t err = llhttp_execute(&parser, data, len);
                if (err == HPE_OK)
                {
                    incoming.clear();
                    break;
                }
                if (err == HPE_PAUSED || err == HPE_PAUSED_UPGRADE)
                {
                    const char* pos = llhttp_get_error_pos(&parser);
                    std::size_t consumed = len;
                    if (pos != nullptr && pos >= data && pos <= data + len)
                    {
                        consumed = static_cast<std::size_t>(pos - data);
                    }
                    if (consumed > 0)
                    {
                        incoming.erase(0, consumed);
                    }
                    parsing_paused = true;
                    break;
                }
                int reject_status = current_stream ? current_stream->reject_status : 0;
                if (err == HPE_USER || reject_status != 0)
                {
                    ensure_stream();
                    if (!current_stream)
                    {
                        return;
                    }
                    if (current_stream->reject_status == 0)
                    {
                        current_stream->reject_status = 400;
                        current_stream->reject_body = "bad request";
                    }
                    current_stream->send_simple_error(conn, current_stream->reject_status, current_stream->reject_body);
                    return;
                }
                ensure_stream();
                if (!current_stream)
                {
                    return;
                }
                current_stream->send_simple_error(conn, 400, "bad request");
                return;
            }
            if (!is_waiting_response() && !conn.is_closed() && !upgraded && incoming.empty())
            {
                start_read(conn);
            }
        }

        void Http1Connection::complete_upgrade()
        {
            auto conn = connection.lock();
            if (!conn || conn->is_closed())
            {
                return;
            }
            auto stream_ptr = current_stream;
            if (!stream_ptr)
            {
                conn->close_now(true);
                return;
            }
            stream_ptr->upgrade_queued = false;
            upgraded = true;
            stream_ptr->waiting_response = false;
            conn->cancel_phase_timer();
            stream_ptr->cancel_handler_timer();
            conn->cancel_write_timer();
            std::string initial_data = std::move(incoming);
            incoming.clear();
            auto upgrade_handler = std::move(stream_ptr->upgrade_handler);
            auto core = conn->lock_server();
            auto stream_keep = conn->handoff_for_upgrade(stream_ptr.get());
            stream_ptr->closed.store(true);
            current_stream.reset();
            if (core && stream_keep)
            {
                core->track_upgraded_stream(stream_keep);
            }
            if (upgrade_handler && stream_keep)
            {
                upgrade_handler(stream_keep, std::move(initial_data));
            }
            else if (stream_keep)
            {
                stream_keep->close();
            }
        }

        void Http1Connection::on_message_begin()
        {
            auto conn = connection.lock();
            if (!conn)
            {
                return;
            }
            if (current_stream)
            {
                conn->unregister_stream(current_stream.get());
                current_stream.reset();
            }
            current_stream = std::make_shared<Http1Stream>(connection, conn->io());
            const auto& limits = conn->current_tunables();
            if (limits)
            {
                current_stream->capture_request_limits(*limits);
            }
            conn->register_stream(current_stream);
        }

        bool Http1Connection::on_url(const char* at, std::size_t len)
        {
            if (!current_stream)
            {
                ensure_stream();
            }
            if (!current_stream)
            {
                return false;
            }
            return current_stream->on_url(at, len);
        }

        bool Http1Connection::on_header_field(const char* at, std::size_t len)
        {
            if (!current_stream)
            {
                ensure_stream();
            }
            if (!current_stream)
            {
                return false;
            }
            return current_stream->on_header_field(at, len);
        }

        bool Http1Connection::on_header_value(const char* at, std::size_t len)
        {
            if (!current_stream)
            {
                ensure_stream();
            }
            if (!current_stream)
            {
                return false;
            }
            return current_stream->on_header_value(at, len);
        }

        int Http1Connection::on_headers_complete(llhttp_t* parser_ptr)
        {
            if (!current_stream)
            {
                ensure_stream();
            }
            if (!current_stream)
            {
                return HPE_USER;
            }
            return current_stream->on_headers_complete(parser_ptr);
        }

        int Http1Connection::on_body(const char* at, std::size_t len)
        {
            if (!current_stream)
            {
                ensure_stream();
            }
            if (!current_stream)
            {
                return HPE_USER;
            }
            return current_stream->on_body(at, len);
        }

        int Http1Connection::on_message_complete(llhttp_t* parser_ptr)
        {
            if (!current_stream)
            {
                ensure_stream();
            }
            if (!current_stream)
            {
                return HPE_USER;
            }
            if (active_connection)
            {
                return current_stream->on_message_complete(parser_ptr, *active_connection);
            }
            auto conn = connection.lock();
            if (!conn)
            {
                return HPE_PAUSED;
            }
            return current_stream->on_message_complete(parser_ptr, *conn);
        }

        HttpServerCore::HttpServerCore(asio::io_context& context, HttpServerOptions opts, HttpServer::Handler request_handler)
            : io(context)
            , options(std::move(opts))
            , handler(std::move(request_handler))
            , timeout_sweep_timer(context)
        {
            tunables = std::make_shared<HttpServerTunables>(static_cast<const HttpServerTunables&>(options));
        }

        HttpServerCore::~HttpServerCore()
        {
            timeout_sweep_timer.cancel();
        }

        void HttpServerCore::start_timeout_sweeper()
        {
            if (stopped.load() || timeout_sweeper_running.exchange(true))
            {
                return;
            }
            auto self = shared_from_this();
            timeout_sweep_timer.expires_after(std::chrono::milliseconds(10));
            timeout_sweep_timer.async_wait([self](const asio::error_code& error) { self->on_timeout_sweep(error); });
        }

        void HttpServerCore::stop_timeout_sweeper()
        {
            timeout_sweeper_running.store(false);
            timeout_sweep_timer.cancel();
        }

        void HttpServerCore::on_timeout_sweep(const asio::error_code& error)
        {
            if (error || !timeout_sweeper_running.load())
            {
                return;
            }
            const std::uint64_t now = steady_now_ns();
            std::vector<std::shared_ptr<HttpConnection>> expired;
            std::vector<std::shared_ptr<HttpConnection>> handler_expired;
            {
                std::lock_guard<std::mutex> lock(connections_mutex);
                for (const auto& conn : connections)
                {
                    if (!conn || conn->closed.load())
                    {
                        continue;
                    }
                    bool is_expired = false;
                    std::uint64_t phase = conn->phase_deadline_ns.load(std::memory_order_acquire);
                    if (phase != 0 && phase <= now && conn->phase_deadline_ns.compare_exchange_strong(phase, 0, std::memory_order_acq_rel))
                    {
                        is_expired = true;
                    }
                    std::uint64_t write = conn->write_deadline_ns.load(std::memory_order_acquire);
                    if (write != 0 && write <= now && conn->write_deadline_ns.compare_exchange_strong(write, 0, std::memory_order_acq_rel))
                    {
                        is_expired = true;
                    }
                    std::uint64_t handler = conn->handler_deadline_ns.load(std::memory_order_acquire);
                    const bool handler_due = handler != 0 && handler <= now
                        && conn->handler_deadline_ns.compare_exchange_strong(handler, 0, std::memory_order_acq_rel);
                    if (is_expired)
                    {
                        expired.push_back(conn);
                    }
                    else if (handler_due)
                    {
                        handler_expired.push_back(conn);
                    }
                }
            }
            for (const auto& conn : expired)
            {
                conn->post_action([](HttpConnection& connection) {
                    if (!connection.closed.load())
                    {
                        connection.close_now(true);
                    }
                });
            }
            for (const auto& conn : handler_expired)
            {
                conn->post_action([](HttpConnection& connection) {
                    if (!connection.closed.load())
                    {
                        connection.process_handler_timeouts();
                    }
                });
            }
            if (timeout_sweeper_running.load())
            {
                auto self = shared_from_this();
                timeout_sweep_timer.expires_after(std::chrono::milliseconds(10));
                timeout_sweep_timer.async_wait([self](const asio::error_code& wait_error) { self->on_timeout_sweep(wait_error); });
            }
        }

        std::shared_ptr<const HttpServerTunables> HttpServerCore::snapshot() const
        {
            std::lock_guard<std::mutex> lock(tunables_mutex);
            return tunables;
        }

        bool HttpServerCore::configure(const HttpServerTunablesPatch& patch, std::string& error_code)
        {
            if (stopped.load())
            {
                error_code = "closed";
                return false;
            }
            auto next = std::make_shared<HttpServerTunables>(*snapshot());
            patch.apply(*next);
            {
                std::lock_guard<std::mutex> lock(tunables_mutex);
                if (stopped.load())
                {
                    error_code = "closed";
                    return false;
                }
                tunables = next;
            }
            std::vector<std::shared_ptr<HttpConnection>> snapshot;
            {
                std::lock_guard<std::mutex> lock(connections_mutex);
                snapshot.assign(connections.begin(), connections.end());
            }
            for (auto& conn : snapshot)
            {
                if (conn)
                {
                    conn->apply_tunables(next);
                }
            }
            return true;
        }

        void HttpServerCore::add_connection(const std::shared_ptr<HttpConnection>& conn)
        {
            std::lock_guard<std::mutex> lock(connections_mutex);
            connections.insert(conn);
        }

        void HttpServerCore::remove_connection(const HttpConnection* raw)
        {
            std::lock_guard<std::mutex> lock(connections_mutex);
            for (auto it = connections.begin(); it != connections.end(); ++it)
            {
                if (it->get() == raw)
                {
                    connections.erase(it);
                    std::size_t current = active_connections.load();
                    if (current > 0)
                    {
                        active_connections.store(current - 1);
                    }
                    break;
                }
            }
        }

        void HttpServerCore::track_upgraded_stream(const std::shared_ptr<SocketStream>& stream)
        {
            if (!stream)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(upgraded_mutex);
            upgraded_streams.erase(
                std::remove_if(
                    upgraded_streams.begin(), upgraded_streams.end(), [](const std::weak_ptr<SocketStream>& item) { return item.expired(); }),
                upgraded_streams.end());
            upgraded_streams.push_back(stream);
        }

        void HttpServerCore::close_upgraded_streams()
        {
            std::vector<std::shared_ptr<SocketStream>> streams;
            {
                std::lock_guard<std::mutex> lock(upgraded_mutex);
                for (const auto& item : upgraded_streams)
                {
                    if (auto stream = item.lock())
                    {
                        streams.push_back(std::move(stream));
                    }
                }
                upgraded_streams.clear();
            }

            struct WaitState
            {
                std::mutex mutex;
                std::condition_variable cv;
                std::size_t remaining = 0;
            };

            auto wait = std::make_shared<WaitState>();
            for (auto& stream : streams)
            {
                asio::io_context& target = stream->io();
                if (target.stopped() || target.get_executor().running_in_this_thread())
                {
                    stream->close();
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(wait->mutex);
                    ++wait->remaining;
                }
                try
                {
                    asio::post(target, [stream, wait]() {
                        stream->close();
                        {
                            std::lock_guard<std::mutex> lock(wait->mutex);
                            if (wait->remaining > 0)
                            {
                                --wait->remaining;
                            }
                        }
                        wait->cv.notify_all();
                    });
                }
                catch (...)
                {
                    std::lock_guard<std::mutex> lock(wait->mutex);
                    if (wait->remaining > 0)
                    {
                        --wait->remaining;
                    }
                    wait->cv.notify_all();
                }
            }
            if (options.inline_io && !io.get_executor().running_in_this_thread())
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
                for (;;)
                {
                    {
                        std::lock_guard<std::mutex> lock(wait->mutex);
                        if (wait->remaining == 0)
                        {
                            break;
                        }
                    }
                    if (std::chrono::steady_clock::now() >= deadline || io.poll() == 0)
                    {
                        break;
                    }
                }
            }
            else
            {
                std::unique_lock<std::mutex> lock(wait->mutex);
                if (wait->remaining > 0)
                {
                    wait->cv.wait_for(lock, std::chrono::milliseconds(1000), [&wait]() { return wait->remaining == 0; });
                }
            }
        }

        void HttpServerCore::begin_shutdown(long timeout_ms)
        {
            std::vector<std::shared_ptr<HttpConnection>> snapshot;
            {
                std::lock_guard<std::mutex> lock(connections_mutex);
                snapshot.assign(connections.begin(), connections.end());
            }

            struct WaitState
            {
                std::mutex mutex;
                std::condition_variable cv;
                std::size_t remaining = 0;
            };

            auto wait = std::make_shared<WaitState>();
            for (auto& conn : snapshot)
            {
                if (!conn)
                {
                    continue;
                }
                asio::io_context& target = conn->io();
                if (target.stopped() || target.get_executor().running_in_this_thread())
                {
                    try
                    {
                        conn->begin_shutdown(timeout_ms);
                    }
                    catch (...)
                    {
                    }
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(wait->mutex);
                    ++wait->remaining;
                }
                try
                {
                    asio::post(target, [conn, timeout_ms, wait]() {
                        try
                        {
                            conn->begin_shutdown(timeout_ms);
                        }
                        catch (...)
                        {
                        }
                        {
                            std::lock_guard<std::mutex> lock(wait->mutex);
                            if (wait->remaining > 0)
                            {
                                --wait->remaining;
                            }
                        }
                        wait->cv.notify_all();
                    });
                }
                catch (...)
                {
                    std::lock_guard<std::mutex> lock(wait->mutex);
                    if (wait->remaining > 0)
                    {
                        --wait->remaining;
                    }
                }
            }
            if (options.inline_io && !io.get_executor().running_in_this_thread())
            {
                long budget_ms = timeout_ms > 0 ? timeout_ms + 250 : 250;
                if (budget_ms > 2000)
                {
                    budget_ms = 2000;
                }
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
                for (;;)
                {
                    {
                        std::lock_guard<std::mutex> lock(wait->mutex);
                        if (wait->remaining == 0)
                        {
                            break;
                        }
                    }
                    if (std::chrono::steady_clock::now() >= deadline || io.poll() == 0)
                    {
                        break;
                    }
                }
            }
            else
            {
                std::unique_lock<std::mutex> lock(wait->mutex);
                if (wait->remaining > 0)
                {
                    long budget_ms = timeout_ms > 0 ? timeout_ms + 250 : 250;
                    if (budget_ms > 2000)
                    {
                        budget_ms = 2000;
                    }
                    wait->cv.wait_for(lock, std::chrono::milliseconds(budget_ms), [&wait]() { return wait->remaining == 0; });
                }
            }
        }

        void HttpServerCore::force_close_all(bool notify)
        {
            std::vector<std::shared_ptr<HttpConnection>> snapshot;
            {
                std::lock_guard<std::mutex> lock(connections_mutex);
                snapshot.assign(connections.begin(), connections.end());
                connections.clear();
            }
            active_connections.store(0);
            for (auto& conn : snapshot)
            {
                if (!conn)
                {
                    continue;
                }
                if (notify)
                {
                    dispatch_connection_work(conn, [conn]() { conn->close_now(true); });
                }
                else
                {
                    dispatch_connection_work(conn, [conn]() { conn->force_close(); });
                }
            }
        }
    } // namespace http_detail
} // namespace selenite
