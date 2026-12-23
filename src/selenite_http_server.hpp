#pragma once

#include "selenite_io_pool.hpp"
#include "selenite_socket_stream.hpp"

#include <asio.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace selenite
{
    struct RuntimeIoPool;
    struct RuntimeCpuPool;

    using HttpHeaderList = std::vector<std::pair<std::string, std::string>>;

    struct HttpRequest
    {
        std::string method;
        std::string target;
        std::string path;
        std::string query;
        std::string http_version;
        HttpHeaderList headers;
        std::string body;
        std::string content_encoding;
        std::string remote_addr;
        uint16_t remote_port = 0;
        bool keep_alive = true;
        bool upgrade = false;
        bool secure = false;
        bool extended_connect = false;
        std::string protocol;

        std::string header(const std::string& name) const;
        bool has_header(const std::string& name) const;
        const std::string* find_header(const std::string& name) const;
    };

    struct HttpServerTunables
    {
        std::size_t max_body_bytes = 8 * 1024 * 1024;
        std::size_t max_response_bytes = 8 * 1024 * 1024;
        std::size_t max_header_bytes = 64 * 1024;
        std::size_t max_headers = 100;
        std::size_t max_header_name_bytes = 256;
        std::size_t max_header_value_bytes = 8192;
        std::size_t max_url_bytes = 8192;
        long header_timeout_ms = 30000;
        long body_timeout_ms = 30000;
        long idle_timeout_ms = 60000;
        long keep_alive_timeout_ms = 60000;
        long handler_timeout_ms = 30000;
        long write_timeout_ms = 30000;
        std::size_t max_connections = 1024;
        bool compression = false;
        std::size_t compression_min_bytes = 256;
        bool expose_errors = false;
        std::size_t send_queue_capacity = 256;
        std::size_t write_high_water = 1024 * 1024;
#if defined(SELENITE_ENABLE_HTTP2) && SELENITE_ENABLE_HTTP2
        bool http2 = true;
#else
        bool http2 = false;
#endif
        std::size_t max_concurrent_streams = 100;
        std::size_t max_header_list_size = 64 * 1024;
        std::size_t stream_buffer_bytes = 1024 * 1024;
        long shutdown_timeout_ms = 1000;
    };

    struct HttpServerTunablesPatch
    {
        std::optional<std::size_t> max_body_bytes;
        std::optional<std::size_t> max_response_bytes;
        std::optional<std::size_t> max_header_bytes;
        std::optional<std::size_t> max_headers;
        std::optional<std::size_t> max_header_name_bytes;
        std::optional<std::size_t> max_header_value_bytes;
        std::optional<std::size_t> max_url_bytes;
        std::optional<long> header_timeout_ms;
        std::optional<long> body_timeout_ms;
        std::optional<long> idle_timeout_ms;
        std::optional<long> keep_alive_timeout_ms;
        std::optional<long> handler_timeout_ms;
        std::optional<long> write_timeout_ms;
        std::optional<std::size_t> max_connections;
        std::optional<bool> compression;
        std::optional<std::size_t> compression_min_bytes;
        std::optional<bool> expose_errors;
        std::optional<std::size_t> send_queue_capacity;
        std::optional<std::size_t> max_concurrent_streams;
        std::optional<std::size_t> max_header_list_size;
        std::optional<std::size_t> stream_buffer_bytes;
        std::optional<long> shutdown_timeout_ms;

        void apply(HttpServerTunables& target) const;
    };

    struct HttpServerOptions : HttpServerTunables
    {
        int backlog = 1024;
        bool has_tls = false;
        std::string cert_pem;
        std::string key_pem;
        bool http3 = false;
        bool alt_svc = true;
        std::string io_workers;
        RuntimeCpuPool* cpu_pool = nullptr;
        std::size_t effective_io_workers = 1;
        bool inline_io = false;
        std::size_t cpu_compress_offload_min_bytes = k_cpu_compress_offload_min_bytes;
        std::size_t cpu_decode_offload_min_bytes = k_cpu_decode_offload_min_bytes;
        std::size_t cpu_stream_offload_min_bytes = k_cpu_stream_offload_min_bytes;
    };

    class HttpExchange : public std::enable_shared_from_this<HttpExchange>
    {
    public:
        // The handler receives ownership of the upgraded transport after the
        // upgrade response is flushed. HttpServer tracks raw SocketStream upgrades
        // weakly and closes them on stop to cancel upgrades that the handler keeps open.
        using UpgradeHandler = std::function<void(std::shared_ptr<WsTransport>, std::string)>;

        virtual ~HttpExchange() = default;

        virtual const HttpRequest& request() const = 0;

        virtual HttpRequest* mutable_request_for_handler()
        {
            return nullptr;
        }

        virtual bool send(int status, const HttpHeaderList& headers, const std::string& body) = 0;

        virtual bool send(int status, HttpHeaderList&& headers, std::string&& body)
        {
            return send(status, headers, body);
        }

        virtual bool send_view(int status, HttpHeaderList&& headers, std::string_view body)
        {
            return send(status, std::move(headers), std::string(body));
        }

        virtual bool send_direct(int status, std::pair<std::string, std::string>* headers, std::size_t header_count, std::string_view body)
        {
            HttpHeaderList list;
            if (headers != nullptr && header_count > 0)
            {
                list.reserve(header_count);
                for (std::size_t i = 0; i < header_count; ++i)
                {
                    list.emplace_back(std::move(headers[i].first), std::move(headers[i].second));
                }
            }
            return send_view(status, std::move(list), body);
        }

        virtual bool start_stream(int status, const HttpHeaderList& headers) = 0;
        virtual bool write_chunk(const std::string& data) = 0;
        virtual bool finish_stream(const std::string& final_chunk) = 0;
        virtual bool upgrade_websocket(const std::string& subprotocol, const HttpHeaderList& extra_headers, UpgradeHandler on_upgraded) = 0;
        virtual bool is_closed() const = 0;
        virtual bool is_started() const = 0;
        virtual bool is_finished() const = 0;
        virtual std::size_t pending_write_bytes() const = 0;
        virtual bool is_drain_ready() const = 0;
        virtual void set_close_callback(std::function<void()> callback) = 0;
        virtual void set_timeout_callback(std::function<void()> callback) = 0;

        virtual void set_close_and_timeout_callback(std::function<void()> callback)
        {
            set_close_callback(callback);
            set_timeout_callback(std::move(callback));
        }

        virtual void set_drain_callback(std::function<void()> callback) = 0;
        virtual void abort() = 0;
    };

    class HttpServer : public std::enable_shared_from_this<HttpServer>
    {
    public:
        using Handler = std::function<void(std::shared_ptr<HttpExchange>)>;

        HttpServer(asio::io_context& io, HttpServerOptions options, Handler handler);
        HttpServer(RuntimeIoPool& pool, HttpServerOptions options, Handler handler);
        ~HttpServer();

        HttpServer(const HttpServer&) = delete;
        HttpServer& operator=(const HttpServer&) = delete;

        bool start(const std::string& host, uint16_t port, std::string& error_code);
        void stop();
        bool configure(const HttpServerTunablesPatch& patch, std::string& error_code);
        HttpServerTunables config() const;
        bool is_running() const;
        uint16_t port() const;
        std::string host() const;
        asio::io_context& io();
        std::size_t io_workers() const;

    private:
        struct Impl;
        std::shared_ptr<Impl> impl_;
    };
} // namespace selenite
