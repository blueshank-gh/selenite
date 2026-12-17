#include "selenite_socket_stream.hpp"

#include <algorithm>
#include <utility>

namespace selenite
{
#if SELENITE_ENABLE_TLS
    namespace
    {
        int select_alpn(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen, void* arg)
        {
            const auto* server_wire = static_cast<const std::string*>(arg);
            if (!server_wire || server_wire->empty())
            {
                return SSL_TLSEXT_ERR_NOACK;
            }
            const auto* server = reinterpret_cast<const unsigned char*>(server_wire->data());
            const auto* server_end = server + server_wire->size();
            while (server < server_end)
            {
                unsigned int server_len = *server++;
                if (server_len == 0 || server + server_len > server_end)
                {
                    break;
                }
                const unsigned char* client = in;
                const unsigned char* client_end = in + inlen;
                while (client < client_end)
                {
                    unsigned int client_len = *client++;
                    if (client_len == 0 || client + client_len > client_end)
                    {
                        break;
                    }
                    if (server_len == client_len && std::equal(server, server + server_len, client))
                    {
                        *out = server;
                        *outlen = static_cast<unsigned char>(server_len);
                        return SSL_TLSEXT_ERR_OK;
                    }
                    client += client_len;
                }
                server += server_len;
            }
            return SSL_TLSEXT_ERR_NOACK;
        }

        void free_alpn_wire(void*, void* ptr, CRYPTO_EX_DATA*, int, long, void*)
        {
            delete static_cast<std::string*>(ptr);
        }

        int alpn_wire_index()
        {
            static const int index = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, &free_alpn_wire);
            return index;
        }
    } // namespace

    std::vector<std::string> server_alpn_protocols()
    {
    #if SELENITE_ENABLE_HTTP2
        return { "h2", "http/1.1" };
    #else
        return { "http/1.1" };
    #endif
    }

    std::shared_ptr<asio::ssl::context> make_server_tls_context(
        const std::string& cert_pem, const std::string& key_pem, const std::vector<std::string>& alpn_protocols, std::string& error_code)
    {
        try
        {
            if (cert_pem.empty() || key_pem.empty())
            {
                error_code = "tls_error";
                return nullptr;
            }
            std::string alpn_wire;
            for (const auto& protocol : alpn_protocols)
            {
                if (protocol.empty() || protocol.size() > 255)
                {
                    error_code = "tls_error";
                    return nullptr;
                }
                alpn_wire.push_back(static_cast<char>(protocol.size()));
                alpn_wire.append(protocol);
            }
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_server);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1 | asio::ssl::context::single_dh_use);
            context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
            context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            if (!alpn_wire.empty())
            {
                int index = alpn_wire_index();
                if (index < 0)
                {
                    error_code = "tls_error";
                    return nullptr;
                }
                auto* wire = new std::string(std::move(alpn_wire));
                if (SSL_CTX_set_ex_data(context->native_handle(), index, wire) != 1)
                {
                    delete wire;
                    error_code = "tls_error";
                    return nullptr;
                }
                SSL_CTX_set_alpn_select_cb(context->native_handle(), &select_alpn, wire);
            }
            return context;
        }
        catch (const std::exception&)
        {
            error_code = "tls_error";
            return nullptr;
        }
    }

    std::shared_ptr<asio::ssl::context> make_client_tls_context(
        bool verify_tls, const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem, std::string& error_code)
    {
        try
        {
            if (cert_pem.empty() != key_pem.empty())
            {
                error_code = "tls_error";
                return nullptr;
            }
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            if (!verify_tls)
            {
                context->set_verify_mode(asio::ssl::verify_none);
            }
            else
            {
                context->set_verify_mode(asio::ssl::verify_peer);
                if (!ca_pem.empty())
                {
                    context->add_certificate_authority(asio::buffer(ca_pem.data(), ca_pem.size()));
                }
                else
                {
                    context->set_default_verify_paths();
                }
            }
            if (!cert_pem.empty())
            {
                context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
                context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            }
            return context;
        }
        catch (const std::exception&)
        {
            error_code = "tls_error";
            return nullptr;
        }
    }
#endif

    SocketStream::SocketStream(
        asio::ip::tcp::socket socket,
#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context,
#endif
        bool is_client, bool verify_tls, std::string server_name)
        : socket_(std::move(socket))
        , is_client_(is_client)
        , verify_tls_(verify_tls)
        , server_name_(std::move(server_name))
