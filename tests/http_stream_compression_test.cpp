#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"

#include <asio.hpp>

#if defined(SELENITE_ENABLE_ZLIB) && SELENITE_ENABLE_ZLIB
    #define SELENITE_TEST_HAS_ZLIB 1
    #include <zlib.h>
#else
    #define SELENITE_TEST_HAS_ZLIB 0
#endif

#if defined(SELENITE_ENABLE_BROTLI) && SELENITE_ENABLE_BROTLI
    #define SELENITE_TEST_HAS_BROTLI 1
    #include <brotli/decode.h>
#else
    #define SELENITE_TEST_HAS_BROTLI 0
#endif

#if defined(SELENITE_ENABLE_ZSTD) && SELENITE_ENABLE_ZSTD
    #define SELENITE_TEST_HAS_ZSTD 1
    #include <zstd.h>
#else
    #define SELENITE_TEST_HAS_ZSTD 0
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
    int failures = 0;

    void check(bool condition, const char* message)
    {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++failures;
        }
    }

    std::string make_noise_chunks(std::size_t count, std::size_t chunk_size, std::uint32_t seed, std::vector<std::string>& chunks)
    {
        std::uint32_t x = seed;
        std::string all;
        for (std::size_t c = 0; c < count; ++c)
        {
            std::string chunk;
            chunk.resize(chunk_size);
            for (std::size_t i = 0; i < chunk_size; ++i)
            {
                x = 1664525u * x + 1013904223u;
                const unsigned char byte = static_cast<unsigned char>((x / 65536u) % 256u);
                chunk[i] = static_cast<char>(byte);
            }
            all += chunk;
            chunks.push_back(std::move(chunk));
        }
        return all;
    }

    std::string make_pattern_chunk(std::size_t size, char seed)
    {
        std::string chunk;
        chunk.resize(size);
        for (std::size_t i = 0; i < size; ++i)
        {
            chunk[i] = static_cast<char>('a' + ((static_cast<int>(seed) + static_cast<int>(i % 26)) % 26));
        }
        return chunk;
    }

    void fill_buffer(asio::ip::tcp::socket& socket, std::string& buffer, std::size_t need, asio::error_code& ec)
    {
        while (buffer.size() < need && !ec)
        {
            char temp[4096];
            const std::size_t got = socket.read_some(asio::buffer(temp, sizeof(temp)), ec);
            if (ec || got == 0)
            {
                break;
            }
            buffer.append(temp, got);
        }
    }

    bool read_line(asio::ip::tcp::socket& socket, std::string& buffer, std::string& line, asio::error_code& ec)
    {
        while (!ec)
        {
            const std::size_t pos = buffer.find("\r\n");
            if (pos != std::string::npos)
            {
                line = buffer.substr(0, pos);
                buffer.erase(0, pos + 2);
                return true;
            }
            fill_buffer(socket, buffer, buffer.size() + 1, ec);
        }
        return false;
    }

    struct RawResponse
    {
        int status = 0;
        std::string headers;
        std::string encoded_body;
        bool ok = false;
    };

    RawResponse read_streaming_response(asio::ip::tcp::socket& socket)
    {
        RawResponse response;
        asio::error_code ec;
        std::string buffer;
        std::string status_line;
        if (!read_line(socket, buffer, status_line, ec))
        {
            return response;
        }
        response.status = std::atoi(status_line.c_str() + 8);
        std::string line;
        while (read_line(socket, buffer, line, ec))
        {
            if (line.empty())
            {
                break;
            }
            response.headers += line;
            response.headers += "\r\n";
        }
        if (ec)
        {
            return response;
        }
        std::string lower = response.headers;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        const std::size_t content_length_pos = lower.find("content-length:");
        if (content_length_pos != std::string::npos)
        {
            std::size_t value_start = content_length_pos + std::strlen("content-length:");
            while (value_start < lower.size() && lower[value_start] == ' ')
            {
                ++value_start;
            }
            const std::size_t value_end = lower.find("\r\n", value_start);
            const unsigned long size = std::strtoul(lower.substr(value_start, value_end - value_start).c_str(), nullptr, 10);
            fill_buffer(socket, buffer, size, ec);
            if (ec || buffer.size() < size)
            {
                return response;
            }
            response.encoded_body.assign(buffer.data(), size);
            response.ok = true;
            return response;
        }
        if (lower.find("transfer-encoding: chunked") != std::string::npos)
        {
            for (;;)
            {
                std::string size_line;
                if (!read_line(socket, buffer, size_line, ec))
                {
                    return response;
                }
                char* end = nullptr;
                const unsigned long size = std::strtoul(size_line.c_str(), &end, 16);
                if (size == 0)
                {
                    while (read_line(socket, buffer, line, ec))
                    {
                        if (line.empty())
                        {
                            break;
                        }
                    }
                    response.ok = !ec;
                    return response;
                }
                fill_buffer(socket, buffer, size + 2, ec);
                if (ec || buffer.size() < size + 2)
                {
                    return response;
                }
                response.encoded_body.append(buffer.data(), size);
                buffer.erase(0, size + 2);
            }
        }
        response.ok = false;
        return response;
    }

