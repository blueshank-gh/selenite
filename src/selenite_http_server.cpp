#include "selenite_http_internal.hpp"
#include "selenite_io_pool.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <utility>

namespace selenite
{
    namespace
    {
        bool run_on_io_and_wait(asio::io_context& target, std::function<void()> job, std::chrono::milliseconds timeout)
        {
            if (target.stopped() || target.get_executor().running_in_this_thread())
            {
                job();
                return true;
            }

            struct Completion
            {
                std::mutex mutex;
                std::condition_variable cv;
                bool done = false;
            };

            auto completion = std::make_shared<Completion>();
            try
            {
                asio::post(target, [completion, job = std::move(job)]() mutable {
                    try
                    {
                        job();
                    }
                    catch (...)
                    {
                    }
                    {
                        std::lock_guard<std::mutex> lock(completion->mutex);
                        completion->done = true;
                    }
                    completion->cv.notify_all();
                });
            }
            catch (...)
            {
                return false;
            }
            std::unique_lock<std::mutex> lock(completion->mutex);
            return completion->cv.wait_for(lock, timeout, [&completion]() { return completion->done; });
        }
    } // namespace

    void HttpServerTunablesPatch::apply(HttpServerTunables& target) const
    {
        if (max_body_bytes)
        {
            target.max_body_bytes = *max_body_bytes;
        }
        if (max_response_bytes)
        {
            target.max_response_bytes = *max_response_bytes;
        }
        if (max_header_bytes)
        {
            target.max_header_bytes = *max_header_bytes;
        }
        if (max_headers)
        {
            target.max_headers = *max_headers;
        }
        if (max_header_name_bytes)
        {
            target.max_header_name_bytes = *max_header_name_bytes;
        }
        if (max_header_value_bytes)
        {
            target.max_header_value_bytes = *max_header_value_bytes;
        }
        if (max_url_bytes)
        {
            target.max_url_bytes = *max_url_bytes;
        }
        if (header_timeout_ms)
        {
            target.header_timeout_ms = *header_timeout_ms;
        }
        if (body_timeout_ms)
        {
            target.body_timeout_ms = *body_timeout_ms;
        }
        if (idle_timeout_ms)
        {
            target.idle_timeout_ms = *idle_timeout_ms;
        }
        if (keep_alive_timeout_ms)
        {
            target.keep_alive_timeout_ms = *keep_alive_timeout_ms;
        }
        if (handler_timeout_ms)
        {
            target.handler_timeout_ms = *handler_timeout_ms;
        }
        if (write_timeout_ms)
        {
            target.write_timeout_ms = *write_timeout_ms;
        }
        if (max_connections)
        {
            target.max_connections = *max_connections;
        }
        if (compression)
        {
            target.compression = *compression;
        }
        if (compression_min_bytes)
        {
            target.compression_min_bytes = *compression_min_bytes;
        }
        if (expose_errors)
        {
            target.expose_errors = *expose_errors;
        }
        if (send_queue_capacity)
        {
            target.send_queue_capacity = *send_queue_capacity;
        }
        if (max_concurrent_streams)
        {
            target.max_concurrent_streams = *max_concurrent_streams;
        }
        if (max_header_list_size)
        {
            target.max_header_list_size = *max_header_list_size;
        }
        if (stream_buffer_bytes)
        {
            target.stream_buffer_bytes = *stream_buffer_bytes;
        }
        if (shutdown_timeout_ms)
        {
            target.shutdown_timeout_ms = *shutdown_timeout_ms;
        }
    }

    const std::string* HttpRequest::find_header(const std::string& name) const
    {
        for (const auto& entry : headers)
        {
            if (entry.first.size() == name.size())
            {
                bool match = true;
                for (std::size_t i = 0; i < name.size(); ++i)
                {
                    char a = entry.first[i];
                    char b = name[i];
                    if (a >= 'A' && a <= 'Z')
                    {
                        a = static_cast<char>(a - 'A' + 'a');
                    }
                    if (b >= 'A' && b <= 'Z')
                    {
                        b = static_cast<char>(b - 'A' + 'a');
                    }
                    if (a != b)
                    {
                        match = false;
                        break;
                    }
                }
                if (match)
                {
                    return &entry.second;
                }
            }
        }
        return nullptr;
    }

