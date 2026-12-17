#include "selenite_socket_stream.hpp"

#include <asio.hpp>
#include <asio/ssl.hpp>
#include <openssl/ssl.h>

#include <cstdio>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    std::string read_pem_file(const std::string& path)
    {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }

    struct HandshakeResult
    {
        bool ok = false;
        std::string alpn;
        std::string error;
    };

    struct CaseResult
    {
        HandshakeResult client;
        HandshakeResult server;
    };

    HandshakeResult make_failure(const std::string& error)
    {
        HandshakeResult result;
        result.error = error;
        return result;
    }

    std::string make_alpn_wire(const std::vector<std::string>& protocols)
    {
        std::string wire;
        for (const auto& protocol : protocols)
        {
            if (protocol.empty() || protocol.size() > 255)
            {
                return std::string();
            }
            wire.push_back(static_cast<char>(protocol.size()));
            wire.append(protocol);
        }
        return wire;
    }

    CaseResult run_case(const std::string& cert_pem, const std::string& key_pem, const std::vector<std::string>& client_offers)
    {
        std::string error_code;
        auto server_context = selenite::make_server_tls_context(cert_pem, key_pem, selenite::server_alpn_protocols(), error_code);
        if (!server_context)
        {
            return { make_failure("server context: " + error_code), HandshakeResult() };
        }
        auto client_context = selenite::make_client_tls_context(false, std::string(), std::string(), std::string(), error_code);
        if (!client_context)
        {
            return { make_failure("client context: " + error_code), HandshakeResult() };
        }
        std::string wire = make_alpn_wire(client_offers);
        if (wire.empty())
        {
            return { make_failure("invalid client offers"), HandshakeResult() };
        }
        if (SSL_CTX_set_alpn_protos(
                client_context->native_handle(), reinterpret_cast<const unsigned char*>(wire.data()), static_cast<unsigned int>(wire.size()))
            != 0)
        {
            return { make_failure("client alpn configuration failed"), HandshakeResult() };
        }

        asio::io_context server_io;
        asio::ip::tcp::acceptor acceptor(server_io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
        uint16_t port = acceptor.local_endpoint().port();

        std::promise<HandshakeResult> server_promise;
        std::future<HandshakeResult> server_future = server_promise.get_future();
        std::thread server_thread([&acceptor, &server_io, server_context, &server_promise]() {
            asio::error_code accept_error;
            asio::ip::tcp::socket socket = acceptor.accept(accept_error);
            if (accept_error)
            {
                server_promise.set_value(make_failure("accept: " + accept_error.message()));
                return;
            }
            auto stream = std::make_shared<selenite::SocketStream>(std::move(socket), server_context, false, false, std::string());
            stream->async_handshake([stream, &server_promise](const asio::error_code& error) {
                HandshakeResult result;
                result.ok = !error;
                result.alpn = stream->alpn_protocol();
                if (error)
                {
                    result.error = error.message();
                }
                server_promise.set_value(std::move(result));
            });
            server_io.run();
        });

        asio::io_context client_io;
        asio::error_code connect_error;
        asio::ip::tcp::socket client_socket(client_io);
        client_socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), connect_error);
        CaseResult result;
        std::shared_ptr<selenite::SocketStream> client_stream;
        if (connect_error)
        {
            result.client = make_failure("connect: " + connect_error.message());
        }
        else
        {
            client_stream = std::make_shared<selenite::SocketStream>(std::move(client_socket), client_context, true, false, std::string());
            client_stream->async_handshake([&result, client_stream](const asio::error_code& error) {
                result.client.ok = !error;
                result.client.alpn = client_stream->alpn_protocol();
                if (error)
                {
                    result.client.error = error.message();
                }
            });
            client_io.run();
        }
        result.server = server_future.get();
        if (client_stream)
        {
            client_stream->close();
        }
        server_thread.join();
        return result;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: alpn_test <cert> <key>\n");
        return 2;
    }
    const std::string cert_pem = read_pem_file(argv[1]);
    const std::string key_pem = read_pem_file(argv[2]);
    int failures = 0;
    auto check = [&failures](bool condition, const char* message) {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++failures;
        }
    };
#if SELENITE_ENABLE_HTTP2
    const bool http2_enabled = true;
    const std::string expected_both = "h2";
#else
    const bool http2_enabled = false;
    const std::string expected_both = "http/1.1";
#endif

    {
        CaseResult result = run_case(cert_pem, key_pem, { "h2", "http/1.1" });
        check(result.client.ok && result.server.ok, "both-offer handshake succeeds");
        check(result.client.alpn == expected_both, "both-offer client negotiation");
        check(result.server.alpn == expected_both, "both-offer server negotiation");
        check(result.client.alpn == result.server.alpn, "both-offer protocols match");
    }

    {
        CaseResult result = run_case(cert_pem, key_pem, { "http/1.1" });
        check(result.client.ok && result.server.ok, "http/1.1-only handshake succeeds");
        check(result.client.alpn == "http/1.1", "http/1.1-only client negotiation");
        check(result.server.alpn == "http/1.1", "http/1.1-only server negotiation");
    }

    {
        CaseResult result = run_case(cert_pem, key_pem, { "h2" });
        if (http2_enabled)
        {
            check(result.client.ok && result.server.ok, "h2-only handshake succeeds");
            check(result.client.alpn == "h2", "h2-only client negotiation");
            check(result.server.alpn == "h2", "h2-only server negotiation");
        }
        else if (result.client.ok && result.server.ok)
        {
            check(result.client.alpn != "h2", "h2-only client does not negotiate h2");
            check(result.server.alpn != "h2", "h2-only server does not negotiate h2");
            check(result.client.alpn.empty(), "h2-only client receives no alpn");
            check(result.server.alpn.empty(), "h2-only server selects no alpn");
        }
    }

    {
        asio::io_context io;
        asio::ip::tcp::socket socket(io);
        auto stream = std::make_shared<selenite::SocketStream>(std::move(socket), nullptr, false, false, std::string());
        bool completed = false;
        stream->async_handshake([&completed](const asio::error_code& error) { completed = !error; });
        io.run();
        check(completed, "plaintext handshake completes");
        check(stream->alpn_protocol().empty(), "plaintext alpn is empty");
    }

    if (failures > 0)
    {
        std::fprintf(stderr, "alpn_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("alpn_test passed\n");
    return 0;
}