#if SELENITE_TEST_HAS_ZLIB
    bool gunzip(const std::string& input, std::string& output)
    {
        output.clear();
        z_stream stream{};
        if (inflateInit2(&stream, 15 + 16) != Z_OK)
        {
            return false;
        }
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
        stream.avail_in = static_cast<uInt>(input.size());
        char buffer[16384];
        for (;;)
        {
            stream.next_out = reinterpret_cast<Bytef*>(buffer);
            stream.avail_out = sizeof(buffer);
            const int rc = inflate(&stream, Z_NO_FLUSH);
            const std::size_t produced = sizeof(buffer) - stream.avail_out;
            if (produced > 0)
            {
                output.append(buffer, produced);
            }
            if (rc == Z_STREAM_END)
            {
                inflateEnd(&stream);
                return true;
            }
            if (rc != Z_OK)
            {
                inflateEnd(&stream);
                return false;
            }
        }
    }
#endif

#if SELENITE_TEST_HAS_BROTLI
    bool unbrotli(const std::string& input, std::string& output)
    {
        output.clear();
        BrotliDecoderState* state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
        if (state == nullptr)
        {
            return false;
        }
        const uint8_t* next_in = reinterpret_cast<const uint8_t*>(input.data());
        std::size_t available_in = input.size();
        unsigned char buffer[16384];
        bool ok = false;
        for (;;)
        {
            uint8_t* next_out = buffer;
            std::size_t available_out = sizeof(buffer);
            const BrotliDecoderResult result = BrotliDecoderDecompressStream(state, &available_in, &next_in, &available_out, &next_out, nullptr);
            const std::size_t produced = sizeof(buffer) - available_out;
            if (produced > 0)
            {
                output.append(reinterpret_cast<char*>(buffer), produced);
            }
            if (result == BROTLI_DECODER_RESULT_SUCCESS)
            {
                ok = available_in == 0;
                break;
            }
            if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT)
            {
                continue;
            }
            break;
        }
        BrotliDecoderDestroyInstance(state);
        return ok;
    }
#endif

#if SELENITE_TEST_HAS_ZSTD
    bool unzstd(const std::string& input, std::string& output)
    {
        output.clear();
        ZSTD_DCtx* state = ZSTD_createDCtx();
        if (state == nullptr)
        {
            return false;
        }
        ZSTD_inBuffer in{ input.data(), input.size(), 0 };
        unsigned char buffer[16384];
        bool ok = false;
        for (;;)
        {
            ZSTD_outBuffer out{ buffer, sizeof(buffer), 0 };
            const std::size_t remaining = ZSTD_decompressStream(state, &out, &in);
            if (ZSTD_isError(remaining))
            {
                break;
            }
            if (out.pos > 0)
            {
                output.append(reinterpret_cast<char*>(buffer), out.pos);
            }
            if (remaining == 0 && in.pos == in.size)
            {
                ok = true;
                break;
            }
            if (out.pos == 0 && in.pos == in.size)
            {
                break;
            }
        }
        ZSTD_freeDCtx(state);
        return ok;
    }
