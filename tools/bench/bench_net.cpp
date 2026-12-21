#include "bench_net.hpp"

#include "bench_runtime.hpp"

#include "selenite_http_server.hpp"
#include "selenite_socket_stream.hpp"
#include "selenite_ws.hpp"

#include <asio.hpp>

#if !defined(_WIN32)
    #include <sys/types.h>
#endif

#if defined(SELENITE_ENABLE_TLS) && SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
    #include <zlib.h>
#endif

#if defined(SELENITE_ENABLE_TLS) && SELENITE_ENABLE_TLS && defined(SELENITE_ENABLE_HTTP2) && SELENITE_ENABLE_HTTP2
    #if defined(_MSC_VER) && !defined(NGHTTP2_NO_SSIZE_T)
        #include <BaseTsd.h>
        #ifndef _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
            #define _SSIZE_T_DEFINED
        #endif
    #endif
    #include <nghttp2/nghttp2.h>
    #include <openssl/ssl.h>

    #if NGHTTP2_VERSION_NUM >= 0x013c00
using NgHttp2Size = nghttp2_ssize;
    #else
using NgHttp2Size = ssize_t;
    #endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace selenite_bench
{
    namespace
    {
        std::string lower_ascii(std::string value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return value;
        }

        bool read_text_file(const std::string& path, std::string& out)
        {
            std::ifstream stream(path, std::ios::binary);
            if (!stream)
            {
                return false;
            }
            out.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
            return !out.empty();
        }

        std::shared_ptr<selenite::HttpServer> make_bench_http_server(
            const std::shared_ptr<selenite::Runtime>& runtime, selenite::HttpServerOptions options, selenite::HttpServer::Handler handler)
        {
            options.cpu_pool = &runtime->cpu_pool;
            const std::size_t workers = runtime->io_worker_count();
            if (workers > 1)
            {
                options.io_workers = std::to_string(workers);
                return std::make_shared<selenite::HttpServer>(runtime->io_pool, std::move(options), std::move(handler));
            }
            return std::make_shared<selenite::HttpServer>(runtime->io, std::move(options), std::move(handler));
        }

        std::shared_ptr<selenite::Handle> make_tcp_handle(
            const std::shared_ptr<selenite::Runtime>& runtime, asio::ip::tcp::socket socket, selenite::RuntimeIoShard& shard)
        {
            auto handle = std::make_shared<selenite::Handle>(shard, selenite::handle_kind::tcp_socket);
            handle->runtime = runtime;
            asio::error_code ec;
            socket.set_option(asio::ip::tcp::no_delay(true), ec);
            handle->tcp_socket = std::move(socket);
            return handle;
        }

        std::shared_ptr<selenite::SocketStream> make_socket_stream(asio::ip::tcp::socket socket, bool is_client)
        {
#if defined(SELENITE_ENABLE_TLS) && SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            return std::make_shared<selenite::SocketStream>(std::move(socket), tls_context, is_client, false, std::string());
#else
            return std::make_shared<selenite::SocketStream>(std::move(socket), is_client, false, std::string());
#endif
        }

        bool ascii_equal_ci(const char* left, const char* right, std::size_t count)
        {
            for (std::size_t index = 0; index < count; ++index)
            {
                char a = left[index];
                char b = right[index];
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
                    return false;
                }
            }
            return true;
        }

        bool ascii_contains_ci(const char* text, std::size_t length, const char* needle)
        {
            const std::size_t needle_length = std::strlen(needle);
            if (needle_length == 0 || length < needle_length)
            {
                return false;
            }
            for (std::size_t index = 0; index + needle_length <= length; ++index)
            {
                if (ascii_equal_ci(text + index, needle, needle_length))
                {
                    return true;
                }
            }
            return false;
        }

        bool header_has_token(const std::string& buffer, std::size_t header_end, const char* name, const char* token)
        {
            const std::size_t name_length = std::strlen(name);
            std::size_t line_start = 0;
            while (line_start < header_end)
            {
                std::size_t line_end = buffer.find("\r\n", line_start);
                if (line_end == std::string::npos || line_end > header_end)
                {
                    line_end = header_end;
                }
                const std::size_t colon = buffer.find(':', line_start);
                if (colon != std::string::npos && colon < line_end && colon - line_start == name_length
                    && ascii_equal_ci(buffer.data() + line_start, name, name_length))
                {
                    std::size_t value_start = colon + 1;
                    while (value_start < line_end && (buffer[value_start] == ' ' || buffer[value_start] == '\t'))
                    {
                        ++value_start;
                    }
                    std::size_t value_end = line_end;
                    while (value_end > value_start && (buffer[value_end - 1] == ' ' || buffer[value_end - 1] == '\t'))
                    {
                        --value_end;
                    }
                    if (ascii_contains_ci(buffer.data() + value_start, value_end - value_start, token))
                    {
                        return true;
                    }
                }
                if (line_end >= header_end)
                {
                    break;
                }
                line_start = line_end + 2;
            }
            return false;
        }

        bool parse_complete_response(const std::string& buffer, std::size_t& consumed, std::size_t& header_end)
        {
            header_end = buffer.find("\r\n\r\n");
            if (header_end == std::string::npos)
            {
                return false;
            }
            std::size_t content_length = 0;
            std::size_t line_start = 0;
            while (line_start < header_end)
            {
                std::size_t line_end = buffer.find("\r\n", line_start);
                if (line_end == std::string::npos || line_end > header_end)
                {
                    line_end = header_end;
                }
                const std::size_t colon = buffer.find(':', line_start);
                if (colon != std::string::npos && colon < line_end && colon - line_start == 14
                    && ascii_equal_ci(buffer.data() + line_start, "content-length", 14))
                {
                    std::size_t cursor = colon + 1;
                    while (cursor < line_end && (buffer[cursor] == ' ' || buffer[cursor] == '\t'))
                    {
                        ++cursor;
                    }
                    content_length = 0;
                    while (cursor < line_end && buffer[cursor] >= '0' && buffer[cursor] <= '9')
                    {
                        content_length = content_length * 10 + static_cast<std::size_t>(buffer[cursor] - '0');
                        ++cursor;
                    }
                }
                if (line_end >= header_end)
                {
                    break;
                }
                line_start = line_end + 2;
            }
            const std::size_t total = header_end + 4 + content_length;
            if (buffer.size() < total)
            {
                return false;
            }
            consumed = total;
            return true;
        }

        bool gzip_compress_payload(const std::string& input, std::string& out)
        {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
            out.clear();
            z_stream stream{};
            if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            {
                return false;
            }
            const uLong bound = deflateBound(&stream, static_cast<uLong>(input.size()));
            out.resize(static_cast<std::size_t>(bound));
            stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
            stream.avail_in = static_cast<uInt>(input.size());
            stream.next_out = reinterpret_cast<Bytef*>(out.data());
            stream.avail_out = static_cast<uInt>(out.size());
            const int rc = deflate(&stream, Z_FINISH);
            deflateEnd(&stream);
            if (rc != Z_STREAM_END)
            {
                out.clear();
                return false;
            }
            out.resize(static_cast<std::size_t>(stream.total_out));
            return !out.empty();
#else
            (void)input;
            out.clear();
            return false;
#endif
        }

        std::string make_compressible_body(std::size_t size)
        {
            static const char pattern[] = "compressible-benchmark-payload-0123456789-abcdefghijklmnopqrstuvwxyz-";
            std::string body;
            body.reserve(size);
            while (body.size() < size)
            {
                const std::size_t take = std::min(size - body.size(), sizeof(pattern) - 1);
                body.append(pattern, take);
            }
            return body;
        }

        std::string make_json_request_body(std::size_t size)
        {
            std::string body;
            body.reserve(size + 128);
            std::uint32_t state = 2463534242u;
            std::size_t index = 0;
            while (body.size() < size)
            {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                const unsigned int value = state % 100000u;
                body += "{\"id\":";
                body += std::to_string(index);
                body += ",\"name\":\"row-";
                body += std::to_string(index * 2654435761u % 9973u);
                body += "\",\"value\":";
                body += std::to_string(value);
                body += ",\"text\":\"";
                for (int part = 0; part < 4; ++part)
                {
                    state ^= state << 13;
                    state ^= state >> 17;
                    state ^= state << 5;
                    const unsigned int word = state;
                    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
                    for (int shift = 0; shift < 6; ++shift)
                    {
                        body.push_back(alphabet[(word >> (shift * 5)) % 36]);
                    }
                }
                body += "\"}\n";
                ++index;
            }
            body.resize(size);
            return body;
        }

        std::uint64_t fnv1a_hash(const std::string& data)
        {
            std::uint64_t hash = 1469598103934665603ull;
            for (unsigned char byte : data)
            {
                hash ^= static_cast<std::uint64_t>(byte);
                hash *= 1099511628211ull;
            }
            return hash;
        }

        std::string hex_hash(std::uint64_t value)
        {
            char buffer[17];
            static const char digits[] = "0123456789abcdef";
            for (int index = 15; index >= 0; --index)
            {
                buffer[index] = digits[value & 0x0Fu];
                value >>= 4;
            }
            buffer[16] = '\0';
            return std::string(buffer, 16);
        }

        struct ChunkedResponseParser
        {
            bool headers_done = false;
            bool chunked = false;
            bool done = false;
            bool has_chunk = false;
            std::size_t chunk_remaining = 0;
            std::size_t expected_length = 0;
            std::size_t decoded = 0;

            bool feed(std::string& buffer)
            {
                for (;;)
                {
                    if (!headers_done)
                    {
                        const std::size_t header_end = buffer.find("\r\n\r\n");
                        if (header_end == std::string::npos)
                        {
                            return false;
                        }
                        std::string headers = lower_ascii(buffer.substr(0, header_end));
                        if (headers.find("transfer-encoding:") != std::string::npos && headers.find("chunked") != std::string::npos)
                        {
                            chunked = true;
                        }
                        const std::size_t length_pos = headers.find("content-length:");
                        if (length_pos != std::string::npos)
                        {
                            std::size_t cursor = length_pos + 15;
                            while (cursor < headers.size() && (headers[cursor] == ' ' || headers[cursor] == '\t'))
                            {
                                ++cursor;
                            }
                            while (cursor < headers.size() && headers[cursor] >= '0' && headers[cursor] <= '9')
                            {
                                expected_length = expected_length * 10 + static_cast<std::size_t>(headers[cursor] - '0');
                                ++cursor;
                            }
                        }
                        buffer.erase(0, header_end + 4);
                        headers_done = true;
                    }
                    if (done)
                    {
                        return true;
                    }
                    if (chunked)
                    {
                        if (!has_chunk)
                        {
                            const std::size_t line_end = buffer.find("\r\n");
                            if (line_end == std::string::npos)
                            {
                                return false;
                            }
                            std::size_t value = 0;
                            bool valid = line_end > 0;
                            for (std::size_t index = 0; index < line_end; ++index)
                            {
                                const char c = buffer[index];
                                if (c == ';' || c == ' ')
                                {
                                    break;
                                }
                                std::size_t digit = 0;
                                if (c >= '0' && c <= '9')
                                {
                                    digit = static_cast<std::size_t>(c - '0');
                                }
                                else if (c >= 'a' && c <= 'f')
                                {
                                    digit = static_cast<std::size_t>(c - 'a' + 10);
                                }
                                else if (c >= 'A' && c <= 'F')
                                {
                                    digit = static_cast<std::size_t>(c - 'A' + 10);
                                }
                                else
                                {
                                    valid = false;
                                    break;
                                }
                                value = value * 16 + digit;
                            }
                            if (!valid)
                            {
                                return false;
                            }
                            buffer.erase(0, line_end + 2);
                            if (value == 0)
                            {
                                if (buffer.size() >= 2 && buffer.compare(0, 2, "\r\n") == 0)
                                {
                                    buffer.erase(0, 2);
                                }
                                else
                                {
                                    const std::size_t trailers_end = buffer.find("\r\n\r\n");
                                    if (trailers_end == std::string::npos)
                                    {
                                        return false;
                                    }
                                    buffer.erase(0, trailers_end + 4);
                                }
                                done = true;
                                return true;
                            }
                            chunk_remaining = value;
                            has_chunk = true;
                        }
                        if (buffer.size() < chunk_remaining + 2)
                        {
                            return false;
                        }
                        decoded += chunk_remaining;
                        buffer.erase(0, chunk_remaining + 2);
                        chunk_remaining = 0;
                        has_chunk = false;
                    }
                    else
                    {
                        const std::size_t remaining = expected_length > decoded ? expected_length - decoded : 0;
                        if (remaining == 0)
                        {
                            done = true;
                            return true;
                        }
                        const std::size_t take = std::min(remaining, buffer.size());
                        decoded += take;
                        buffer.erase(0, take);
                        if (decoded >= expected_length)
                        {
                            done = true;
                            return true;
                        }
                        return false;
                    }
                }
            }
        };

        struct RawServerConn : std::enable_shared_from_this<RawServerConn>
        {
            std::shared_ptr<selenite::Runtime> runtime;
            std::shared_ptr<selenite::Handle> handle;
            std::size_t message_size = 0;
            std::array<char, 65536> buffer{};
            std::string inbox;
            std::atomic<bool> closed{ false };

            void start()
            {
                read_loop();
            }

            void read_loop()
            {
                auto self = shared_from_this();
                handle->async_read_some(asio::buffer(buffer), [self](const asio::error_code& ec, std::size_t bytes) {
                    if (ec || self->closed.load())
                    {
                        return;
                    }
                    self->inbox.append(self->buffer.data(), bytes);
                    self->process();
                    if (!self->closed.load())
                    {
                        self->read_loop();
                    }
                });
            }

            void process()
            {
                while (inbox.size() >= message_size)
                {
                    std::string message(inbox.data(), message_size);
                    inbox.erase(0, message_size);
                    handle->queue_write(std::move(message));
                }
            }

            void close()
            {
                if (closed.exchange(true))
                {
                    return;
                }
                auto self = shared_from_this();
                if (!handle || handle->transport_io_stopped())
                {
                    return;
                }
                handle->closed.store(true);
                handle->post_transport([self]() {
                    if (self->handle)
                    {
                        self->handle->close_transport();
                    }
                });
            }
        };

        struct RawEchoServer : std::enable_shared_from_this<RawEchoServer>
        {
            std::shared_ptr<selenite::Runtime> runtime;
            std::size_t message_size = 0;
            asio::ip::tcp::acceptor acceptor;
            std::mutex connections_mutex;
            std::vector<std::shared_ptr<RawServerConn>> connections;
            std::atomic<bool> stopped{ false };

            RawEchoServer(const std::shared_ptr<selenite::Runtime>& rt, std::size_t size)
                : runtime(rt)
                , message_size(size)
                , acceptor(rt->io)
            {
            }

            bool start(std::uint16_t& port, std::string& error_code)
            {
                asio::error_code ec;
                const asio::ip::tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), 0);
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
                    acceptor.listen(1024, ec);
                }
                if (ec)
                {
                    error_code = ec.message();
                    return false;
                }
                port = acceptor.local_endpoint(ec).port();
                do_accept();
                return true;
            }

            void do_accept()
            {
                if (stopped.load())
                {
                    return;
                }
                auto self = shared_from_this();
                selenite::RuntimeIoShard* child_shard = runtime->io_pool.choose_shard();
                if (child_shard == nullptr)
                {
                    return;
                }
                asio::io_context& child_io = child_shard->io;
                acceptor.async_accept(
                    child_io,
                    asio::bind_executor(
                        child_io.get_executor(), [self, child_shard](const asio::error_code& ec, asio::ip::tcp::socket socket) {
                            if (ec)
                            {
                                if (!self->stopped.load())
                                {
                                    asio::post(self->runtime->io, [self]() { self->do_accept(); });
                                }
                                return;
                            }
                            if (self->stopped.load())
                            {
                                asio::error_code ignored;
                                socket.close(ignored);
                                return;
                            }
                            auto connection = std::make_shared<RawServerConn>();
                            connection->runtime = self->runtime;
                            connection->message_size = self->message_size;
                            connection->handle = make_tcp_handle(self->runtime, std::move(socket), *child_shard);
                            {
                                std::lock_guard<std::mutex> lock(self->connections_mutex);
                                self->connections.push_back(connection);
                            }
                            connection->start();
                            if (!self->stopped.load())
                            {
                                asio::post(self->runtime->io, [self]() { self->do_accept(); });
                            }
                        }));
            }

            void stop()
            {
                if (stopped.exchange(true))
                {
                    return;
                }
                asio::error_code ec;
                acceptor.close(ec);
                std::vector<std::shared_ptr<RawServerConn>> live;
                {
                    std::lock_guard<std::mutex> lock(connections_mutex);
                    live.swap(connections);
                }
                for (auto& connection : live)
                {
                    connection->close();
                }
            }
        };

        struct RawClientConn : std::enable_shared_from_this<RawClientConn>
        {
            std::shared_ptr<selenite::Runtime> runtime;
            std::shared_ptr<selenite::Handle> handle;
            std::size_t message_size = 0;
            std::size_t target = 0;
            std::size_t window = 8;
            std::string payload;
            std::array<char, 65536> buffer{};
            std::string inbox;
            std::deque<std::uint64_t> sent_times;
            std::size_t sent = 0;
            std::size_t received = 0;
            LatencyRecorder* recorder = nullptr;
            std::shared_ptr<std::promise<void>> done;
            bool finished = false;

            void start()
            {
                read_loop();
                send_more();
            }

            void send_more()
            {
                while (!finished && sent < target && sent_times.size() < window)
                {
                    sent_times.push_back(steady_now_ns());
                    ++sent;
                    handle->queue_write(payload);
                }
            }

            void read_loop()
            {
                auto self = shared_from_this();
                handle->async_read_some(asio::buffer(buffer), [self](const asio::error_code& ec, std::size_t bytes) {
                    if (ec || self->finished)
                    {
                        return;
                    }
                    self->inbox.append(self->buffer.data(), bytes);
                    self->process();
                    if (!self->finished)
                    {
                        self->read_loop();
                    }
                });
            }

            void process()
            {
                while (inbox.size() >= message_size && !finished)
                {
                    inbox.erase(0, message_size);
                    if (!sent_times.empty())
                    {
                        const std::uint64_t begin = sent_times.front();
                        sent_times.pop_front();
                        const std::uint64_t end = steady_now_ns();
                        if (recorder != nullptr)
                        {
                            recorder->add_ns(end > begin ? end - begin : 0);
                        }
                    }
                    ++received;
                    if (received >= target)
                    {
                        finish();
                        return;
                    }
                }
                send_more();
            }

            void finish()
            {
                if (finished)
                {
                    return;
                }
                finished = true;
                if (handle)
                {
                    handle->closed.store(true);
                    handle->close_transport();
                }
                if (done)
                {
                    done->set_value();
                }
            }

            void close()
            {
                finished = true;
                if (handle)
                {
                    handle->closed.store(true);
                    handle->close_transport();
                }
            }
        };

        struct Http1ClientConn;

        struct Http1ClientState
        {
            std::shared_ptr<asio::io_context> io;
            std::vector<std::shared_ptr<Http1ClientConn>> connections;
            LatencyRecorder* recorder = nullptr;
            std::size_t target = 0;
            std::size_t completed = 0;
            bool require_ok = false;
            bool require_gzip = false;
            bool stopped = false;
            bool failed = false;
            std::string failure_reason;
            std::shared_ptr<std::promise<void>> done;

            void finish();
        };

        struct Http1ClientConn : std::enable_shared_from_this<Http1ClientConn>
        {
            Http1ClientState* state = nullptr;
            asio::ip::tcp::socket socket;
            std::string request;
            std::string incoming;
            std::array<char, 8192> buffer{};
            std::size_t remaining = 0;
            std::uint64_t request_start = 0;
            bool reading = false;

            explicit Http1ClientConn(asio::io_context& io)
                : socket(io)
            {
            }

            void start()
            {
                send_next();
            }

            void send_next()
            {
                if (remaining == 0 || state == nullptr || state->stopped)
                {
                    return;
                }
                request_start = steady_now_ns();
                auto self = shared_from_this();
                asio::async_write(socket, asio::buffer(request), [self](const asio::error_code& ec, std::size_t) {
                    if (ec)
                    {
                        self->mark_failed();
                        return;
                    }
                    self->read_more();
                });
            }

            void read_more()
            {
                if (reading || state == nullptr || state->stopped)
                {
                    return;
                }
                reading = true;
                auto self = shared_from_this();
                socket.async_read_some(asio::buffer(buffer), [self](const asio::error_code& ec, std::size_t bytes) {
                    self->reading = false;
                    if (ec || bytes == 0)
                    {
                        if (self->state != nullptr && self->state->failure_reason.empty())
                        {
                            self->state->failure_reason = ec ? ("read:" + ec.message()) : "eof";
                            if (!self->incoming.empty())
                            {
                                self->state->failure_reason += "|"
                                    + self->incoming.substr(0, std::min<std::size_t>(self->incoming.size(), 160));
                            }
                        }
                        self->mark_failed();
                        return;
                    }
                    self->incoming.append(self->buffer.data(), bytes);
                    self->process();
                    if (!self->state->stopped)
                    {
                        self->read_more();
                    }
                });
            }

            void process()
            {
                for (;;)
                {
                    std::size_t consumed = 0;
                    std::size_t header_end = 0;
                    if (!parse_complete_response(incoming, consumed, header_end))
                    {
                        return;
                    }
                    if (state->require_ok && (incoming.size() < 12 || incoming.compare(0, 12, "HTTP/1.1 200") != 0))
                    {
                        state->failure_reason = "status:" + incoming.substr(0, std::min<std::size_t>(incoming.find("\r\n"), 64));
                        mark_failed();
                        return;
                    }
                    if (state->require_gzip && !header_has_token(incoming, header_end, "content-encoding", "gzip"))
                    {
                        state->failure_reason = "missing_gzip";
                        mark_failed();
                        return;
                    }
                    incoming.erase(0, consumed);
                    const std::uint64_t end = steady_now_ns();
                    state->recorder->add_ns(end > request_start ? end - request_start : 0);
                    ++state->completed;
                    if (state->completed >= state->target)
                    {
                        state->finish();
                        return;
                    }
                    if (remaining > 0)
                    {
                        --remaining;
                    }
                    if (remaining == 0)
                    {
                        return;
                    }
                    send_next();
                    return;
                }
            }

            void mark_failed()
            {
                if (state != nullptr && !state->stopped)
                {
                    state->failed = true;
                    if (state->failure_reason.empty())
                    {
                        state->failure_reason = "socket";
                    }
                    state->finish();
                }
            }

            void close_now()
            {
                asio::error_code ec;
                socket.close(ec);
            }
        };

        void Http1ClientState::finish()
        {
            if (stopped)
            {
                return;
            }
            stopped = true;
            for (auto& connection : connections)
            {
                connection->close_now();
            }
            if (done)
            {
                done->set_value();
            }
        }

        struct StreamClientConn;

        struct StreamClientState
        {
            std::shared_ptr<asio::io_context> io;
            std::vector<std::shared_ptr<StreamClientConn>> connections;
            LatencyRecorder* recorder = nullptr;
            std::size_t target = 0;
            std::size_t completed = 0;
            std::size_t expected_bytes_per_stream = 0;
            std::size_t bytes_received = 0;
            bool stopped = false;
            bool failed = false;
            std::shared_ptr<std::promise<void>> done;

            void finish();
        };

        struct StreamClientConn : std::enable_shared_from_this<StreamClientConn>
        {
            StreamClientState* state = nullptr;
            asio::ip::tcp::socket socket;
            std::string request;
            std::string incoming;
            std::array<char, 32768> buffer{};
            ChunkedResponseParser parser;
            std::uint64_t request_start = 0;

            explicit StreamClientConn(asio::io_context& io)
                : socket(io)
            {
            }

            void start()
            {
                request_start = steady_now_ns();
                auto self = shared_from_this();
                asio::async_write(socket, asio::buffer(request), [self](const asio::error_code& ec, std::size_t) {
                    if (ec)
                    {
                        self->mark_failed();
                        return;
                    }
                    self->read_more();
                });
            }

            void read_more()
            {
                auto self = shared_from_this();
                socket.async_read_some(asio::buffer(buffer), [self](const asio::error_code& ec, std::size_t bytes) {
                    if (ec || bytes == 0)
                    {
                        self->mark_failed();
                        return;
                    }
                    self->incoming.append(self->buffer.data(), bytes);
                    if (self->parser.feed(self->incoming))
                    {
                        const std::uint64_t end = steady_now_ns();
                        self->state->recorder->add_ns(end > self->request_start ? end - self->request_start : 0);
                        self->state->bytes_received += self->parser.decoded;
                        if (self->state->expected_bytes_per_stream > 0
                            && self->parser.decoded != self->state->expected_bytes_per_stream)
                        {
                            self->state->failed = true;
                        }
                        ++self->state->completed;
                        if (self->state->completed >= self->state->target)
                        {
                            self->state->finish();
                        }
                        return;
                    }
                    if (!self->state->stopped)
                    {
                        self->read_more();
                    }
                });
            }

            void mark_failed()
            {
                if (state != nullptr && !state->stopped)
                {
                    state->failed = true;
                    state->finish();
                }
            }

            void close_now()
            {
                asio::error_code ec;
                socket.close(ec);
            }
        };

        void StreamClientState::finish()
        {
            if (stopped)
            {
                return;
            }
            stopped = true;
            for (auto& connection : connections)
            {
                connection->close_now();
            }
            if (done)
            {
                done->set_value();
            }
        }

        struct StreamServerState;

        struct StreamJob : std::enable_shared_from_this<StreamJob>
        {
            std::shared_ptr<selenite::HttpExchange> exchange;
            StreamServerState* state = nullptr;
            std::shared_ptr<const std::string> chunk;
            bool noisy = false;
            std::size_t chunk_count = 0;
            std::size_t remaining = 0;
            bool started = false;
            bool waiting = false;
            bool closed = false;
            bool finished = false;
        };

        struct StreamServerState
        {
            std::mutex mutex;
            std::condition_variable cv;
            std::vector<std::shared_ptr<StreamJob>> jobs;
            std::thread worker;
            bool stopping = false;
            std::atomic<std::size_t> drains{ 0 };
            std::atomic<std::size_t> waits{ 0 };

            void start()
            {
                worker = std::thread([this]() { worker_loop(); });
            }

            void add(const std::shared_ptr<StreamJob>& job)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    jobs.push_back(job);
                }
                cv.notify_all();
            }

            void stop()
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stopping = true;
                }
                cv.notify_all();
                if (worker.joinable())
                {
                    worker.join();
                }
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    jobs.clear();
                }
            }

            void worker_loop()
            {
                for (;;)
                {
                    std::vector<std::shared_ptr<StreamJob>> snapshot;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        cv.wait(lock, [&]() { return stopping || !jobs.empty(); });
                        if (stopping)
                        {
                            return;
                        }
                        snapshot = jobs;
                    }
                    bool progressed = false;
                    for (const std::shared_ptr<StreamJob>& job : snapshot)
                    {
                        bool closed = false;
                        bool finished = false;
                        bool waiting = false;
                        bool started = false;
                        std::size_t remaining = 0;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            closed = job->closed;
                            finished = job->finished;
                            waiting = job->waiting;
                            started = job->started;
                            remaining = job->remaining;
                        }
                        if (closed || finished)
                        {
                            continue;
                        }
                        if (waiting)
                        {
                            continue;
                        }
                        if (!started)
                        {
                            selenite::HttpHeaderList headers;
                            headers.emplace_back("content-type", job->noisy ? "text/plain" : "application/octet-stream");
                            bool ok = false;
                            if (job->exchange && !job->exchange->is_closed())
                            {
                                ok = job->exchange->start_stream(200, headers);
                            }
                            {
                                std::lock_guard<std::mutex> lock(mutex);
                                job->started = true;
                                if (!ok)
                                {
                                    job->closed = true;
                                }
                                else
                                {
                                    job->remaining = job->chunk_count;
                                }
                            }
                            progressed = true;
                            if (!ok)
                            {
                                continue;
                            }
                            remaining = job->chunk_count;
                        }
                        if (remaining > 0)
                        {
                            bool written = false;
                            if (job->exchange && !job->exchange->is_closed())
                            {
                                written = job->exchange->write_chunk(*job->chunk);
                            }
                            if (written)
                            {
                                std::size_t left = 0;
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    if (job->remaining > 0)
                                    {
                                        --job->remaining;
                                    }
                                    left = job->remaining;
                                    if (left == 0)
                                    {
                                        job->finished = true;
                                    }
                                }
                                progressed = true;
                                if (left == 0 && job->exchange && !job->exchange->is_closed())
                                {
                                    job->exchange->finish_stream("");
                                }
                            }
                            else if (!job->exchange || job->exchange->is_closed())
                            {
                                std::lock_guard<std::mutex> lock(mutex);
                                job->closed = true;
                            }
                            else
                            {
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    job->waiting = true;
                                }
                                waits.fetch_add(1);
                                std::weak_ptr<StreamJob> weak = job;
                                job->exchange->set_drain_callback([weak, this]() {
                                    if (auto locked = weak.lock())
                                    {
                                        {
                                            std::lock_guard<std::mutex> lock(mutex);
                                            locked->waiting = false;
                                        }
                                        drains.fetch_add(1);
                                        cv.notify_all();
                                    }
                                });
                            }
                        }
                    }
                    if (!progressed)
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        bool ready = false;
                        for (const auto& job : jobs)
                        {
                            if (!job->closed && !job->finished && !job->waiting)
                            {
                                ready = true;
                                break;
                            }
                        }
                        if (!stopping && !ready)
                        {
                            cv.wait(lock);
                        }
                    }
                }
            }
        };

