#pragma once

#include "selenite_ws_transport.hpp"

#include <asio.hpp>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

#include <array>
#include <functional>
#include <memory>
#include <string>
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
#endif

    class SocketStream : public WsTransport, public std::enable_shared_from_this<SocketStream>
    {
    public:
        SocketStream(
            asio::ip::tcp::socket socket,
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context,
#endif
            bool is_client, bool verify_tls, std::string server_name);
        ~SocketStream();

        SocketStream(const SocketStream&) = delete;
        SocketStream& operator=(const SocketStream&) = delete;

        asio::io_context& io() override;
        bool using_tls() const;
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
        void close() override;

    private:
        asio::ip::tcp::socket socket_;
        bool is_client_ = false;
        bool verify_tls_ = true;
        std::string server_name_;
        std::string alpn_protocol_;
#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context_;
        std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream_;
#endif
    };
} // namespace selenite
