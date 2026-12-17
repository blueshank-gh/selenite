#include "selenite_http_server.hpp"

#include <asio.hpp>

#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace
{
    std::string read_http_response(asio::ip::tcp::socket& socket, asio::error_code& ec)
    {
        std::string data;
        asio::read_until(socket, asio::dynamic_buffer(data), "\r\n\r\n", ec);
        if (ec)
        {
            return data;
        }
        std::size_t header_end = data.find("\r\n\r\n");
        if (header_end == std::string::npos)
        {
            return data;
        }
        std::size_t body_start = header_end + 4;
        std::string headers = data.substr(0, header_end);
        for (char& c : headers)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        std::size_t content_length = 0;
        std::size_t pos = headers.find("content-length:");
        if (pos != std::string::npos)
        {
            std::size_t value_start = pos + 15;
            while (value_start < headers.size() && headers[value_start] == ' ')
            {
                ++value_start;
            }
            while (value_start < headers.size() && headers[value_start] >= '0' && headers[value_start] <= '9')
            {
                content_length = content_length * 10 + static_cast<std::size_t>(headers[value_start] - '0');
                ++value_start;
            }
        }
        std::size_t existing = data.size() - body_start;
        if (existing < content_length)
        {
            std::size_t needed = content_length - existing;
            std::size_t old_size = data.size();
            data.resize(old_size + needed);
            asio::read(socket, asio::buffer(&data[old_size], needed), ec);
        }
        return data;
    }
} // namespace

int main()
{
    int failures = 0;
    auto check = [&failures](bool condition, const char* message) {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++failures;
        }
    };

    asio::io_context server_io;
    selenite::HttpServerOptions options;
    options.has_tls = false;

    std::mutex mutex;
    std::condition_variable cv;
    bool first_dispatched = false;
    bool second_dispatched = false;
    int first_close_calls = 0;
    int second_close_calls = 0;
    bool second_callback_identity = false;
    const selenite::HttpExchange* second_raw = nullptr;
    std::weak_ptr<selenite::HttpExchange> first_exchange;
    std::weak_ptr<selenite::HttpExchange> second_exchange;

    auto server = std::make_shared<selenite::HttpServer>(server_io, options, [&](std::shared_ptr<selenite::HttpExchange> exchange) {
        std::string path = exchange->request().path;
        if (path == "/one")
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                first_exchange = exchange;
                first_dispatched = true;
            }
            exchange->set_close_callback([&]() {
                std::lock_guard<std::mutex> lock(mutex);
                ++first_close_calls;
                cv.notify_all();
            });
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-length", "2");
            exchange->send(200, headers, "ok");
            cv.notify_all();
        }
        else if (path == "/two")
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                second_exchange = exchange;
                second_raw = exchange.get();
                second_dispatched = true;
            }
            exchange->set_close_callback([&]() {
                std::lock_guard<std::mutex> lock(mutex);
                ++second_close_calls;
                auto locked = second_exchange.lock();
                if (locked && locked.get() == second_raw)
                {
                    second_callback_identity = true;
                }
                cv.notify_all();
            });
            cv.notify_all();
        }
        else
        {
            exchange->send(404, {}, "not found");
        }
    });

    std::string error_code;
    if (!server->start("127.0.0.1", 0, error_code))
    {
        std::fprintf(stderr, "FAIL: server start failed: %s\n", error_code.c_str());
        return 1;
    }
    uint16_t port = server->port();
    std::thread io_thread([&server_io]() { server_io.run(); });

    asio::io_context client_io;
    asio::ip::tcp::socket client(client_io);
    asio::error_code ec;
    client.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
    check(!ec, "client connected");

    if (!ec)
    {
        std::string request_one = "GET /one HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
        asio::write(client, asio::buffer(request_one), ec);
        check(!ec, "first request written");
        std::string response_one = read_http_response(client, ec);
        check(!ec, "first response read");
        check(response_one.find("HTTP/1.1 200 OK") == 0, "first response status");
        check(response_one.size() >= 2 && response_one.substr(response_one.size() - 2) == "ok", "first response body");

        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, std::chrono::seconds(5), [&]() { return first_dispatched; });
            check(first_dispatched, "first handler dispatched");
        }

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool first_released = false;
        while (std::chrono::steady_clock::now() < deadline)
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (first_exchange.expired())
                {
                    first_released = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(first_released, "completed first exchange released while connection stays open");
        {
            std::lock_guard<std::mutex> lock(mutex);
            check(first_close_calls == 0, "first close callback not fired on completion");
        }

        std::string request_two = "GET /two HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
        asio::write(client, asio::buffer(request_two), ec);
        check(!ec, "second request written");
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait_for(lock, std::chrono::seconds(5), [&]() { return second_dispatched; });
            check(second_dispatched, "second handler dispatched on same connection");
            check(second_close_calls == 0, "second close callback waits for connection close");
        }

        client.close(ec);
        check(!ec, "client socket closed");

        {
            std::unique_lock<std::mutex> lock(mutex);
            bool closed = cv.wait_for(lock, std::chrono::seconds(5), [&]() { return second_close_calls > 0; });
            check(closed, "second close callback fired after connection close");
            check(second_close_calls == 1, "second close callback fired once");
            check(second_callback_identity, "second close callback scoped to its own exchange");
            check(first_close_calls == 0, "completed first exchange not notified on connection close");
            check(first_exchange.expired(), "completed first exchange not retained by connection");
        }
    }

    server->stop();
    server_io.stop();
    io_thread.join();

    if (failures > 0)
    {
        std::fprintf(stderr, "http_stream_lifecycle_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("http_stream_lifecycle_test passed\n");
    return 0;
}