    std::string HttpRequest::header(const std::string& name) const
    {
        const std::string* found = find_header(name);
        return found != nullptr ? *found : std::string();
    }

    bool HttpRequest::has_header(const std::string& name) const
    {
        return find_header(name) != nullptr;
    }

    struct HttpServer::Impl : std::enable_shared_from_this<HttpServer::Impl>
    {
        asio::io_context& io;
        RuntimeIoPool* pool = nullptr;
        asio::io_context* listener_io = nullptr;
        HttpServerOptions options;
        Handler handler;
        std::shared_ptr<http_detail::HttpServerCore> core;
        asio::ip::tcp::acceptor acceptor;
        std::vector<asio::io_context*> worker_ios;
        std::atomic<std::size_t> next_worker{ 0 };
        std::size_t effective_workers = 1;
        bool workers_resolved = false;
        bool started = false;
        uint16_t bound_port = 0;
        std::string bound_host;
#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context;
#endif

        Impl(asio::io_context& context, HttpServerOptions opts, Handler request_handler)
            : io(context)
            , listener_io(&context)
            , options(std::move(opts))
            , handler(std::move(request_handler))
            , core(std::make_shared<http_detail::HttpServerCore>(io, options, handler))
            , acceptor(context)
        {
            worker_ios.push_back(&io);
        }

        Impl(RuntimeIoPool& runtime_pool, HttpServerOptions opts, Handler request_handler)
            : io(runtime_pool.primary_io())
            , pool(&runtime_pool)
            , listener_io(&io)
            , options(std::move(opts))
            , handler(std::move(request_handler))
            , core(std::make_shared<http_detail::HttpServerCore>(io, options, handler))
            , acceptor(io)
        {
            if (options.cpu_pool == nullptr)
            {
                options.cpu_pool = runtime_pool.cpu_pool();
            }
            core->options.cpu_pool = options.cpu_pool;
            worker_ios.push_back(&io);
        }

        bool resolve_workers(std::string& error_code)
        {
            if (workers_resolved)
            {
                return true;
            }
            const bool pool_inline = pool != nullptr && pool->inline_mode();
            const std::size_t available = pool != nullptr ? pool->worker_count() : 1;
            const std::size_t limit = available;
            std::size_t chosen = pool_inline ? 0 : 1;
            const std::string& spec = options.io_workers;
            if (spec.empty())
            {
                chosen = pool_inline ? 0 : 1;
            }
            else if (spec == "1")
            {
                if (pool_inline)
                {
                    error_code = "io_workers_unavailable";
                    return false;
                }
                chosen = 1;
            }
            else if (spec == "auto")
            {
                if (pool_inline)
                {
                    chosen = 0;
                }
                else
                {
                    const std::size_t cpu = pool != nullptr ? pool->cpu_budget() : detect_cpu_budget();
                    chosen = resolve_auto_io_workers(cpu);
                    if (chosen < 1)
                    {
                        chosen = 1;
                    }
                    if (chosen > limit)
                    {
                        chosen = limit;
                    }
                }
            }
            else
            {
                bool digits = true;
                for (char c : spec)
                {
                    if (c < '0' || c > '9')
                    {
                        digits = false;
                        break;
                    }
                }
                if (!digits)
                {
                    error_code = "invalid_argument";
                    return false;
                }
                char* end = nullptr;
                const unsigned long long parsed = std::strtoull(spec.c_str(), &end, 10);
                if (end == spec.c_str() || *end != '\0' || parsed > k_max_io_workers)
                {
                    error_code = "invalid_argument";
                    return false;
                }
                if (parsed == 0)
                {
                    if (!pool_inline)
                    {
                        error_code = "io_workers_unavailable";
                        return false;
                    }
                    chosen = 0;
                }
                else
                {
                    if (static_cast<std::size_t>(parsed) > limit)
                    {
                        error_code = "io_workers_unavailable";
                        return false;
                    }
                    chosen = static_cast<std::size_t>(parsed);
                }
            }
            if (chosen > limit)
            {
                error_code = "io_workers_unavailable";
                return false;
            }
            const bool inline_io = pool_inline && chosen == 0;
            effective_workers = chosen;
            options.effective_io_workers = chosen;
            options.inline_io = inline_io;
            core->options.effective_io_workers = chosen;
            core->options.inline_io = inline_io;
            worker_ios.clear();
            if (pool != nullptr && chosen > 0)
            {
                std::vector<RuntimeIoShard*> shards = pool->shards_snapshot();
                const std::size_t take = std::min(chosen, shards.size());
                worker_ios.reserve(take);
                for (std::size_t index = 0; index < take; ++index)
                {
                    if (shards[index] != nullptr)
                    {
                        worker_ios.push_back(&shards[index]->io);
                    }
                }
            }
            if (worker_ios.empty() && chosen > 0)
            {
                worker_ios.push_back(&io);
                effective_workers = 1;
                options.effective_io_workers = 1;
                core->options.effective_io_workers = 1;
            }
            next_worker.store(0);
            workers_resolved = true;
            return true;
        }