#endif

    std::string lower_copy(std::string value)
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

    struct ServerFixture
    {
        asio::io_context io;
        selenite::HttpServerOptions options;
        std::shared_ptr<selenite::HttpServer> server;
        std::thread thread;
        uint16_t port = 0;
        bool running = false;

        bool start(const std::function<void(std::shared_ptr<selenite::HttpExchange>)>& handler, std::string& error)
        {
            server = std::make_shared<selenite::HttpServer>(io, options, handler);
            if (!server->start("127.0.0.1", 0, error))
            {
                server.reset();
                return false;
            }
            port = server->port();
            thread = std::thread([this]() { io.run(); });
            running = true;
            return true;
        }

        void stop()
        {
            if (server)
            {
                server->stop();
                server.reset();
            }
            io.stop();
            if (thread.joinable())
            {
                thread.join();
            }
            running = false;
        }
    };

    std::string order_request()
    {
        return "GET /order HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nAccept-Encoding: gzip\r\n\r\n";
    }

    RawResponse execute_get(const std::string& request, uint16_t port)
    {
        asio::io_context client_io;
        asio::ip::tcp::socket socket(client_io);
        asio::error_code ec;
        socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
        if (ec)
        {
            return RawResponse{};
        }
        asio::write(socket, asio::buffer(request), ec);
        if (ec)
        {
            return RawResponse{};
        }
        RawResponse response = read_streaming_response(socket);
        socket.close(ec);
        return response;
    }
} // namespace

