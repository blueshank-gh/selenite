#include "selenite_socket_stream.hpp"

#include <asio.hpp>
#include <asio/ssl.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace
{
    constexpr std::array<char, 16> kPlainRequest = { 0x00, 0x00, 0x00, 0x08, 0x04, static_cast<char>(0xD2), 0x16, 0x2F, 'S', 'Q', 'L',
                                                     'R',  'E',  'Q',  '!',  '\n' };
    constexpr std::array<char, 1> kSslAccept = { 'S' };
    constexpr std::array<char, 4> kPing = { 'P', 'I', 'N', 'G' };
    constexpr std::array<char, 4> kPong = { 'P', 'O', 'N', 'G' };
    constexpr std::chrono::seconds kTimeout(5);

    std::string read_pem_file(const std::string& path)
    {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }

    void async_read_exact(
        selenite::SocketStream& stream, asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
        struct State : std::enable_shared_from_this<State>
        {
            selenite::SocketStream* stream = nullptr;
            asio::mutable_buffer buffer;
            std::size_t offset = 0;
            std::function<void(const asio::error_code&, std::size_t)> handler;

            void step(std::shared_ptr<State> self)
            {
                stream->async_read_some(
                    asio::buffer(static_cast<char*>(buffer.data()) + offset, buffer.size() - offset),
                    [self](const asio::error_code& error, std::size_t transferred) {
                        if (error)
                        {
                            self->handler(error, self->offset);
                            return;
                        }
                        self->offset += transferred;
                        if (self->offset >= self->buffer.size())
                        {
                            self->handler(asio::error_code(), self->offset);
                            return;
                        }
                        if (transferred == 0)
                        {
                            self->handler(asio::error::make_error_code(asio::error::eof), self->offset);
                            return;
                        }
                        self->step(self);
                    });
            }
        };

        auto state = std::make_shared<State>();
        state->stream = &stream;
        state->buffer = buffer;
        state->handler = std::move(handler);
        state->step(state);
    }

    struct ServerState
    {
        bool completed = false;
        std::string error;
        std::shared_ptr<asio::ip::tcp::socket> plain_socket;
        std::shared_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream;
    };

    void run_server(
        asio::io_context& server_io, asio::ip::tcp::acceptor& acceptor, std::shared_ptr<asio::ssl::context> server_context,
        std::shared_ptr<ServerState> state)
    {
        auto fail = [&](std::string message) {
            if (state->error.empty())
            {
                state->error = std::move(message);
            }
            asio::error_code ignored;
            acceptor.close(ignored);
            if (state->plain_socket)
            {
                state->plain_socket->close(ignored);
            }
            if (state->tls_stream)
            {
                state->tls_stream->next_layer().close(ignored);
            }
            server_io.stop();
        };
        auto finish = [&]() {
            state->completed = true;
            asio::error_code ignored;
            if (state->tls_stream)
            {
                auto& layer = state->tls_stream->next_layer();
                layer.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
                layer.close(ignored);
            }
            server_io.stop();
        };

        asio::steady_timer timeout(server_io, kTimeout);
        timeout.async_wait([&](const asio::error_code& error) {
            if (!error)
            {
                fail("server timed out");
            }
        });

        state->plain_socket = std::make_shared<asio::ip::tcp::socket>(server_io);
        acceptor.async_accept(*state->plain_socket, [&](const asio::error_code& error) {
            if (error)
            {
                fail("server accept: " + error.message());
                return;
            }
            auto request = std::make_shared<std::array<char, 16>>();
            asio::async_read(*state->plain_socket, asio::buffer(*request), [&, request](const asio::error_code& read_error, std::size_t) {
                if (read_error)
                {
                    fail("server plaintext read: " + read_error.message());
                    return;
                }
                if (*request != kPlainRequest)
                {
                    fail("server plaintext request mismatch");
                    return;
                }
                asio::async_write(*state->plain_socket, asio::buffer(kSslAccept), [&](const asio::error_code& write_error, std::size_t) {
                    if (write_error)
                    {
                        fail("server plaintext write: " + write_error.message());
                        return;
                    }
                    auto tls = std::make_shared<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(*state->plain_socket), *server_context);
                    state->tls_stream = tls;
                    state->plain_socket.reset();
                    tls->async_handshake(asio::ssl::stream_base::server, [&, tls](const asio::error_code& handshake_error) {
                        if (handshake_error)
                        {
                            fail("server TLS handshake: " + handshake_error.message());
                            return;
                        }
                        auto ping = std::make_shared<std::array<char, 4>>();
                        asio::async_read(*tls, asio::buffer(*ping), [&, tls, ping](const asio::error_code& ping_error, std::size_t) {
                            if (ping_error)
                            {
                                fail("server TLS read: " + ping_error.message());
                                return;
                            }
                            if (*ping != kPing)
                            {
                                fail("server TLS payload mismatch");
                                return;
                            }
                            asio::async_write(*tls, asio::buffer(kPong), [&, tls](const asio::error_code& pong_error, std::size_t) {
                                if (pong_error)
                                {
                                    fail("server TLS write: " + pong_error.message());
                                    return;
                                }
                                finish();
                            });
                        });
                    });
                });
            });
        });

        server_io.run();
    }

    struct ClientOutcome
    {
        bool completed = false;
        std::string error;
    };

    ClientOutcome run_client(std::uint16_t port, std::shared_ptr<asio::ssl::context> client_context)
    {
        asio::io_context io;
        ClientOutcome outcome;
        std::shared_ptr<selenite::SocketStream> stream;
        asio::steady_timer timeout(io, kTimeout);
        timeout.async_wait([&](const asio::error_code& error) {
            if (!error)
            {
                if (outcome.error.empty())
                {
                    outcome.error = "client timed out";
                }
                if (stream)
                {
                    stream->close();
                }
                io.stop();
            }
        });
        auto fail = [&](std::string message) {
            if (outcome.error.empty())
            {
                outcome.error = std::move(message);
            }
            if (stream)
            {
                stream->close();
            }
            io.stop();
        };

        asio::error_code connect_error;
        asio::ip::tcp::socket socket(io);
        socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), connect_error);
        if (connect_error)
        {
            outcome.error = "client connect: " + connect_error.message();
            return outcome;
        }

        stream = std::make_shared<selenite::SocketStream>(std::move(socket), nullptr, true, false, std::string());
        if (!stream->can_upgrade_client_tls())
        {
            fail("plaintext client is not upgradable");
            return outcome;
        }

        auto session = std::make_shared<selenite::ClientTlsSession>();
        stream->async_write(asio::buffer(kPlainRequest), [&, session](const asio::error_code& error, std::size_t transferred) {
            if (error || transferred != kPlainRequest.size())
            {
                fail("client plaintext write: " + (error ? error.message() : std::string("short write")));
                return;
            }
            auto reply = std::make_shared<char>('\0');
            stream->async_read_some(asio::buffer(reply.get(), 1), [&, session, reply](const asio::error_code& read_error, std::size_t read_bytes) {
                if (read_error || read_bytes != 1)
                {
                    fail("client plaintext read: " + (read_error ? read_error.message() : std::string("short read")));
                    return;
                }
                if (*reply != 'S')
                {
                    fail("client plaintext reply mismatch");
                    return;
                }
                stream->async_upgrade_client_tls(client_context, false, std::string(), session, [&, session](const asio::error_code& upgrade_error) {
                    if (upgrade_error)
                    {
                        fail("client TLS upgrade: " + upgrade_error.message());
                        return;
                    }
                    if (!stream->using_tls())
                    {
                        fail("client is not using TLS after upgrade");
                        return;
                    }
                    if (!stream->alpn_protocol().empty())
                    {
                        fail("client ALPN protocol is not empty after upgrade");
                        return;
                    }
                    if (stream->can_upgrade_client_tls())
                    {
                        fail("client still reports upgradeable after upgrade");
                        return;
                    }
                    stream->async_write(asio::buffer(kPing), [&](const asio::error_code& write_error, std::size_t written) {
                        if (write_error || written != kPing.size())
                        {
                            fail("client TLS write: " + (write_error ? write_error.message() : std::string("short write")));
                            return;
                        }
                        auto pong = std::make_shared<std::array<char, 4>>();
                        async_read_exact(*stream, asio::buffer(*pong), [&, pong](const asio::error_code& pong_error, std::size_t pong_bytes) {
                            if (pong_error || pong_bytes != pong->size())
                            {
                                fail("client TLS read: " + (pong_error ? pong_error.message() : std::string("short read")));
                                return;
                            }
                            if (*pong != kPong)
                            {
                                fail("client TLS payload mismatch");
                                return;
                            }
                            outcome.completed = true;
                            stream->close();
                            io.stop();
                        });
                    });
                });
            });
        });

        io.run();
        return outcome;
    }

    std::string run_invalid_upgrade_checks()
    {
        asio::io_context io;
        auto client_context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
        {
            auto stream = std::make_shared<selenite::SocketStream>(asio::ip::tcp::socket(io), nullptr, true, false, std::string());
            bool closed_completed = false;
            std::string closed_error;
            stream->async_upgrade_client_tls(client_context, false, std::string(), nullptr, [&](const asio::error_code& error) {
                closed_completed = true;
                if (!error)
                {
                    closed_error = "closed stream upgrade unexpectedly succeeded";
                }
            });
            io.run();
            io.restart();
            if (!closed_completed)
            {
                return "closed stream upgrade did not invoke handler";
            }
            if (!closed_error.empty())
            {
                return closed_error;
            }
        }

        asio::ip::tcp::acceptor acceptor(io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
        asio::ip::tcp::socket socket(io);
        asio::error_code connect_error;
        socket.connect(acceptor.local_endpoint(), connect_error);
        if (connect_error)
        {
            return "invalid-state check connect failed: " + connect_error.message();
        }
        auto stream = std::make_shared<selenite::SocketStream>(std::move(socket), nullptr, true, false, std::string());
        if (!stream->can_upgrade_client_tls())
        {
            return "open plaintext client stream is not upgradable";
        }
        bool null_completed = false;
        std::string null_error;
        stream->async_upgrade_client_tls(nullptr, false, std::string(), nullptr, [&](const asio::error_code& error) {
            null_completed = true;
            if (!error)
            {
                null_error = "null context upgrade unexpectedly succeeded";
            }
        });
        io.run();
        stream->close();
        acceptor.close();
        if (!null_completed)
        {
            return "null context upgrade did not invoke handler";
        }
        return null_error;
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: socket_tls_upgrade_test <cert> <key>\n");
        return 2;
    }
    const std::string cert_pem = read_pem_file(argv[1]);
    const std::string key_pem = read_pem_file(argv[2]);
    if (cert_pem.empty() || key_pem.empty())
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: failed to read certificate or key PEM\n");
        return 2;
    }

    std::string error_code;
    auto server_context = selenite::make_server_tls_context(cert_pem, key_pem, {}, error_code);
    if (!server_context)
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: server TLS context failed: %s\n", error_code.c_str());
        return 1;
    }
    auto client_context = selenite::make_client_tls_context(false, std::string(), std::string(), std::string(), error_code);
    if (!client_context)
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: client TLS context failed: %s\n", error_code.c_str());
        return 1;
    }

    asio::io_context server_io;
    asio::ip::tcp::acceptor acceptor(server_io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const std::uint16_t port = acceptor.local_endpoint().port();
    auto server_state = std::make_shared<ServerState>();
    std::thread server_thread(
        [&server_io, &acceptor, server_context, server_state]() { run_server(server_io, acceptor, server_context, server_state); });

    ClientOutcome outcome = run_client(port, client_context);
    server_thread.join();

    if (!outcome.error.empty())
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: %s\n", outcome.error.c_str());
        return 1;
    }
    if (!outcome.completed)
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: client did not complete\n");
        return 1;
    }
    if (!server_state->error.empty())
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: %s\n", server_state->error.c_str());
        return 1;
    }
    if (!server_state->completed)
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: server did not complete\n");
        return 1;
    }

    const std::string invalid_error = run_invalid_upgrade_checks();
    if (!invalid_error.empty())
    {
        std::fprintf(stderr, "socket_tls_upgrade_test: %s\n", invalid_error.c_str());
        return 1;
    }

    std::printf("socket_tls_upgrade_test passed\n");
    return 0;
}