        asio::io_context* choose_worker_io()
        {
            if (worker_ios.size() <= 1)
            {
                return worker_ios.empty() ? listener_io : worker_ios.front();
            }
            const std::size_t index = next_worker.fetch_add(1, std::memory_order_relaxed) % worker_ios.size();
            return worker_ios[index];
        }

        bool start(const std::string& host, uint16_t port, std::string& error_code)
        {
            if (started)
            {
                return true;
            }
            if (!resolve_workers(error_code))
            {
                return false;
            }
            if (options.has_tls)
            {
#if SELENITE_ENABLE_TLS
                std::vector<std::string> alpn_protocols;
    #if SELENITE_ENABLE_HTTP2
                if (options.http2)
                {
                    alpn_protocols = server_alpn_protocols();
                }
                else
                {
                    alpn_protocols = { "http/1.1" };
                }
    #else
                alpn_protocols = { "http/1.1" };
    #endif
                tls_context = make_server_tls_context(options.cert_pem, options.key_pem, alpn_protocols, error_code);
                if (!tls_context)
                {
                    return false;
                }
#else
                error_code = "tls_unavailable";
                return false;
#endif
            }
#if !SELENITE_ENABLE_HTTP2
            if (options.http2)
            {
                error_code = "http2_unavailable";
                return false;
            }
#endif
            asio::error_code ec;
            asio::ip::address address = asio::ip::make_address(host, ec);
            asio::ip::tcp::endpoint endpoint;
            if (!ec)
            {
                endpoint = asio::ip::tcp::endpoint(address, port);
            }
            else
            {
                asio::ip::tcp::resolver resolver(*listener_io);
                auto results = resolver.resolve(host, std::to_string(port), asio::ip::tcp::resolver::passive, ec);
                if (ec || results.empty())
                {
                    error_code = "bind_error";
                    return false;
                }
                endpoint = *results.begin();
            }
            acceptor.open(endpoint.protocol(), ec);
            if (!ec)
            {
                acceptor.set_option(asio::socket_base::reuse_address(true), ec);
            }
            if (!ec)
            {
                acceptor.bind(endpoint, ec);
            }
            if (!ec)
            {
                acceptor.listen(std::min(options.backlog, static_cast<int>(asio::socket_base::max_listen_connections)), ec);
            }
            if (ec)
            {
                error_code = "bind_error";
                asio::error_code ignored;
                acceptor.close(ignored);
                return false;
            }
            bound_host = host;
            bound_port = acceptor.local_endpoint(ec).port();
            started = true;
            core->stopped.store(false);
            auto self = shared_from_this();
            asio::post(*listener_io, [self]() {
                self->core->start_timeout_sweeper();
                self->do_accept();
            });
            return true;
        }