#if defined(SELENITE_ENABLE_TLS) && SELENITE_ENABLE_TLS && defined(SELENITE_ENABLE_HTTP2) && SELENITE_ENABLE_HTTP2
        class H2BenchClient
        {
        public:
            H2BenchClient()
                : context_(asio::ssl::context::tls_client)
            {
                context_.set_options(
                    asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3
                    | asio::ssl::context::no_tlsv1 | asio::ssl::context::no_tlsv1_1);
                context_.set_verify_mode(asio::ssl::verify_none);
                std::string wire;
                wire.push_back(static_cast<char>(2));
                wire.append("h2");
                SSL_CTX_set_alpn_protos(
                    context_.native_handle(), reinterpret_cast<const unsigned char*>(wire.data()),
                    static_cast<unsigned int>(wire.size()));
                work_ = std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(asio::make_work_guard(io_));
                thread_ = std::thread([this]() { io_.run(); });
            }

            ~H2BenchClient()
            {
                io_.stop();
                if (thread_.joinable())
                {
                    thread_.join();
                }
                if (session_ != nullptr)
                {
                    nghttp2_session_del(session_);
                    session_ = nullptr;
                }
            }

            bool connect(std::uint16_t port)
            {
                port_ = port;
                auto result = std::make_shared<std::promise<bool>>();
                auto future = result->get_future();
                asio::post(io_, [this, port, result]() {
                    stream_ = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(io_, context_);
                    const asio::ip::tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), port);
                    stream_->next_layer().async_connect(endpoint, [this, result](const asio::error_code& ec) {
                        if (ec)
                        {
                            result->set_value(false);
                            return;
                        }
                        asio::error_code ignored;
                        stream_->next_layer().set_option(asio::ip::tcp::no_delay(true), ignored);
                        stream_->async_handshake(asio::ssl::stream_base::client, [this, result](const asio::error_code& handshake_error) {
                            if (handshake_error)
                            {
                                result->set_value(false);
                                return;
                            }
                            const unsigned char* selected = nullptr;
                            unsigned int selected_len = 0;
                            SSL_get0_alpn_selected(stream_->native_handle(), &selected, &selected_len);
                            if (selected == nullptr || selected_len != 2 || selected[0] != 'h' || selected[1] != '2')
                            {
                                result->set_value(false);
                                return;
                            }
                            if (!init_session())
                            {
                                result->set_value(false);
                                return;
                            }
                            start_read_locked();
                            flush_session_locked();
                            result->set_value(true);
                        });
                    });
                });
                return future.get();
            }

            void configure_request_compression(std::shared_ptr<const std::string> compressed_body, std::string expected_response)
            {
                request_compression_ = true;
                request_body_ = std::move(compressed_body);
                expected_body_ = std::move(expected_response);
                validate_body_ = true;
            }

            void configure_expected_body(std::string expected_body)
            {
                expected_body_ = std::move(expected_body);
                validate_body_ = true;
            }

            void start(
                std::size_t target, std::size_t max_active, LatencyRecorder* recorder, std::shared_ptr<std::promise<void>> done,
                bool expect_gzip = false)
            {
                asio::post(io_, [this, target, max_active, recorder, done, expect_gzip]() {
                    target_ = target;
                    max_active_ = max_active;
                    recorder_ = recorder;
                    done_ = std::move(done);
                    expect_gzip_ = expect_gzip;
                    gzip_seen_ = 0;
                    if (target_ == 0)
                    {
                        finish_done();
                        return;
                    }
                    pump_locked();
                });
            }

            bool failed() const
            {
                return failed_.load();
            }

            int first_error() const
            {
                return first_error_.load();
            }

            const std::string& failure_reason() const
            {
                return failure_reason_;
            }

        private:
            struct BodyState
            {
                std::shared_ptr<const std::string> body;
                std::size_t offset = 0;
            };

            static NgHttp2Size data_read_callback(
                nghttp2_session*, std::int32_t, std::uint8_t* buf, std::size_t length, std::uint32_t* data_flags,
                nghttp2_data_source* source, void*)
            {
                auto* state = static_cast<BodyState*>(source->ptr);
                if (state == nullptr || !state->body)
                {
                    *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                    return 0;
                }
                const std::string& body = *state->body;
                const std::size_t chunk_limit = 4096;
                const std::size_t remaining = body.size() - state->offset;
                const std::size_t take = std::min({ remaining, length, chunk_limit });
                if (take > 0)
                {
                    std::memcpy(buf, body.data() + state->offset, take);
                    state->offset += take;
                }
                if (state->offset >= body.size())
                {
                    *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                }
                return static_cast<NgHttp2Size>(take);
            }

            bool init_session()
            {
                nghttp2_session_callbacks* callbacks = nullptr;
                if (nghttp2_session_callbacks_new(&callbacks) != 0)
                {
                    return false;
                }
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                nghttp2_session_callbacks_set_send_callback2(callbacks, &H2BenchClient::send_callback);
    #else
                nghttp2_session_callbacks_set_send_callback(callbacks, &H2BenchClient::send_callback);
    #endif
                nghttp2_session_callbacks_set_on_header_callback(callbacks, &H2BenchClient::on_header_callback);
                nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, &H2BenchClient::on_data_callback);
                nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, &H2BenchClient::on_stream_close_callback);
                const int rv = nghttp2_session_client_new(&session_, callbacks, this);
                nghttp2_session_callbacks_del(callbacks);
                if (rv != 0)
                {
                    session_ = nullptr;
                    return false;
                }
                return nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, nullptr, 0) == 0;
            }

            static NgHttp2Size send_callback(nghttp2_session*, const std::uint8_t* data, std::size_t length, int, void* user_data)
            {
                auto* self = static_cast<H2BenchClient*>(user_data);
                self->out_buffer_.append(reinterpret_cast<const char*>(data), length);
                return static_cast<NgHttp2Size>(length);
            }

            static int on_header_callback(
                nghttp2_session*, const nghttp2_frame* frame, const std::uint8_t* name, std::size_t name_length, const std::uint8_t* value,
                std::size_t value_length, std::uint8_t, void* user_data)
            {
                auto* self = static_cast<H2BenchClient*>(user_data);
                if (self == nullptr)
                {
                    return 0;
                }
                if (name_length == 7 && std::memcmp(name, ":status", 7) == 0 && value_length == 3)
                {
                    int status = 0;
                    for (std::size_t index = 0; index < 3; ++index)
                    {
                        if (value[index] < '0' || value[index] > '9')
                        {
                            status = 0;
                            break;
                        }
                        status = status * 10 + static_cast<int>(value[index] - '0');
                    }
                    self->response_status_[frame->hd.stream_id] = status;
                }
                if (self->expect_gzip_ && name_length == 16 && value_length == 4
                    && std::memcmp(name, "content-encoding", 16) == 0 && std::memcmp(value, "gzip", 4) == 0)
                {
                    ++self->gzip_seen_;
                }
                return 0;
            }

            static int on_data_callback(
                nghttp2_session*, std::uint8_t, std::int32_t stream_id, const std::uint8_t* data, std::size_t len, void* user_data)
            {
                auto* self = static_cast<H2BenchClient*>(user_data);
                if (self != nullptr && len > 0)
                {
                    self->response_bodies_[stream_id].append(reinterpret_cast<const char*>(data), len);
                }
                return 0;
            }

            static int on_stream_close_callback(
                nghttp2_session*, std::int32_t stream_id, std::uint32_t error_code, void* user_data)
            {
                auto* self = static_cast<H2BenchClient*>(user_data);
                auto it = self->starts_.find(stream_id);
                if (it != self->starts_.end())
                {
                    const std::uint64_t now = steady_now_ns();
                    if (self->recorder_ != nullptr)
                    {
                        self->recorder_->add_ns(now > it->second ? now - it->second : 0);
                    }
                    self->starts_.erase(it);
                }
                if (error_code != NGHTTP2_NO_ERROR)
                {
                    self->failed_.store(true);
                    int expected = 0;
                    if (self->first_error_.compare_exchange_strong(expected, static_cast<int>(error_code)))
                    {
                        self->failure_reason_ = "stream_error_" + std::to_string(error_code);
                    }
                }
                auto body_it = self->response_bodies_.find(stream_id);
                auto status_it = self->response_status_.find(stream_id);
                const int status = status_it != self->response_status_.end() ? status_it->second : 0;
                const std::string body = body_it != self->response_bodies_.end() ? body_it->second : std::string();
                if (body_it != self->response_bodies_.end())
                {
                    self->response_bodies_.erase(body_it);
                }
                if (status_it != self->response_status_.end())
                {
                    self->response_status_.erase(status_it);
                }
                if (self->request_compression_)
                {
                    auto state_it = self->body_states_.find(stream_id);
                    if (state_it != self->body_states_.end())
                    {
                        self->body_states_.erase(state_it);
                    }
                }
                if (status != 200)
                {
                    self->failed_.store(true);
                    int expected = 0;
                    if (self->first_error_.compare_exchange_strong(expected, -3))
                    {
                        self->failure_reason_ = "status_" + std::to_string(status) + "_" + body.substr(0, 64);
                    }
                }
                else if (self->validate_body_ && body != self->expected_body_)
                {
                    self->failed_.store(true);
                    int expected = 0;
                    if (self->first_error_.compare_exchange_strong(expected, -4))
                    {
                        self->failure_reason_ = "body_mismatch_" + body.substr(0, 64);
                    }
                }
                else if (self->expect_gzip_ && body.empty())
                {
                    self->failed_.store(true);
                    int expected = 0;
                    if (self->first_error_.compare_exchange_strong(expected, -5))
                    {
                        self->failure_reason_ = "empty_gzip_body";
                    }
                }
                ++self->completed_;
                if (self->active_ > 0)
                {
                    --self->active_;
                }
                asio::post(self->io_, [self]() { self->after_close_locked(); });
                return 0;
            }

            void after_close_locked()
            {
                if (completed_ >= target_)
                {
                    finish_done();
                    return;
                }
                pump_locked();
            }

            void pump_locked()
            {
                if (closed_ || session_ == nullptr)
                {
                    finish_done();
                    return;
                }
                while (active_ < max_active_ && submitted_ < target_)
                {
                    std::vector<std::pair<std::string, std::string>> headers;
                    if (request_compression_)
                    {
                        headers.emplace_back(":method", "POST");
                    }
                    else
                    {
                        headers.emplace_back(":method", "GET");
                    }
                    headers.emplace_back(":scheme", "https");
                    headers.emplace_back(":authority", "127.0.0.1:" + std::to_string(port_));
                    headers.emplace_back(":path", "/");
                    if (expect_gzip_)
                    {
                        headers.emplace_back("accept-encoding", "gzip");
                    }
                    if (request_compression_ && request_body_)
                    {
                        headers.emplace_back("content-type", "application/json");
                        headers.emplace_back("content-encoding", "gzip");
                        headers.emplace_back("content-length", std::to_string(request_body_->size()));
                    }
                    std::vector<nghttp2_nv> nva;
                    nva.reserve(headers.size());
                    for (const auto& header : headers)
                    {
                        nghttp2_nv nv{};
                        nv.name = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(header.first.data()));
                        nv.namelen = header.first.size();
                        nv.value = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(header.second.data()));
                        nv.valuelen = header.second.size();
                        nv.flags = NGHTTP2_NV_FLAG_NONE;
                        nva.push_back(nv);
                    }
                    std::unique_ptr<BodyState> body_state;
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                    nghttp2_data_provider2 provider{};
                    const nghttp2_data_provider2* provider_ptr = nullptr;
    #else
                    nghttp2_data_provider provider{};
                    const nghttp2_data_provider* provider_ptr = nullptr;
    #endif
                    if (request_compression_ && request_body_)
                    {
                        body_state = std::make_unique<BodyState>();
                        body_state->body = request_body_;
                        provider.source.ptr = body_state.get();
                        provider.read_callback = &H2BenchClient::data_read_callback;
                        provider_ptr = &provider;
                    }
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                    const std::int32_t stream_id =
                        nghttp2_submit_request2(session_, nullptr, nva.data(), nva.size(), provider_ptr, nullptr);
    #else
                    const std::int32_t stream_id =
                        nghttp2_submit_request(session_, nullptr, nva.data(), nva.size(), provider_ptr, nullptr);
    #endif
                    if (stream_id < 0)
                    {
                        failed_.store(true);
                        int expected = 0;
                        if (first_error_.compare_exchange_strong(expected, stream_id))
                        {
                            failure_reason_ = "submit_" + std::to_string(stream_id);
                        }
                        finish_done();
                        return;
                    }
                    if (body_state)
                    {
                        body_states_[stream_id] = std::move(body_state);
                    }
                    ++active_;
                    ++submitted_;
                    starts_[stream_id] = steady_now_ns();
                }
                flush_session_locked();
            }

            void flush_session_locked()
            {
                if (session_ == nullptr || closed_)
                {
                    return;
                }
                if (nghttp2_session_send(session_) != 0)
                {
                    close_locked(true, "session_send");
                    return;
                }
                start_write_locked();
            }

            void start_write_locked()
            {
                if (stream_ == nullptr || closed_ || writing_ || out_buffer_.empty())
                {
                    return;
                }
                write_buffer_.swap(out_buffer_);
                writing_ = true;
                asio::async_write(*stream_, asio::buffer(write_buffer_), [this](const asio::error_code& ec, std::size_t) {
                    writing_ = false;
                    if (ec)
                    {
                        close_locked(true, "write:" + ec.message());
                        return;
                    }
                    write_buffer_.clear();
                    if (!out_buffer_.empty())
                    {
                        start_write_locked();
                    }
                });
            }

            void start_read_locked()
            {
                if (stream_ == nullptr || closed_)
                {
                    return;
                }
                stream_->async_read_some(asio::buffer(read_buffer_), [this](const asio::error_code& ec, std::size_t bytes) {
                    if (ec || bytes == 0)
                    {
                        close_locked(true, ec ? ("read:" + ec.message()) : "eof");
                        return;
                    }
                    if (session_ != nullptr)
                    {
    #if NGHTTP2_VERSION_NUM >= 0x013c00
                        const nghttp2_ssize rv = nghttp2_session_mem_recv2(
                            session_, reinterpret_cast<const std::uint8_t*>(read_buffer_.data()), bytes);
    #else
                        const NgHttp2Size rv = nghttp2_session_mem_recv(
                            session_, reinterpret_cast<const std::uint8_t*>(read_buffer_.data()), bytes);
    #endif
                        if (rv < 0)
                        {
                            close_locked(true, "mem_recv_" + std::to_string(rv));
                            return;
                        }
                        flush_session_locked();
                    }
                    start_read_locked();
                });
            }

            void close_locked(bool failed, const std::string& reason = "connection")
            {
                if (closed_)
                {
                    return;
                }
                closed_ = true;
                if (failed)
                {
                    failed_.store(true);
                    int expected = 0;
                    if (first_error_.compare_exchange_strong(expected, -1))
                    {
                        failure_reason_ = reason;
                    }
                }
                if (stream_ != nullptr)
                {
                    asio::error_code ec;
                    stream_->lowest_layer().close(ec);
                }
                finish_done();
            }

            void finish_done()
            {
                if (done_set_ || !done_)
                {
                    return;
                }
                if (expect_gzip_ && gzip_seen_ < target_)
                {
                    failed_.store(true);
                    int expected = 0;
                    if (first_error_.compare_exchange_strong(expected, -2))
                    {
                    }
                }
                done_set_ = true;
                done_->set_value();
            }

            asio::io_context io_;
            asio::ssl::context context_;
            std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work_;
            std::thread thread_;
            std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> stream_;
            nghttp2_session* session_ = nullptr;
            std::array<char, 16384> read_buffer_{};
            std::string out_buffer_;
            std::string write_buffer_;
            bool writing_ = false;
            bool closed_ = false;
            bool done_set_ = false;
            std::atomic<bool> failed_{ false };
            std::atomic<int> first_error_{ 0 };
            std::uint16_t port_ = 0;
            std::size_t target_ = 0;
            std::size_t max_active_ = 1;
            std::size_t submitted_ = 0;
            std::size_t active_ = 0;
            std::size_t completed_ = 0;
            std::map<std::int32_t, std::uint64_t> starts_;
            LatencyRecorder* recorder_ = nullptr;
            std::shared_ptr<std::promise<void>> done_;
            bool expect_gzip_ = false;
            std::size_t gzip_seen_ = 0;
            bool request_compression_ = false;
            std::shared_ptr<const std::string> request_body_;
            bool validate_body_ = false;
            std::string expected_body_;
            std::map<std::int32_t, std::string> response_bodies_;
            std::map<std::int32_t, int> response_status_;
            std::map<std::int32_t, std::unique_ptr<BodyState>> body_states_;
            std::string failure_reason_;
        };