#if SELENITE_ENABLE_TLS
        , tls_context_(std::move(tls_context))
#endif
    {
#if SELENITE_ENABLE_TLS
        if (tls_context_)
        {
            tls_stream_ = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(socket_), *tls_context_);
            if (is_client_)
            {
                if (!server_name_.empty())
                {
                    SSL_set_tlsext_host_name(tls_stream_->native_handle(), server_name_.c_str());
                }
                if (verify_tls_)
                {
                    tls_stream_->set_verify_mode(asio::ssl::verify_peer);
                    if (!server_name_.empty())
                    {
                        tls_stream_->set_verify_callback(asio::ssl::host_name_verification(server_name_));
                    }
                }
                else
                {
                    tls_stream_->set_verify_mode(asio::ssl::verify_none);
                }
            }
        }
#endif
    }

    SocketStream::~SocketStream()
    {
        close();
    }

    asio::io_context& SocketStream::io()
    {
        return static_cast<asio::io_context&>(lowest_layer().get_executor().context());
    }

    bool SocketStream::using_tls() const
    {
#if SELENITE_ENABLE_TLS
        return tls_stream_ != nullptr;
#else
        return false;
#endif
    }

    const std::string& SocketStream::alpn_protocol() const
    {
        return alpn_protocol_;
    }

    bool SocketStream::is_open() const
    {
        asio::error_code ec;
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            return tls_stream_->next_layer().is_open();
        }
#endif
        return socket_.is_open();
    }

    asio::ip::tcp::socket& SocketStream::lowest_layer()
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            return tls_stream_->next_layer();
        }
#endif
        return socket_;
    }

    std::string SocketStream::peer_address() const
    {
        asio::error_code ec;
        const asio::ip::tcp::socket& layer = [&]() -> const asio::ip::tcp::socket& {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                return tls_stream_->next_layer();
            }
#endif
            return socket_;
        }();
        auto endpoint = layer.remote_endpoint(ec);
        if (ec)
        {
            return std::string();
        }
        return endpoint.address().to_string();
    }

    uint16_t SocketStream::peer_port() const
    {
        asio::error_code ec;
        const asio::ip::tcp::socket& layer = [&]() -> const asio::ip::tcp::socket& {
#if SELENITE_ENABLE_TLS
            if (tls_stream_)
            {
                return tls_stream_->next_layer();
            }
#endif
            return socket_;
        }();
        auto endpoint = layer.remote_endpoint(ec);
        if (ec)
        {
            return 0;
        }
        return endpoint.port();
    }

    void SocketStream::async_handshake(std::function<void(const asio::error_code&)> handler)
    {
        alpn_protocol_.clear();
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            auto self = shared_from_this();
            tls_stream_->async_handshake(
                is_client_ ? asio::ssl::stream_base::client : asio::ssl::stream_base::server,
                [self, handler = std::move(handler)](const asio::error_code& error) mutable {
                    if (!error && self->tls_stream_)
                    {
                        const unsigned char* selected = nullptr;
                        unsigned int selected_len = 0;
                        SSL_get0_alpn_selected(self->tls_stream_->native_handle(), &selected, &selected_len);
                        if (selected && selected_len > 0)
                        {
                            self->alpn_protocol_.assign(reinterpret_cast<const char*>(selected), selected_len);
                        }
                    }
                    handler(error);
                });
            return;
        }
#endif
        asio::post(io(), [handler = std::move(handler)]() mutable { handler(asio::error_code()); });
    }

    void SocketStream::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            tls_stream_->async_read_some(buffer, std::move(handler));
            return;
        }
#endif
        socket_.async_read_some(buffer, std::move(handler));
    }

    void SocketStream::async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            asio::async_write(*tls_stream_, buffer, std::move(handler));
            return;
        }
#endif
        asio::async_write(socket_, buffer, std::move(handler));
    }

    void SocketStream::async_write(
        const std::array<asio::const_buffer, 2>& buffers, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            asio::async_write(*tls_stream_, buffers, std::move(handler));
            return;
        }
#endif
        asio::async_write(socket_, buffers, std::move(handler));
    }

    void SocketStream::close()
    {
        asio::error_code ec;
#if SELENITE_ENABLE_TLS
        if (tls_stream_)
        {
            auto& layer = tls_stream_->next_layer();
            if (layer.is_open())
            {
                layer.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
                layer.close(ec);
            }
            return;
        }
#endif
        if (socket_.is_open())
        {
            socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
            socket_.close(ec);
        }
    }
} // namespace selenite
