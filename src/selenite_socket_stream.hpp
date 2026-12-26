#pragma once

#include "selenite_ws_transport.hpp"

#include <asio.hpp>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace selenite
{
#if SELENITE_ENABLE_TLS
    std::vector<std::string> server_alpn_protocols();
    void configure_client_tls_trust(asio::ssl::context& context, const std::string& ca_pem, std::string& error_code);
    std::shared_ptr<asio::ssl::context> make_server_tls_context(
        const std::string& cert_pem, const std::string& key_pem, const std::vector<std::string>& alpn_protocols, std::string& error_code);
    std::shared_ptr<asio::ssl::context> make_client_tls_context(
        bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem, std::string& error_code,
        const std::vector<std::string>& alpn_protocols = {});

    class ClientTlsContextCache
    {
    public:
        std::shared_ptr<asio::ssl::context> get(
            bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem, std::string& error_code,
            const std::vector<std::string>& alpn_protocols = {});
        void clear();

    private:
        struct Entry
        {
            std::string key;
            std::shared_ptr<asio::ssl::context> context;
            std::size_t bytes = 0;
            std::chrono::steady_clock::time_point expires;
        };

        std::mutex mutex_;
        std::vector<Entry> entries_;
        std::size_t total_bytes_ = 0;
    };

    struct ClientTlsSession
    {
        ClientTlsSession() = default;
        ClientTlsSession(const ClientTlsSession&) = delete;
        ClientTlsSession& operator=(const ClientTlsSession&) = delete;
        ~ClientTlsSession();

        void store(SSL_SESSION* value);
        SSL_SESSION* take();

    private:
        std::mutex mutex_;
        SSL_SESSION* session_ = nullptr;
    };

    void attach_client_tls_session(SSL* ssl, const std::shared_ptr<ClientTlsSession>& slot);
    void capture_client_tls_session(SSL* ssl, const std::shared_ptr<ClientTlsSession>& slot);
#endif

    class SocketStream : public WsTransport, public std::enable_shared_from_this<SocketStream>
    {
    public:
        SocketStream(
            asio::ip::tcp::socket socket,
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context,
#endif
            bool is_client, bool verify_tls, std::string server_name
#if SELENITE_ENABLE_TLS
            ,
            std::shared_ptr<ClientTlsSession> tls_session = {}
#endif
        );
        ~SocketStream();

        SocketStream(const SocketStream&) = delete;
        SocketStream& operator=(const SocketStream&) = delete;

        asio::io_context& io() override;
        bool using_tls() const;
#if SELENITE_ENABLE_TLS
        bool can_upgrade_client_tls() const;
        void async_upgrade_client_tls(
            std::shared_ptr<asio::ssl::context> tls_context, bool verify_tls, std::string server_name, std::shared_ptr<ClientTlsSession> tls_session,
            std::function<void(const asio::error_code&)> handler);
#endif
        const std::string& alpn_protocol() const;
        bool is_open() const override;
        asio::ip::tcp::socket& lowest_layer();
        std::string peer_address() const;
        uint16_t peer_port() const;

        void async_handshake(std::function<void(const asio::error_code&)> handler);
        void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler) override;
        void async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler) override;
        void async_write(
            const std::array<asio::const_buffer, 2>& buffers, std::function<void(const asio::error_code&, std::size_t)> handler) override;

        template<typename Handler> void async_read_some(asio::mutable_buffer buffer, Handler&& handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                tls_stream_->async_read_some(buffer, std::forward<Handler>(handler));
                return;
            }
#endif
            socket_.async_read_some(buffer, std::forward<Handler>(handler));
        }

        template<typename Handler> void async_write_some(asio::const_buffer buffer, Handler&& handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                tls_stream_->async_write_some(buffer, std::forward<Handler>(handler));
                return;
            }
#endif
            socket_.async_write_some(buffer, std::forward<Handler>(handler));
        }

        template<typename Handler> void async_write(asio::const_buffer buffer, Handler&& handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                asio::async_write(*tls_stream_, buffer, std::forward<Handler>(handler));
                return;
            }
#endif
            asio::async_write(socket_, buffer, std::forward<Handler>(handler));
        }

        template<typename Handler> void async_write(const std::array<asio::const_buffer, 2>& buffers, Handler&& handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                asio::async_write(*tls_stream_, buffers, std::forward<Handler>(handler));
                return;
            }
#endif
            asio::async_write(socket_, buffers, std::forward<Handler>(handler));
        }

        void close() override;

    private:
        void ensure_peer_cached() const;

        asio::ip::tcp::socket socket_;
        bool is_client_ = false;
        bool verify_tls_ = true;
        std::string server_name_;
        std::string alpn_protocol_;
        mutable bool peer_cached_ = false;
        mutable std::string peer_address_;
        mutable uint16_t peer_port_ = 0;
#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context_;
        std::shared_ptr<ClientTlsSession> tls_session_;
        std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream_;
#endif
    };
} // namespace selenite