#endif

        struct WsServerHolder
        {
            std::weak_ptr<selenite::WsConnection> connection;
        };

        struct WsServerState
        {
            std::mutex mutex;
            std::vector<std::shared_ptr<selenite::WsConnection>> connections;
        };

        struct WsClientState : std::enable_shared_from_this<WsClientState>
        {
            std::shared_ptr<asio::io_context> io;
            std::shared_ptr<selenite::WsConnection> connection;
            std::size_t message_size = 0;
            std::size_t target = 0;
            std::size_t window = 16;
            std::string payload;
            std::size_t sent = 0;
            std::size_t received = 0;
            std::deque<std::uint64_t> sent_times;
            LatencyRecorder* recorder = nullptr;
            std::shared_ptr<std::promise<void>> done;
            bool finished = false;
            bool failed = false;
            std::string failure_reason;

            void start_work()
            {
                send_more();
            }

            void send_more()
            {
                while (!finished && sent < target && sent_times.size() < window)
                {
                    sent_times.push_back(steady_now_ns());
                    ++sent;
                    if (connection->send(payload, false) != selenite::WsSendResult::ok)
                    {
                        failed = true;
                        failure_reason = "send_failed";
                        finish();
                        return;
                    }
                }
            }

            void on_message(std::string message, bool binary)
            {
                if (finished)
                {
                    return;
                }
                if (binary || message.size() != message_size)
                {
                    failed = true;
                    failure_reason = "message_mismatch";
                    finish();
                    return;
                }
                if (!sent_times.empty())
                {
                    const std::uint64_t begin = sent_times.front();
                    sent_times.pop_front();
                    const std::uint64_t end = steady_now_ns();
                    if (recorder != nullptr)
                    {
                        recorder->add_ns(end > begin ? end - begin : 0);
                    }
                }
                ++received;
                if (received >= target)
                {
                    finish();
                    return;
                }
                send_more();
            }

            void finish()
            {
                if (finished)
                {
                    return;
                }
                finished = true;
                if (connection)
                {
                    connection->close();
                }
                if (done)
                {
                    done->set_value();
                }
            }
        };
    }

    ScenarioResult run_raw_tcp(const BenchOptions& options, std::size_t message_size, const std::string& name)
    {
        const std::size_t target = options.smoke ? (message_size > 1024 ? 100 : 500) : (message_size > 1024 ? 4000 : 50000);
        const std::size_t window = message_size > 1024 ? 4 : 16;
        auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
        auto server = std::make_shared<RawEchoServer>(runtime, message_size);
        std::uint16_t port = 0;
        std::string error_code;
        bool started = false;
        run_on_io(*runtime, [&]() { started = server->start(port, error_code); });
        if (!started)
        {
            server.reset();
            shutdown_bench_runtime(runtime);
            return skipped_result(name, "server start failed: " + error_code);
        }

        auto client = std::make_shared<RawClientConn>();
        client->runtime = runtime;
        client->message_size = message_size;
        client->target = target;
        client->window = window;
        client->payload.assign(message_size, 'x');
        client->done = std::make_shared<std::promise<void>>();
        auto future = client->done->get_future();
        LatencyRecorder recorder;
        recorder.reserve(target);
        client->recorder = &recorder;

        selenite::RuntimeIoShard* client_shard = runtime->io_pool.choose_shard();
        std::string connect_error;
        run_on_shard(*client_shard, [&]() {
            asio::ip::tcp::socket socket(client_shard->io);
            asio::error_code ec;
            socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
            if (ec)
            {
                connect_error = ec.message();
                return;
            }
            client->handle = make_tcp_handle(runtime, std::move(socket), *client_shard);
            client->handle->runtime = runtime;
        });
        if (client->handle == nullptr)
        {
            server.reset();
            shutdown_bench_runtime(runtime);
            return skipped_result(name, "connect failed: " + connect_error);
        }

        reset_allocations();
        WorkMark start = take_work_mark(runtime.get());
        run_on_shard(*client_shard, [&]() { client->start(); });
        const auto status = future.wait_for(std::chrono::seconds(60));
        WorkEnd finish = take_work_end(runtime.get());
        const std::size_t completed = client->received;

        run_on_shard(*client_shard, [&]() { client->close(); });
        run_on_io(*runtime, [&]() { server->stop(); });
        shutdown_bench_runtime(runtime);
        server.reset();
        client.reset();
        runtime.reset();

        ScenarioResult result;
        result.name = name;
        result.note = "message_bytes=" + std::to_string(message_size) + " window=" + std::to_string(window)
            + " workers=" + std::to_string(options.workers);
        if (status != std::future_status::ready)
        {
            result.note += " timeout";
        }
        finish_result(result, start, finish, static_cast<std::uint64_t>(completed), recorder.percentiles_us(), 0);
        return result;
    }

    ScenarioResult run_http1(const BenchOptions& options, int concurrency, const std::string& name)
    {
        const std::size_t target = options.smoke ? 800 : 20000;
        auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        auto server = make_bench_http_server(runtime, server_options, [](std::shared_ptr<selenite::HttpExchange> exchange) {
            static const selenite::HttpHeaderList headers{ { "content-type", "text/plain" } };
            exchange->send(200, headers, "ok");
        });
        std::string error_code;
        if (!server->start("127.0.0.1", 0, error_code))
        {
            server.reset();
            shutdown_bench_runtime(runtime);
            return skipped_result(name, "server start failed: " + error_code);
        }
        const std::uint16_t port = server->port();

        auto state = std::make_shared<Http1ClientState>();
        state->io = std::make_shared<asio::io_context>();
        state->recorder = new LatencyRecorder();
        state->recorder->reserve(target);
        state->target = target;
        state->done = std::make_shared<std::promise<void>>();
        auto future = state->done->get_future();
        const std::string request = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n";
        for (int index = 0; index < concurrency; ++index)
        {
            auto connection = std::make_shared<Http1ClientConn>(*state->io);
            connection->state = state.get();
            connection->request = request;
            asio::error_code ec;
            connection->socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
            if (!ec)
            {
                connection->socket.set_option(asio::ip::tcp::no_delay(true), ec);
            }
            if (ec)
            {
                delete state->recorder;
                state->recorder = nullptr;
                server->stop();
                shutdown_bench_runtime(runtime);
                return skipped_result(name, "connect failed: " + ec.message());
            }
            const std::size_t base = target / static_cast<std::size_t>(concurrency);
            const std::size_t extra = target % static_cast<std::size_t>(concurrency);
            connection->remaining = base + (static_cast<std::size_t>(index) < extra ? 1 : 0);
            state->connections.push_back(connection);
        }

        reset_allocations();
        WorkMark start = take_work_mark(runtime.get());
        for (auto& connection : state->connections)
        {
            connection->start();
        }
        std::thread client_thread([io = state->io]() { io->run(); });
        const auto status = future.wait_for(std::chrono::seconds(60));
        WorkEnd finish = take_work_end(runtime.get());
        const std::size_t completed = state->completed;
        const bool failed = state->failed;
        if (status != std::future_status::ready)
        {
            state->finish();
        }
        client_thread.join();

        ScenarioResult result;
        result.name = name;
        result.note = "concurrency=" + std::to_string(concurrency) + " workers=" + std::to_string(options.workers)
            + " server_workers=" + std::to_string(server->io_workers());
        if (failed)
        {
            result.note += " failed";
        }
        if (status != std::future_status::ready)
        {
            result.note += " timeout";
        }
        finish_result(
            result, start, finish, static_cast<std::uint64_t>(completed), state->recorder->percentiles_us(), 0);
        delete state->recorder;
        state->recorder = nullptr;
        state.reset();
        server->stop();
        shutdown_bench_runtime(runtime);
        server.reset();
        runtime.reset();
        return result;
    }

    namespace
    {
        ScenarioResult run_http1_scenario(
            const BenchOptions& options, const std::string& name, int concurrency, std::size_t target,
            selenite::HttpServerOptions server_options, selenite::HttpServer::Handler handler, const std::string& request,
            bool require_ok, bool require_gzip, const std::string& detail)
        {
            auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
            auto server = make_bench_http_server(runtime, std::move(server_options), std::move(handler));
            std::string error_code;
            if (!server->start("127.0.0.1", 0, error_code))
            {
                server.reset();
                shutdown_bench_runtime(runtime);
                return skipped_result(name, "server start failed: " + error_code);
            }
            const std::uint16_t port = server->port();

            auto state = std::make_shared<Http1ClientState>();
            state->io = std::make_shared<asio::io_context>();
            state->recorder = new LatencyRecorder();
            state->recorder->reserve(target);
            state->target = target;
            state->require_ok = require_ok;
            state->require_gzip = require_gzip;
            state->done = std::make_shared<std::promise<void>>();
            auto future = state->done->get_future();
            for (int index = 0; index < concurrency; ++index)
            {
                auto connection = std::make_shared<Http1ClientConn>(*state->io);
                connection->state = state.get();
                connection->request = request;
                asio::error_code ec;
                connection->socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
                if (!ec)
                {
                    connection->socket.set_option(asio::ip::tcp::no_delay(true), ec);
                }
                if (ec)
                {
                    delete state->recorder;
                    state->recorder = nullptr;
                    server->stop();
                    shutdown_bench_runtime(runtime);
                    return skipped_result(name, "connect failed: " + ec.message());
                }
                const std::size_t base = target / static_cast<std::size_t>(concurrency);
                const std::size_t extra = target % static_cast<std::size_t>(concurrency);
                connection->remaining = base + (static_cast<std::size_t>(index) < extra ? 1 : 0);
                state->connections.push_back(connection);
            }

            reset_allocations();
            WorkMark start = take_work_mark(runtime.get());
            for (auto& connection : state->connections)
            {
                connection->start();
            }
            std::thread client_thread([io = state->io]() { io->run(); });
            const auto status = future.wait_for(std::chrono::seconds(90));
            WorkEnd finish = take_work_end(runtime.get());
            const std::size_t completed = state->completed;
            const bool failed = state->failed;
            if (status != std::future_status::ready)
            {
                state->finish();
            }
            client_thread.join();

            ScenarioResult result;
            result.name = name;
            result.note = "concurrency=" + std::to_string(concurrency) + " " + detail + " workers="
                + std::to_string(options.workers) + " server_workers=" + std::to_string(server->io_workers());
            if (failed)
            {
                result.note += " failed";
                if (!state->failure_reason.empty())
                {
                    result.note += "(" + state->failure_reason + ")";
                }
            }
            if (status != std::future_status::ready)
            {
                result.note += " timeout";
            }
            finish_result(
                result, start, finish, static_cast<std::uint64_t>(completed), state->recorder->percentiles_us(), 0);
            delete state->recorder;
            state->recorder = nullptr;
            state.reset();
            server->stop();
            shutdown_bench_runtime(runtime);
            server.reset();
            runtime.reset();
            return result;
        }
    }

    ScenarioResult run_http1_large_response(const BenchOptions& options)
    {
        const std::size_t target = options.smoke ? 40 : 2000;
        const std::size_t body_size = 128 * 1024;
        const std::string body = make_compressible_body(body_size);
        const int concurrency = options.connections;
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        auto handler = [body](std::shared_ptr<selenite::HttpExchange> exchange) {
            static const selenite::HttpHeaderList headers{ { "content-type", "text/plain" } };
            exchange->send(200, headers, body);
        };
        const std::string request = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n";
        return run_http1_scenario(
            options, "http1_large_response", concurrency, target, std::move(server_options), std::move(handler), request,
            true, false, "body_bytes=" + std::to_string(body_size));
    }

    ScenarioResult run_http1_gzip_response(const BenchOptions& options)
    {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
        const std::size_t target = options.smoke ? 40 : 2000;
        const std::size_t body_size = options.body_size > 0 ? options.body_size : 128 * 1024;
        const std::string body = make_json_request_body(body_size);
        const int concurrency = options.connections_set ? options.connections : 16;
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        server_options.compression = true;
        if (options.has_offload_min)
        {
            server_options.cpu_compress_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_decode_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_stream_offload_min_bytes = options.offload_min_bytes;
        }
        auto handler = [body](std::shared_ptr<selenite::HttpExchange> exchange) {
            static const selenite::HttpHeaderList headers{ { "content-type", "text/plain" } };
            exchange->send(200, headers, body);
        };
        const std::string request =
            "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\nAccept-Encoding: gzip\r\n\r\n";
        return run_http1_scenario(
            options, "http1_gzip_response", concurrency, target, std::move(server_options), std::move(handler), request,
            true, true, "body_bytes=" + std::to_string(body_size));
#else
        (void)options;
        return skipped_result("http1_gzip_response", "built without zlib");
#endif
    }

    ScenarioResult run_http1_large_request(const BenchOptions& options)
    {
        const std::size_t target = options.smoke ? 40 : 2000;
        const std::size_t body_size = 256 * 1024;
        const std::string body = make_compressible_body(body_size);
        const int concurrency = options.connections;
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        server_options.max_body_bytes = body_size + 1024;
        const std::size_t expected_body_size = body.size();
        auto handler = [expected_body_size](std::shared_ptr<selenite::HttpExchange> exchange) {
            static const selenite::HttpHeaderList headers{ { "content-type", "text/plain" } };
            const bool ok = exchange->request().body.size() == expected_body_size
                && exchange->request().content_encoding.empty();
            exchange->send(ok ? 200 : 400, headers, ok ? "ok" : "bad");
        };
        std::string request = "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n"
            "Content-Type: text/plain\r\nContent-Length: "
            + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return run_http1_scenario(
            options, "http1_large_request", concurrency, target, std::move(server_options), std::move(handler), request,
            true, false, "body_bytes=" + std::to_string(body_size));
    }

    ScenarioResult run_http1_gzip_request(const BenchOptions& options)
    {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
        const std::size_t target = options.smoke ? 40 : 2000;
        const std::size_t body_size = options.body_size > 0 ? options.body_size : 256 * 1024;
        const std::string body = make_json_request_body(body_size);
        std::string compressed;
        if (!gzip_compress_payload(body, compressed))
        {
            return skipped_result("http1_gzip_request", "gzip preparation failed");
        }
        const int concurrency = options.connections_set ? options.connections : 16;
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        server_options.max_body_bytes = body_size + 1024;
        if (options.has_offload_min)
        {
            server_options.cpu_compress_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_decode_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_stream_offload_min_bytes = options.offload_min_bytes;
        }
        const std::size_t expected_body_size = body.size();
        auto handler = [expected_body_size](std::shared_ptr<selenite::HttpExchange> exchange) {
            static const selenite::HttpHeaderList headers{ { "content-type", "text/plain" } };
            const bool ok = exchange->request().body.size() == expected_body_size
                && exchange->request().content_encoding == "gzip";
            exchange->send(ok ? 200 : 400, headers, ok ? "ok" : "bad");
        };
        std::string request = "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n"
            "Content-Type: text/plain\r\nContent-Encoding: gzip\r\nContent-Length: "
            + std::to_string(compressed.size()) + "\r\n\r\n";
        request += compressed;
        return run_http1_scenario(
            options, "http1_gzip_request", concurrency, target, std::move(server_options), std::move(handler), request,
            true, false,
            "decoded_bytes=" + std::to_string(body_size) + " compressed_bytes=" + std::to_string(compressed.size()));
#else
        (void)options;
        return skipped_result("http1_gzip_request", "built without zlib");
#endif
    }

    ScenarioResult run_websocket(const BenchOptions& options)
    {
        const std::size_t total_target = options.smoke ? 500 : 20000;
        const std::size_t message_size = 64;
        const std::size_t window = 16;
        const std::size_t connection_count = static_cast<std::size_t>(options.connections > 0 ? options.connections : 1);
        auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        auto ws_server_state = std::make_shared<WsServerState>();
        auto server = make_bench_http_server(runtime, server_options, [ws_server_state](std::shared_ptr<selenite::HttpExchange> exchange) {
            const bool started = exchange->upgrade_websocket(
                std::string(), selenite::HttpHeaderList(),
                [ws_server_state](std::shared_ptr<selenite::WsTransport> stream, std::string initial_data) {
                    auto holder = std::make_shared<WsServerHolder>();
                    selenite::WsCallbacks callbacks;
                    callbacks.on_message = [holder](std::string message, bool binary) {
                        if (auto connection = holder->connection.lock())
                        {
                            connection->send(std::move(message), binary);
                        }
                    };
                    callbacks.on_error = [](const std::string&, const std::string&) {};
                    callbacks.on_close = []() {};
                    selenite::WsConnectionOptions connection_options;
                    connection_options.max_message = 0;
                    connection_options.send_queue_capacity = 1024;
                    auto connection = std::make_shared<selenite::WsConnection>(
                        std::move(stream), false, std::move(connection_options), std::move(callbacks));
                    holder->connection = connection;
                    {
                        std::lock_guard<std::mutex> lock(ws_server_state->mutex);
                        ws_server_state->connections.push_back(connection);
                    }
                    connection->start(std::string(), std::move(initial_data));
                });
            if (!started)
            {
                exchange->send(400, selenite::HttpHeaderList(), "upgrade failed");
            }
        });
        std::string error_code;
        if (!server->start("127.0.0.1", 0, error_code))
        {
            server.reset();
            shutdown_bench_runtime(runtime);
            return skipped_result("ws_echo", "server start failed: " + error_code);
        }
        const std::uint16_t port = server->port();
        std::vector<std::shared_ptr<WsClientState>> states;
        std::vector<std::unique_ptr<LatencyRecorder>> recorders;
        std::vector<std::shared_ptr<std::promise<void>>> dones;
        std::vector<std::future<void>> futures;
        states.reserve(connection_count);
        recorders.reserve(connection_count);
        dones.reserve(connection_count);
        futures.reserve(connection_count);
        const std::size_t base_target = total_target / connection_count;
        const std::size_t extra_target = total_target % connection_count;
        std::string setup_error;
        for (std::size_t index = 0; index < connection_count; ++index)
        {
            const std::size_t target = base_target + (index < extra_target ? 1 : 0);
            auto state = std::make_shared<WsClientState>();
            state->io = std::make_shared<asio::io_context>();
            state->message_size = message_size;
            state->target = target;
            state->window = window;
            state->payload.assign(message_size, 'w');
            auto recorder = std::make_unique<LatencyRecorder>();
            recorder->reserve(target);
            state->recorder = recorder.get();
            auto done = std::make_shared<std::promise<void>>();
            state->done = done;

            asio::ip::tcp::socket socket(*state->io);
            asio::error_code ec;
            socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
            if (ec)
            {
                setup_error = "connect failed: " + ec.message();
                break;
            }
            asio::ip::tcp::no_delay option(true);
            socket.set_option(option, ec);
            std::string handshake;
            handshake += "GET / HTTP/1.1\r\n";
            handshake += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
            handshake += "Upgrade: websocket\r\n";
            handshake += "Connection: Upgrade\r\n";
            handshake += "Sec-WebSocket-Key: MDEyMzQ1Njc4OWFiY2RlZg==\r\n";
            handshake += "Sec-WebSocket-Version: 13\r\n\r\n";
            asio::write(socket, asio::buffer(handshake), ec);
            std::string response;
            if (!ec)
            {
                asio::read_until(socket, asio::dynamic_buffer(response), "\r\n\r\n", ec);
            }
            const std::size_t header_end = response.find("\r\n\r\n");
            if (ec || header_end == std::string::npos || response.rfind("HTTP/1.1 101", 0) != 0)
            {
                setup_error = "upgrade handshake failed";
                break;
            }
            const std::string initial_data = response.substr(header_end + 4);
            auto stream = make_socket_stream(std::move(socket), true);
            selenite::WsCallbacks callbacks;
            std::weak_ptr<WsClientState> weak_state = state;
            callbacks.on_message = [weak_state](std::string message, bool binary) {
                if (auto locked = weak_state.lock())
                {
                    locked->on_message(std::move(message), binary);
                }
            };
            callbacks.on_error = [weak_state](const std::string& code, const std::string& message) {
                if (auto locked = weak_state.lock())
                {
                    locked->failed = true;
                    locked->failure_reason = "error:" + code + ":" + message;
                    locked->finish();
                }
            };
            callbacks.on_close = [weak_state]() {
                if (auto locked = weak_state.lock())
                {
                    if (!locked->finished && locked->received < locked->target)
                    {
                        locked->failed = true;
                        locked->failure_reason = "closed_early";
                        locked->finish();
                    }
                }
            };
            state->connection = std::make_shared<selenite::WsConnection>(
                std::move(stream), true, 0, 1024, std::move(callbacks));
            state->connection->start(std::string(), initial_data);
            futures.push_back(done->get_future());
            states.push_back(std::move(state));
            recorders.push_back(std::move(recorder));
            dones.push_back(std::move(done));
        }
        if (states.size() != connection_count)
        {
            for (auto& state : states)
            {
                state->connection.reset();
            }
            states.clear();
            recorders.clear();
            dones.clear();
            futures.clear();
            server->stop();
            shutdown_bench_runtime(runtime);
            server.reset();
            runtime.reset();
            return skipped_result("ws_echo", setup_error.empty() ? "setup failed" : setup_error);
        }

        reset_allocations();
        WorkMark start = take_work_mark(runtime.get());
        for (auto& state : states)
        {
            state->start_work();
        }
        std::vector<std::thread> client_threads;
        client_threads.reserve(states.size());
        for (auto& state : states)
        {
            client_threads.emplace_back([io = state->io]() { io->run(); });
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        bool timed_out = false;
        for (std::future<void>& future : futures)
        {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0 || future.wait_for(remaining) != std::future_status::ready)
            {
                timed_out = true;
                break;
            }
        }
        WorkEnd finish = take_work_end(runtime.get());
        for (auto& state : states)
        {
            state->io->stop();
        }
        for (std::thread& thread : client_threads)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }

        std::size_t completed = 0;
        bool failed = false;
        std::string failure_reason;
        LatencyRecorder combined;
        combined.reserve(total_target);
        for (std::size_t index = 0; index < states.size(); ++index)
        {
            completed += states[index]->received;
            if (!failed && states[index]->failed)
            {
                failed = true;
                failure_reason = states[index]->failure_reason;
            }
            combined.samples_ns.insert(
                combined.samples_ns.end(), recorders[index]->samples_ns.begin(), recorders[index]->samples_ns.end());
        }

        ScenarioResult result;
        result.name = "ws_echo";
        result.note = "connections=" + std::to_string(connection_count) + " message_bytes=" + std::to_string(message_size)
            + " window=" + std::to_string(window) + " workers=" + std::to_string(options.workers)
            + " server_workers=" + std::to_string(server->io_workers());
        if (failed)
        {
            result.note += " failed";
            if (!failure_reason.empty())
            {
                result.note += "(" + failure_reason + ")";
            }
        }
        if (timed_out)
        {
            result.note += " timeout";
        }
        finish_result(result, start, finish, static_cast<std::uint64_t>(completed), combined.percentiles_us(), 0);
        for (auto& state : states)
        {
            state->connection.reset();
        }
        states.clear();
        recorders.clear();
        dones.clear();
        futures.clear();
        run_on_io(*runtime, [&]() {
            std::lock_guard<std::mutex> lock(ws_server_state->mutex);
            for (auto& connection : ws_server_state->connections)
            {
                connection->close();
            }
        });
        run_on_io(*runtime, []() {});
        server->stop();
        shutdown_bench_runtime(runtime);
        {
            std::lock_guard<std::mutex> lock(ws_server_state->mutex);
            ws_server_state->connections.clear();
        }
        server.reset();
        runtime.reset();
        return result;
    }
    ScenarioResult run_http_stream_impl(const BenchOptions& options, const std::string& name, bool gzip)
    {
        const std::size_t stream_count = options.smoke ? 4 : 16;
        const std::size_t chunks_per_stream = options.smoke ? 32 : 64;
        const std::size_t chunk_size = options.body_size > 0 ? options.body_size : 64 * 1024;
        const std::size_t expected_bytes = chunks_per_stream * chunk_size;
        auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
        selenite::HttpServerOptions server_options;
        server_options.has_tls = false;
        server_options.http2 = false;
        server_options.compression = gzip;
        server_options.write_high_water = 1024 * 1024;
        if (options.has_offload_min)
        {
            server_options.cpu_compress_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_decode_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_stream_offload_min_bytes = options.offload_min_bytes;
        }
        auto chunk = std::make_shared<std::string>();
        if (gzip)
        {
            chunk->resize(chunk_size);
            std::uint32_t x = 123456789u;
            for (std::size_t index = 0; index < chunk_size; ++index)
            {
                x = 1664525u * x + 1013904223u;
                (*chunk)[index] = static_cast<char>((x / 65536u) % 256u);
            }
        }
        else
        {
            chunk->assign(chunk_size, 's');
        }
        std::shared_ptr<const std::string> shared_chunk = chunk;
        auto server_state = std::make_shared<StreamServerState>();
        server_state->start();
        auto server = make_bench_http_server(runtime, server_options,
            [server_state, chunks_per_stream, gzip, shared_chunk](std::shared_ptr<selenite::HttpExchange> exchange) {
                if (exchange->request().path != "/stream")
                {
                    exchange->send(404, selenite::HttpHeaderList(), "not found");
                    return;
                }
                auto job = std::make_shared<StreamJob>();
                job->exchange = exchange;
                job->state = server_state.get();
                job->chunk = shared_chunk;
                job->chunk_count = chunks_per_stream;
                job->noisy = gzip;
                std::weak_ptr<StreamJob> weak_job = job;
                exchange->set_close_callback([weak_job]() {
                    if (auto locked = weak_job.lock())
                    {
                        if (locked->state != nullptr)
                        {
                            {
                                std::lock_guard<std::mutex> lock(locked->state->mutex);
                                locked->closed = true;
                                locked->waiting = false;
                            }
                            locked->state->cv.notify_all();
                        }
                    }
                });
                server_state->add(job);
            });
        std::string error_code;
        if (!server->start("127.0.0.1", 0, error_code))
        {
            server_state->stop();
            server.reset();
            shutdown_bench_runtime(runtime);
            return skipped_result(name, "server start failed: " + error_code);
        }
        const std::uint16_t port = server->port();

        auto state = std::make_shared<StreamClientState>();
        state->io = std::make_shared<asio::io_context>();
        state->recorder = new LatencyRecorder();
        state->recorder->reserve(stream_count);
        state->target = stream_count;
        state->expected_bytes_per_stream = gzip ? 0 : expected_bytes;
        state->done = std::make_shared<std::promise<void>>();
        auto future = state->done->get_future();
        const std::string request = gzip
            ? "GET /stream HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nAccept-Encoding: gzip\r\n\r\n"
            : "GET /stream HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        for (std::size_t index = 0; index < stream_count; ++index)
        {
            auto connection = std::make_shared<StreamClientConn>(*state->io);
            connection->state = state.get();
            connection->request = request;
            asio::error_code ec;
            connection->socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
            if (!ec)
            {
                connection->socket.set_option(asio::ip::tcp::no_delay(true), ec);
            }
            if (ec)
            {
                delete state->recorder;
                state->recorder = nullptr;
                server_state->stop();
                server->stop();
                shutdown_bench_runtime(runtime);
                return skipped_result(name, "connect failed: " + ec.message());
            }
            state->connections.push_back(connection);
        }

        reset_allocations();
        WorkMark start = take_work_mark(runtime.get());
        for (auto& connection : state->connections)
        {
            connection->start();
        }
        std::thread client_thread([io = state->io]() { io->run(); });
        const auto status = future.wait_for(std::chrono::seconds(120));
        WorkEnd finish = take_work_end(runtime.get());
        const std::size_t completed = state->completed;
        const std::size_t bytes_received = state->bytes_received;
        const bool failed = state->failed;
        if (status != std::future_status::ready)
        {
            state->finish();
        }
        client_thread.join();

        server_state->stop();

        const selenite::RuntimeStats runtime_stats = runtime->stats();
        ScenarioResult result;
        result.name = name;
        result.note = "streams=" + std::to_string(stream_count) + " chunks=" + std::to_string(chunks_per_stream)
            + " chunk_bytes=" + std::to_string(chunk_size) + " stream_bytes=" + std::to_string(expected_bytes)
            + " total_bytes=" + std::to_string(expected_bytes * stream_count) + " latency=stream_completion"
            + " writer_threads=1 workers=" + std::to_string(options.workers)
            + " server_workers=" + std::to_string(server->io_workers()) + " drains=" + std::to_string(server_state->drains.load())
            + " backpressure=" + std::to_string(server_state->waits.load())
            + " cpu_submissions=" + std::to_string(runtime_stats.cpu_pool_submissions)
            + " cpu_inline=" + std::to_string(runtime_stats.cpu_inline_fallbacks);
        if (gzip)
        {
            result.note += " gzip=1 payload=incompressible source_bytes="
                + std::to_string(expected_bytes * stream_count) + " encoded_bytes=" + std::to_string(bytes_received);
        }
        else
        {
            result.note += " received_bytes=" + std::to_string(bytes_received);
        }
        if (failed)
        {
            result.note += " failed";
        }
        if (status != std::future_status::ready)
        {
            result.note += " timeout";
        }
        finish_result(
            result, start, finish, static_cast<std::uint64_t>(completed), state->recorder->percentiles_us(), 0);
        delete state->recorder;
        state->recorder = nullptr;
        state.reset();
        server_state.reset();
        server->stop();
        shutdown_bench_runtime(runtime);
        server.reset();
        runtime.reset();
        return result;
    }

    ScenarioResult run_http_stream(const BenchOptions& options)
    {
        return run_http_stream_impl(options, "http_stream", false);
    }

    ScenarioResult run_http_stream_compression(const BenchOptions& options)
    {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
        return run_http_stream_impl(options, "http_stream_gzip", true);
#else
        (void)options;
        return skipped_result("http_stream_gzip", "built without zlib");
#endif
    }

    namespace
    {
        enum class Http2BenchMode
        {
            plain,
            gzip_response,
            gzip_request
        };

        ScenarioResult run_http2_impl(const BenchOptions& options, const std::string& name, Http2BenchMode mode)
        {
#if defined(SELENITE_ENABLE_TLS) && SELENITE_ENABLE_TLS && defined(SELENITE_ENABLE_HTTP2) && SELENITE_ENABLE_HTTP2
            std::string cert_pem;
            std::string key_pem;
            if (!read_text_file(options.cert_path, cert_pem) || !read_text_file(options.key_path, key_pem))
            {
                return skipped_result(name, "missing tls cert or key");
            }
            const bool compression = mode != Http2BenchMode::plain;
            const bool request_compression = mode == Http2BenchMode::gzip_request;
            const std::size_t total = compression ? (options.smoke ? 40 : 1000) : (options.smoke ? 400 : 10000);
            const std::size_t max_active = options.smoke ? 8 : 16;
            const std::size_t connection_count = static_cast<std::size_t>(options.connections > 0 ? options.connections : 1);
            const std::size_t body_size = options.body_size > 0
                ? options.body_size
                : (request_compression ? 262144 : 128 * 1024);
            const std::string response_body = mode == Http2BenchMode::gzip_response ? make_json_request_body(body_size) : (request_compression ? std::string() : std::string("ok"));
            std::shared_ptr<const std::string> compressed_request;
            std::string request_expected_response;
            std::string request_body;
            if (request_compression)
            {
                request_body = make_json_request_body(body_size);
                std::string compressed;
                if (!gzip_compress_payload(request_body, compressed))
                {
                    return skipped_result(name, "gzip preparation failed");
                }
                compressed_request = std::make_shared<const std::string>(std::move(compressed));
                request_expected_response = "ok:" + std::to_string(request_body.size()) + ":" + hex_hash(fnv1a_hash(request_body));
            }
            auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
            selenite::HttpServerOptions server_options;
            server_options.has_tls = true;
            server_options.http2 = true;
            server_options.max_concurrent_streams = 4096;
            server_options.cert_pem = cert_pem;
            server_options.key_pem = key_pem;
            server_options.compression = mode == Http2BenchMode::gzip_response;
        if (options.has_offload_min)
        {
            server_options.cpu_compress_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_decode_offload_min_bytes = options.offload_min_bytes;
            server_options.cpu_stream_offload_min_bytes = options.offload_min_bytes;
        }
            const std::size_t expected_body_size = request_body.size();
            const std::string expected_request_response = request_expected_response;
            auto server = make_bench_http_server(runtime, server_options,
                [response_body, request_compression, expected_body_size, expected_request_response](
                    std::shared_ptr<selenite::HttpExchange> exchange) {
                    static const selenite::HttpHeaderList headers{ { "content-type", "text/plain" } };
                    if (!request_compression)
                    {
                        exchange->send(200, headers, response_body);
                        return;
                    }
                    const selenite::HttpRequest& request = exchange->request();
                    if (request.content_encoding != "gzip")
                    {
                        exchange->send(400, headers, "bad_encoding:" + request.content_encoding);
                        return;
                    }
                    if (request.body.size() != expected_body_size)
                    {
                        exchange->send(400, headers, "bad_size:" + std::to_string(request.body.size()));
                        return;
                    }
                    const std::string actual = "ok:" + std::to_string(request.body.size()) + ":" + hex_hash(fnv1a_hash(request.body));
                    if (actual != expected_request_response)
                    {
                        exchange->send(400, headers, "bad_hash");
                        return;
                    }
                    exchange->send(200, headers, expected_request_response);
                });
            std::string error_code;
            if (!server->start("127.0.0.1", 0, error_code))
            {
                server.reset();
                shutdown_bench_runtime(runtime);
                return skipped_result(name, "server start failed: " + error_code);
            }
            const std::uint16_t port = server->port();
            bool connected = false;
            bool failed = false;
            int first_error = 0;
            bool timed_out = false;
            std::size_t completed = 0;
            ScenarioResult result;
            result.name = name;
        {
            std::vector<std::unique_ptr<H2BenchClient>> clients;
            std::vector<std::unique_ptr<LatencyRecorder>> recorders;
            std::vector<std::shared_ptr<std::promise<void>>> dones;
            std::vector<std::future<void>> futures;
            std::vector<std::size_t> targets;
            clients.reserve(connection_count);
            recorders.reserve(connection_count);
            dones.reserve(connection_count);
            futures.reserve(connection_count);
            targets.reserve(connection_count);
            const std::size_t base_target = total / connection_count;
            const std::size_t extra_target = total % connection_count;
            connected = true;
            for (std::size_t index = 0; index < connection_count; ++index)
            {
                const std::size_t target = base_target + (index < extra_target ? 1 : 0);
                auto client = std::make_unique<H2BenchClient>();
                if (!client->connect(port))
                {
                    connected = false;
                    break;
                }
                auto recorder = std::make_unique<LatencyRecorder>();
                recorder->reserve(target);
                auto done = std::make_shared<std::promise<void>>();
                futures.push_back(done->get_future());
                targets.push_back(target);
                if (request_compression)
                {
                    client->configure_request_compression(compressed_request, request_expected_response);
                }
                else if (mode == Http2BenchMode::plain)
                {
                    client->configure_expected_body("ok");
                }
                clients.push_back(std::move(client));
                recorders.push_back(std::move(recorder));
                dones.push_back(std::move(done));
            }
            if (connected)
            {
                reset_allocations();
                WorkMark start = take_work_mark(runtime.get());
                for (std::size_t index = 0; index < clients.size(); ++index)
                {
                    clients[index]->start(
                        targets[index], max_active, recorders[index].get(), dones[index], mode == Http2BenchMode::gzip_response);
                }
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
                for (std::future<void>& future : futures)
                {
                    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now());
                    if (remaining.count() <= 0 || future.wait_for(remaining) != std::future_status::ready)
                    {
                        timed_out = true;
                        break;
                    }
                }
                WorkEnd finish = take_work_end(runtime.get());
                LatencyRecorder combined;
                combined.reserve(total);
                for (const auto& recorder : recorders)
                {
                    combined.samples_ns.insert(combined.samples_ns.end(), recorder->samples_ns.begin(), recorder->samples_ns.end());
                }
                completed = combined.samples_ns.size();
                std::string failure_detail;
                for (const auto& client : clients)
                {
                    if (!failed && client->failed())
                    {
                        failed = true;
                        first_error = client->first_error();
                        failure_detail = client->failure_reason();
                    }
                }
                result.note = "connections=" + std::to_string(connection_count)
                    + " streams_per_connection=" + std::to_string(max_active)
                    + " max_concurrent_streams=4096";
                if (mode == Http2BenchMode::gzip_response)
                {
                    result.note += " body_bytes=" + std::to_string(body_size);
                }
                else if (request_compression)
                {
                    result.note += " request_body_bytes=" + std::to_string(body_size)
                        + " compressed_bytes=" + std::to_string(compressed_request ? compressed_request->size() : 0);
                }
                result.note += " workers=" + std::to_string(options.workers)
                    + " server_workers=" + std::to_string(server->io_workers());
                if (failed)
                {
                    result.note += " failed(" + std::to_string(first_error);
                    if (!failure_detail.empty())
                    {
                        result.note += ":" + failure_detail;
                    }
                    result.note += ")";
                }
                if (timed_out)
                {
                    result.note += " timeout";
                }
                finish_result(
                    result, start, finish, static_cast<std::uint64_t>(completed), combined.percentiles_us(), 0);
            }
        }
        server->stop();
        shutdown_bench_runtime(runtime);
        server.reset();
        runtime.reset();
        if (!connected)
        {
            return skipped_result(name, "h2 client connect failed");
        }
        return result;
#else
        (void)options;
        (void)mode;
        return skipped_result(name, "built without TLS or HTTP/2");
#endif
        }
    }

    ScenarioResult run_http2(const BenchOptions& options)
    {
        return run_http2_impl(options, "http2_tls", Http2BenchMode::plain);
    }

    ScenarioResult run_http2_compression(const BenchOptions& options)
    {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
        return run_http2_impl(options, "http2_gzip_response", Http2BenchMode::gzip_response);
#else
        (void)options;
        return skipped_result("http2_gzip_response", "built without zlib");
#endif
    }

    ScenarioResult run_http2_request_compression(const BenchOptions& options)
    {
#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
        return run_http2_impl(options, "http2_gzip_request", Http2BenchMode::gzip_request);
#else
        (void)options;
        return skipped_result("http2_gzip_request", "built without zlib");
#endif
    }
}