int main()
{
#if SELENITE_TEST_HAS_ZLIB
    std::vector<std::string> order_chunks;
    order_chunks.push_back(make_pattern_chunk(16384, 'a'));
    order_chunks.push_back(make_pattern_chunk(37, 'b'));
    order_chunks.push_back(make_pattern_chunk(9000, 'c'));
    order_chunks.push_back(make_pattern_chunk(1, 'd'));
    order_chunks.push_back(make_pattern_chunk(12288, 'e'));
    order_chunks.push_back(make_pattern_chunk(5, 'f'));
    order_chunks.push_back(make_pattern_chunk(8192, 'g'));
    order_chunks.push_back(make_pattern_chunk(64, 'h'));
    std::string order_expected;
    for (const std::string& chunk : order_chunks)
    {
        order_expected += chunk;
    }

    std::vector<std::string> drain_chunks;
    const std::string drain_expected = make_noise_chunks(20, 65536, 67890, drain_chunks);

    std::atomic<bool> order_failed{ false };
    std::atomic<int> drain_queue_full{ 0 };
    auto order_handler = [&](std::shared_ptr<selenite::HttpExchange> exchange) {
        const std::string path = exchange->request().path;
        if (path == "/order")
        {
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            if (!exchange->start_stream(200, headers))
            {
                order_failed.store(true);
                return;
            }
            for (const std::string& chunk : order_chunks)
            {
                if (!exchange->write_chunk(chunk))
                {
                    order_failed.store(true);
                    return;
                }
            }
            if (!exchange->finish_stream(""))
            {
                order_failed.store(true);
            }
        }
        else if (path == "/drain")
        {
            struct DrainState : std::enable_shared_from_this<DrainState>
            {
                std::shared_ptr<selenite::HttpExchange> exchange;
                const std::vector<std::string>* chunks = nullptr;
                std::atomic<int>* queue_full = nullptr;
                std::size_t index = 0;
                bool finished = false;

                void pump()
                {
                    while (index < chunks->size())
                    {
                        if (!exchange->write_chunk((*chunks)[index]))
                        {
                            if (exchange->is_closed())
                            {
                                return;
                            }
                            queue_full->fetch_add(1);
                            exchange->set_drain_callback([self = shared_from_this()]() { self->pump(); });
                            return;
                        }
                        ++index;
                    }
                    if (!finished)
                    {
                        finished = true;
                        exchange->finish_stream("");
                    }
                }
            };
            auto state = std::make_shared<DrainState>();
            state->exchange = std::move(exchange);
            state->chunks = &drain_chunks;
            state->queue_full = &drain_queue_full;
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            if (!state->exchange->start_stream(200, headers))
            {
                return;
            }
            state->pump();
        }
        else if (path == "/big")
        {
            static const std::string big = make_pattern_chunk(4096, 'z');
            exchange->send(200, {}, big);
        }
        else
        {
            exchange->send(404, {}, "not found");
        }
    };

    std::string encoded_with_pool;
    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(pool.configure_workers_budgeted(2, 8, 1, true, &error), "configure pool for streaming test");
        ServerFixture fixture;
        fixture.options.has_tls = false;
        fixture.options.http2 = false;
        fixture.options.compression = true;
        fixture.options.cpu_pool = &pool;
        fixture.options.cpu_compress_offload_min_bytes = 4096;
        fixture.options.cpu_decode_offload_min_bytes = 4096;
        fixture.options.cpu_stream_offload_min_bytes = 4096;
        std::string start_error;
        check(fixture.start(order_handler, start_error), "start streaming server with pool");

        asio::io_context client_io;
        asio::ip::tcp::socket socket_a(client_io);
        asio::ip::tcp::socket socket_b(client_io);
        asio::error_code ec;
        socket_a.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), fixture.port), ec);
        check(!ec, "ordering client a connected");
        socket_b.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), fixture.port), ec);
        check(!ec, "ordering client b connected");
        const std::string request = order_request();
        asio::write(socket_a, asio::buffer(request), ec);
        asio::write(socket_b, asio::buffer(request), ec);
        check(!ec, "ordering requests written");
        RawResponse response_a = read_streaming_response(socket_a);
        RawResponse response_b = read_streaming_response(socket_b);
        check(response_a.ok && response_b.ok, "ordering responses read");
        check(response_a.status == 200 && response_b.status == 200, "ordering status 200");
        check(
            response_a.headers.find("Content-Encoding: gzip") != std::string::npos
                || response_a.headers.find("content-encoding: gzip") != std::string::npos,
            "ordering gzip header");
        std::string decoded_a;
        std::string decoded_b;
        check(gunzip(response_a.encoded_body, decoded_a), "ordering response a inflate");
        check(gunzip(response_b.encoded_body, decoded_b), "ordering response b inflate");
        check(decoded_a == order_expected, "ordering stream a exact decompressed bytes");
        check(decoded_b == order_expected, "ordering stream b exact decompressed bytes");
        check(response_a.encoded_body == response_b.encoded_body, "ordering streams produce identical gzip bytes");
        encoded_with_pool = response_a.encoded_body;
        check(!order_failed.load(), "ordering handler writes accepted");
        check(pool.diagnostics().submissions >= 2, "multiple streams shared the cpu pool");

        RawResponse drain_response = execute_get(
            "GET /drain HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nAccept-Encoding: gzip\r\n\r\n", fixture.port);
        check(drain_response.ok && drain_response.status == 200, "drain response ok");
        std::string drain_decoded;
        check(gunzip(drain_response.encoded_body, drain_decoded), "drain response inflate");
        check(drain_decoded == drain_expected, "drain decompressed bytes exact");
        check(drain_queue_full.load() > 0, "drain exercised queue_full backpressure");

        socket_a.close(ec);
        socket_b.close(ec);
        fixture.stop();
        pool.shutdown();
    }

    {
        ServerFixture fixture;
        fixture.options.has_tls = false;
        fixture.options.http2 = false;
        fixture.options.compression = true;
        fixture.options.cpu_pool = nullptr;
        std::string start_error;
        check(fixture.start(order_handler, start_error), "start synchronous streaming server");
        RawResponse response = execute_get(order_request(), fixture.port);
        check(response.ok && response.status == 200, "synchronous ordering response ok");
        check(response.encoded_body == encoded_with_pool, "pooled gzip bytes match synchronous gzip bytes");
        std::string decoded;
        check(gunzip(response.encoded_body, decoded), "synchronous ordering inflate");
        check(decoded == order_expected, "synchronous ordering exact bytes");
        fixture.stop();
    }

    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(pool.configure_workers_budgeted(1, 8, 1, true, &error), "configure single worker pool for abort");
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool gate_started = false;
        bool release_gate = false;
        std::promise<void> gate_promise;
        auto gate_future = gate_promise.get_future();

        struct GateJob final : selenite::RuntimeCpuJob
        {
            std::mutex* mutex;
            std::condition_variable* cv;
            bool* started;
            bool* release;
            std::promise<void>* promise;

            void run() override
            {
                {
                    std::lock_guard<std::mutex> lock(*mutex);
                    *started = true;
                }
                promise->set_value();
                std::unique_lock<std::mutex> lock(*mutex);
                cv->wait(lock, [this]() { return *release; });
            }
        };

        auto gate = std::make_unique<GateJob>();
        gate->mutex = &gate_mutex;
        gate->cv = &gate_cv;
        gate->started = &gate_started;
        gate->release = &release_gate;
        gate->promise = &gate_promise;
        check(pool.submit(gate), "submit abort gate job");
        check(gate_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "abort gate job started");

        ServerFixture fixture;
        fixture.options.has_tls = false;
        fixture.options.http2 = false;
        fixture.options.compression = true;
        fixture.options.cpu_pool = &pool;
        fixture.options.cpu_compress_offload_min_bytes = 4096;
        fixture.options.cpu_stream_offload_min_bytes = 4096;
        auto abort_handler = [&](std::shared_ptr<selenite::HttpExchange> exchange) {
            if (exchange->request().path == "/abort")
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                exchange->start_stream(200, headers);
                std::vector<std::string> chunks;
                make_noise_chunks(1, 262144, 4242, chunks);
                exchange->write_chunk(chunks[0]);
                exchange->abort();
                return;
            }
            exchange->send(404, {}, "not found");
        };
        std::string start_error;
        check(fixture.start(abort_handler, start_error), "start abort server");
        auto response_future = std::async(std::launch::async, [&]() {
            return execute_get("GET /abort HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nAccept-Encoding: gzip\r\n\r\n", fixture.port);
        });
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (pool.diagnostics().submissions < 2 && std::chrono::steady_clock::now() < wait_deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(pool.diagnostics().submissions >= 2, "abort request submitted compression job");
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            release_gate = true;
        }
        gate_cv.notify_all();
        const bool aborted = response_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        if (aborted)
        {
            response_future.get();
        }
        check(aborted, "aborted connection terminated promptly");
        const auto cancel_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (pool.diagnostics().cancellations == 0 && std::chrono::steady_clock::now() < cancel_deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(pool.diagnostics().cancellations >= 1, "abort during compression counted cancellation");
        fixture.stop();
        pool.shutdown();
    }

    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(pool.configure_workers_budgeted(1, 8, 1, true, &error), "configure pool for shutdown test");
        ServerFixture fixture;
        fixture.options.has_tls = false;
        fixture.options.http2 = false;
        fixture.options.compression = true;
        fixture.options.cpu_pool = &pool;
        fixture.options.cpu_compress_offload_min_bytes = 4096;
        fixture.options.cpu_stream_offload_min_bytes = 4096;
        auto shutdown_handler = [&](std::shared_ptr<selenite::HttpExchange> exchange) {
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            if (!exchange->start_stream(200, headers))
            {
                return;
            }
            std::vector<std::string> chunks;
            make_noise_chunks(1, 262144, 1234, chunks);
            exchange->write_chunk(chunks[0]);
            exchange->finish_stream("");
        };
        std::string start_error;
        check(fixture.start(shutdown_handler, start_error), "start shutdown server");
        std::atomic<bool> request_started{ false };
        std::thread client_thread([&]() {
            asio::io_context client_io;
            asio::ip::tcp::socket socket(client_io);
            asio::error_code ec;
            socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), fixture.port), ec);
            if (!ec)
            {
                const std::string request = "GET /inflight HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nAccept-Encoding: gzip\r\n\r\n";
                asio::write(socket, asio::buffer(request), ec);
                request_started.store(true);
                if (!ec)
                {
                    read_streaming_response(socket);
                }
            }
            socket.close(ec);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (pool.diagnostics().submissions == 0 && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(pool.diagnostics().submissions >= 1, "in-flight streaming job submitted");
        std::atomic<bool> shutdown_done{ false };
        std::thread shutdown_thread([&]() {
            fixture.stop();
            pool.shutdown();
            shutdown_done.store(true);
        });
        const auto shutdown_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!shutdown_done.load() && std::chrono::steady_clock::now() < shutdown_deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(shutdown_done.load(), "shutdown with in-flight streaming jobs completed");
        if (shutdown_thread.joinable())
        {
            shutdown_thread.join();
        }
        if (client_thread.joinable())
        {
            client_thread.join();
        }
        check(pool.active_worker_count() == 0, "streaming shutdown joined cpu workers");
    }