        void stop()
        {
            if (core->stopped.exchange(true))
            {
                return;
            }
            auto self = shared_from_this();
            if (listener_io->stopped())
            {
                core->close_upgraded_streams();
                core->force_close_all(false);
                return;
            }
            if (options.inline_io && !listener_io->get_executor().running_in_this_thread())
            {
                asio::post(*listener_io, [self]() {
                    asio::error_code ec;
                    if (self->acceptor.is_open())
                    {
                        self->acceptor.close(ec);
                    }
                    self->acceptor.cancel(ec);
                });
                for (int i = 0; i < 64; ++i)
                {
                    if (listener_io->poll() == 0)
                    {
                        break;
                    }
                }
            }
            else
            {
                run_on_io_and_wait(
                    *listener_io,
                    [self]() {
                        asio::error_code ec;
                        if (self->acceptor.is_open())
                        {
                            self->acceptor.close(ec);
                        }
                        self->acceptor.cancel(ec);
                    },
                    std::chrono::milliseconds(1000));
            }
            const long shutdown_timeout_ms = core->snapshot()->shutdown_timeout_ms;
            core->begin_shutdown(shutdown_timeout_ms);
            core->close_upgraded_streams();
            if (core->active_connections.load() > 0 && !listener_io->stopped())
            {
                auto keep = shared_from_this();
                long hold_ms = shutdown_timeout_ms > 0 ? shutdown_timeout_ms + 250 : 250;
                auto timer = std::make_shared<asio::steady_timer>(*listener_io);
                timer->expires_after(std::chrono::milliseconds(hold_ms));
                timer->async_wait([keep, timer](const asio::error_code&) { keep->core->stop_timeout_sweeper(); });
            }
            else if (!listener_io->stopped())
            {
                auto keep_core = core;
                asio::post(*listener_io, [keep_core]() { keep_core->stop_timeout_sweeper(); });
            }
        }

        void do_accept()
        {
            if (core->stopped.load())
            {
                return;
            }
            auto self = shared_from_this();
            asio::io_context* target_io = choose_worker_io();
            if (target_io == nullptr)
            {
                target_io = listener_io;
            }
            acceptor.async_accept(
                *target_io,
                asio::bind_executor(target_io->get_executor(), [self, target_io](const asio::error_code& error, asio::ip::tcp::socket socket) {
                    if (error)
                    {
                        if (!self->core->stopped.load() && error != asio::error::operation_aborted)
                        {
                            asio::post(*self->listener_io, [self]() { self->do_accept(); });
                        }
                        return;
                    }
                    if (self->core->stopped.load())
                    {
                        asio::error_code ec;
                        socket.close(ec);
                        return;
                    }
                    std::size_t current = self->core->active_connections.load();
                    const std::size_t max_connections = self->core->snapshot()->max_connections;
                    if (max_connections > 0 && current >= max_connections)
                    {
                        asio::error_code ec;
                        socket.close(ec);
                        asio::post(*self->listener_io, [self]() { self->do_accept(); });
                        return;
                    }
                    asio::error_code ec;
                    socket.set_option(asio::ip::tcp::no_delay(true), ec);
                    self->core->active_connections.fetch_add(1);
                    auto stream = std::make_shared<SocketStream>(
                        std::move(socket),
#if SELENITE_ENABLE_TLS
                        self->tls_context,
#endif
                        false, false, std::string());
                    auto conn = std::make_shared<http_detail::HttpConnection>(self->core, std::move(stream));
                    self->core->add_connection(conn);
                    conn->start();
                    asio::post(*self->listener_io, [self]() { self->do_accept(); });
                }));
        }
    };

    HttpServer::HttpServer(asio::io_context& io, HttpServerOptions options, Handler handler)
        : impl_(std::make_shared<Impl>(io, std::move(options), std::move(handler)))
    {
    }

    HttpServer::HttpServer(RuntimeIoPool& pool, HttpServerOptions options, Handler handler)
        : impl_(std::make_shared<Impl>(pool, std::move(options), std::move(handler)))
    {
    }

    HttpServer::~HttpServer()
    {
        stop();
    }

    bool HttpServer::start(const std::string& host, uint16_t port, std::string& error_code)
    {
        return impl_->start(host, port, error_code);
    }

    void HttpServer::stop()
    {
        impl_->stop();
    }

    bool HttpServer::configure(const HttpServerTunablesPatch& patch, std::string& error_code)
    {
        return impl_->core->configure(patch, error_code);
    }

    HttpServerTunables HttpServer::config() const
    {
        return *impl_->core->snapshot();
    }

    bool HttpServer::is_running() const
    {
        return impl_->started && !impl_->core->stopped.load();
    }

    uint16_t HttpServer::port() const
    {
        return impl_->bound_port;
    }

    std::string HttpServer::host() const
    {
        return impl_->bound_host;
    }

    asio::io_context& HttpServer::io()
    {
        return impl_->io;
    }

    std::size_t HttpServer::io_workers() const
    {
        return impl_->effective_workers;
    }
} // namespace selenite
