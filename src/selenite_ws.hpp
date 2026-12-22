#pragma once

#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"
#include "selenite_socket_stream.hpp"

#include <asio.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace selenite
{
    std::string ws_accept_key(const std::string& key);
    bool ws_header_has_token(const std::string& value, const char* token);
    std::string ws_select_subprotocol(const std::string& supported_csv, const std::string& offered_csv);

    struct WsCompressionConfig
    {
        bool active = false;
        bool client_no_context_takeover = false;
        bool server_no_context_takeover = false;
        int client_max_window_bits = 15;
        int server_max_window_bits = 15;
    };

    enum class WsCompressionParseResult
    {
        none,
        accepted,
        invalid
    };

    bool ws_compression_available();
    std::string ws_compression_offer();
    WsCompressionParseResult ws_parse_compression_response(const std::string& header, WsCompressionConfig& out);
    bool ws_select_compression(const std::string& header, WsCompressionConfig& out, std::string& response_header);

    enum class WsSendResult
    {
        ok,
        closed,
        queue_full
    };

    struct WsCallbacks
    {
        std::function<void()> on_open;
        std::function<void(std::string, bool)> on_message;
        std::function<void(const std::string&, const std::string&)> on_error;
        std::function<void()> on_close;
        std::function<void()> on_disconnect;
        std::function<void()> on_reconnect;
    };

    struct WsConnectionOptions
    {
        std::size_t max_message = 0;
        std::size_t send_queue_capacity = 256;
        std::size_t compression_min_bytes = 256;
        WsCompressionConfig compression;
        long heartbeat_interval_ms = 0;
        long heartbeat_timeout_ms = 10000;
    };

    class WsConnection : public std::enable_shared_from_this<WsConnection>
    {
    public:
        WsConnection(
            std::shared_ptr<SocketStream> stream, bool is_client, std::size_t max_message, std::size_t send_queue_capacity, WsCallbacks callbacks);
        WsConnection(std::shared_ptr<WsTransport> transport, bool is_client, WsConnectionOptions options, WsCallbacks callbacks);
        ~WsConnection();

        WsConnection(const WsConnection&) = delete;
        WsConnection& operator=(const WsConnection&) = delete;

        void start(const std::string& protocol, std::string initial_data);
        WsSendResult send(std::string data, bool binary);
        void close();
        bool is_open() const;
        std::string protocol() const;
        std::string compression() const;

    private:
        struct Impl;
        std::shared_ptr<Impl> impl_;
    };

    struct WsClientOptions
    {
        std::string url;
        HttpHeaderList headers;
        std::vector<std::string> subprotocols;
        long timeout_ms = 30000;
        std::size_t max_message = 0;
        std::size_t send_queue_capacity = 256;
        bool verify_tls = true;
        bool compression = false;
        std::size_t compression_min_bytes = 256;
        long heartbeat_interval_ms = 0;
        long heartbeat_timeout_ms = 10000;
        bool reconnect = false;
        long reconnect_delay_ms = 250;
        long max_reconnect_attempts = 0;
        long reconnect_jitter_ms = 0;
        std::string server_name;
        std::string ca_pem;
        std::string cert_pem;
        std::string key_pem;
        WsCallbacks callbacks;
    };

    class WsClient : public std::enable_shared_from_this<WsClient>
    {
    public:
        WsClient(
            RuntimeIoBinding binding, WsClientOptions options
#if SELENITE_ENABLE_TLS
            ,
            std::shared_ptr<ClientTlsContextCache> tls_cache = {}
#endif
        );
        ~WsClient();

        WsClient(const WsClient&) = delete;
        WsClient& operator=(const WsClient&) = delete;

        void connect(
            std::function<void(std::shared_ptr<WsConnection>)> on_ready, std::function<void(const std::string&, const std::string&)> on_error);
        void cancel();

    private:
        struct Impl;
        std::shared_ptr<Impl> impl_;
    };
} // namespace selenite