#endif

#if SELENITE_TEST_HAS_BROTLI || SELENITE_TEST_HAS_ZSTD
    struct CodecCase
    {
        const char* encoding;
        bool (*decode)(const std::string&, std::string&);
    };

    std::vector<CodecCase> codecs;
    #if SELENITE_TEST_HAS_BROTLI
    codecs.push_back({ "br", unbrotli });
    #endif
    #if SELENITE_TEST_HAS_ZSTD
    codecs.push_back({ "zstd", unzstd });
    #endif

    const std::string codec_body = make_pattern_chunk(8192, 'q');
    std::vector<std::string> codec_chunks;
    codec_chunks.push_back(make_pattern_chunk(12000, 'a'));
    codec_chunks.push_back(make_pattern_chunk(37, 'b'));
    codec_chunks.push_back(make_pattern_chunk(9000, 'c'));
    codec_chunks.push_back(make_pattern_chunk(1, 'd'));
    std::string codec_expected;
    for (const std::string& chunk : codec_chunks)
    {
        codec_expected += chunk;
    }

    auto codec_handler = [&](std::shared_ptr<selenite::HttpExchange> exchange) {
        selenite::HttpHeaderList headers;
        headers.emplace_back("content-type", "text/plain");
        if (exchange->request().path == "/send")
        {
            exchange->send(200, headers, codec_body);
        }
        else if (exchange->request().path == "/stream")
        {
            if (!exchange->start_stream(200, headers))
            {
                return;
            }
            for (const std::string& chunk : codec_chunks)
            {
                if (!exchange->write_chunk(chunk))
                {
                    return;
                }
            }
            exchange->finish_stream("");
        }
        else
        {
            exchange->send(404, {}, "not found");
        }
    };

    std::map<std::string, std::string> pooled_send;
    std::map<std::string, std::string> pooled_stream;
    auto run_codec_case = [&](ServerFixture& fixture, const CodecCase& codec_case, bool compare_pooled) {
        const std::string label = codec_case.encoding;
        const std::string request_prefix = "GET ";
        const std::string request_suffix = " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nAccept-Encoding: " + label + "\r\n\r\n";
        const RawResponse send_response = execute_get(request_prefix + "/send" + request_suffix, fixture.port);
        const std::string send_headers = lower_copy(send_response.headers);
        check(send_response.ok && send_response.status == 200, ("send response ok: " + label).c_str());
        check(send_headers.find("content-encoding: " + label) != std::string::npos, ("send content-encoding: " + label).c_str());
        check(send_headers.find("content-length:") != std::string::npos, ("send content-length: " + label).c_str());
        std::string send_decoded;
        check(codec_case.decode(send_response.encoded_body, send_decoded), ("send decode: " + label).c_str());
        check(send_decoded == codec_body, ("send body: " + label).c_str());
        if (compare_pooled)
        {
            check(pooled_send[label] == send_response.encoded_body, ("send pooled bytes match sync: " + label).c_str());
        }
        else
        {
            pooled_send[label] = send_response.encoded_body;
        }

        const RawResponse stream_response = execute_get(request_prefix + "/stream" + request_suffix, fixture.port);
        const std::string stream_headers = lower_copy(stream_response.headers);
        check(stream_response.ok && stream_response.status == 200, ("stream response ok: " + label).c_str());
        check(stream_headers.find("content-encoding: " + label) != std::string::npos, ("stream content-encoding: " + label).c_str());
        check(stream_headers.find("content-length:") == std::string::npos, ("stream content-length: " + label).c_str());
        std::string stream_decoded;
        check(codec_case.decode(stream_response.encoded_body, stream_decoded), ("stream decode: " + label).c_str());
        check(stream_decoded == codec_expected, ("stream body: " + label).c_str());
        check(stream_response.encoded_body != codec_expected, ("stream body compressed: " + label).c_str());
        if (compare_pooled)
        {
            check(pooled_stream[label] == stream_response.encoded_body, ("stream pooled bytes match sync: " + label).c_str());
        }
        else
        {
            pooled_stream[label] = stream_response.encoded_body;
        }
    };

    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(pool.configure_workers_budgeted(2, 8, 1, true, &error), "configure pool for codec tests");
        ServerFixture fixture;
        fixture.options.has_tls = false;
        fixture.options.http2 = false;
        fixture.options.compression = true;
        fixture.options.cpu_pool = &pool;
        fixture.options.cpu_compress_offload_min_bytes = 4096;
        fixture.options.cpu_stream_offload_min_bytes = 4096;
        std::string start_error;
        check(fixture.start(codec_handler, start_error), "start pooled codec server");
        for (const CodecCase& codec_case : codecs)
        {
            run_codec_case(fixture, codec_case, false);
        }
        check(pool.diagnostics().submissions >= 2, "codec responses used cpu pool");
        fixture.stop();
        pool.shutdown();
    }

    {
        ServerFixture fixture;
        fixture.options.has_tls = false;
        fixture.options.http2 = false;
        fixture.options.compression = true;
        fixture.options.cpu_pool = nullptr;
        std::string start_error;
        check(fixture.start(codec_handler, start_error), "start synchronous codec server");
        for (const CodecCase& codec_case : codecs)
        {
            run_codec_case(fixture, codec_case, true);
        }
        fixture.stop();
    }
#endif

    if (failures != 0)
    {
        std::fprintf(stderr, "http_stream_compression_test: %d failures\n", failures);
        return 1;
    }
    std::printf("http_stream_compression_test passed\n");
    return 0;
}
