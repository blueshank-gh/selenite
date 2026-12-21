#include "bench_runtime.hpp"

#include "selenite_http_server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace selenite
{
    void rtc_cleanup_if_idle()
    {
    }
}

namespace selenite_bench
{
    lua_State* fake_lua_state()
    {
        return reinterpret_cast<lua_State*>(static_cast<std::uintptr_t>(1));
    }

    std::shared_ptr<selenite::Runtime> make_bench_runtime(int workers, const std::string& cpu_pool)
    {
        auto runtime = std::make_shared<selenite::Runtime>();
        runtime->owner = fake_lua_state();
        std::string error;
        if (workers > 0)
        {
            runtime->configure_io_threads(static_cast<std::size_t>(workers), &error);
        }
        if (!cpu_pool.empty())
        {
            runtime->configure_cpu_threads(cpu_pool, &error);
        }
        runtime->start();
        return runtime;
    }

    void shutdown_bench_runtime(const std::shared_ptr<selenite::Runtime>& runtime)
    {
        if (runtime)
        {
            runtime->shutdown(fake_lua_state());
        }
    }

    ScenarioResult run_callback_queue(const BenchOptions& options, int producers, const std::string& name)
    {
        const std::size_t total = options.smoke ? 20000 : 400000;
        auto runtime = std::make_shared<selenite::Runtime>();
        runtime->owner = fake_lua_state();
        runtime->configure(selenite::k_max_queue_capacity, selenite::queue_overflow_mode::drop);

        std::vector<std::uint64_t> post_times(total, 0);
        std::vector<std::uint64_t> latency_ns(total, 0);
        std::atomic<std::size_t> completed{ 0 };
        std::atomic<std::size_t> dropped{ 0 };
        std::atomic<bool> go{ false };

        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(producers));
        for (int producer = 0; producer < producers; ++producer)
        {
            const std::size_t begin = total * static_cast<std::size_t>(producer) / static_cast<std::size_t>(producers);
            const std::size_t end = total * static_cast<std::size_t>(producer + 1) / static_cast<std::size_t>(producers);
            threads.emplace_back([&, begin, end]() {
                while (!go.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                for (std::size_t index = begin; index < end; ++index)
                {
                    post_times[index] = steady_now_ns();
                    const bool posted = runtime->post([&completed, &post_times, &latency_ns, index](lua_State*) {
                        latency_ns[index] = steady_now_ns() - post_times[index];
                        completed.fetch_add(1, std::memory_order_release);
                    });
                    if (!posted)
                    {
                        dropped.fetch_add(1, std::memory_order_relaxed);
                        completed.fetch_add(1, std::memory_order_release);
                    }
                }
            });
        }

        std::size_t peak_queue = 0;
        reset_allocations();
        WorkMark start = take_work_mark(runtime.get());
        go.store(true, std::memory_order_release);
        while (completed.load(std::memory_order_acquire) < total)
        {
            const std::size_t executed = runtime->drain(512);
            if (executed > 0)
            {
                const selenite::RuntimeStats stats = runtime->stats();
                peak_queue = std::max(peak_queue, stats.queued + stats.completions);
            }
            else
            {
                std::this_thread::yield();
            }
        }
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        WorkEnd finish = take_work_end(runtime.get());

        LatencyRecorder recorder;
        recorder.samples_ns = std::move(latency_ns);
        ScenarioResult result;
        result.name = name;
        result.note = "producers=" + std::to_string(producers) + " capacity=" + std::to_string(selenite::k_max_queue_capacity)
            + " dropped=" + std::to_string(dropped.load());
        finish_result(result, start, finish, static_cast<std::uint64_t>(total), recorder.percentiles_us(), peak_queue);
        return result;
    }

    ScenarioResult run_shutdown(const BenchOptions& options)
    {
        const int iterations = options.smoke ? 5 : 200;
        const int connection_count = options.smoke ? 4 : 8;
        const int callback_count = options.smoke ? 500 : 2000;
        LatencyRecorder recorder;
        recorder.reserve(static_cast<std::size_t>(iterations));
        std::size_t peak_queue = 0;
        int failures = 0;
        std::uint64_t total_cpu_ns = 0;
        std::uint64_t total_allocations = 0;
        std::uint64_t total_wall_ns = 0;

        struct ServerAux : selenite::AuxHandle
        {
            std::shared_ptr<selenite::HttpServer> server;

            void stop_transport() override
            {
                if (server)
                {
                    server->stop();
                    server.reset();
                }
            }

            void release_refs(lua_State*) override
            {
            }
        };

        for (int iteration = 0; iteration < iterations; ++iteration)
        {
            auto runtime = make_bench_runtime(options.workers, options.cpu_pool);
            struct State
            {
                std::mutex mutex;
                std::condition_variable cv;
                std::size_t dispatched = 0;
                std::vector<std::shared_ptr<selenite::HttpExchange>> exchanges;
            };
            auto state = std::make_shared<State>();
            selenite::HttpServerOptions server_options;
            server_options.has_tls = false;
            server_options.http2 = false;
            const std::size_t runtime_workers = runtime->io_worker_count();
            std::shared_ptr<selenite::HttpServer> server;
            if (runtime_workers > 1)
            {
                server_options.io_workers = std::to_string(runtime_workers);
                server = std::make_shared<selenite::HttpServer>(runtime->io_pool, server_options, [state](std::shared_ptr<selenite::HttpExchange> exchange) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->exchanges.push_back(std::move(exchange));
                    ++state->dispatched;
                    state->cv.notify_all();
                });
            }
            else
            {
                server = std::make_shared<selenite::HttpServer>(
                    runtime->io, server_options, [state](std::shared_ptr<selenite::HttpExchange> exchange) {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        state->exchanges.push_back(std::move(exchange));
                        ++state->dispatched;
                        state->cv.notify_all();
                    });
            }
            std::string error_code;
            if (!server->start("127.0.0.1", 0, error_code))
            {
                ++failures;
                shutdown_bench_runtime(runtime);
                continue;
            }
            const std::uint16_t port = server->port();
            auto server_aux = std::make_shared<ServerAux>();
            server_aux->id = runtime->next_id.fetch_add(1);
            server_aux->runtime = runtime;
            server_aux->server = server;
            runtime->add_aux_handle(server_aux);

            asio::io_context client_io;
            std::vector<std::shared_ptr<asio::ip::tcp::socket>> sockets;
            sockets.reserve(static_cast<std::size_t>(connection_count));
            bool connected = true;
            for (int index = 0; index < connection_count; ++index)
            {
                auto socket = std::make_shared<asio::ip::tcp::socket>(client_io);
                asio::error_code ec;
                socket->connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port), ec);
                if (ec)
                {
                    connected = false;
                    break;
                }
                asio::ip::tcp::no_delay option(true);
                socket->set_option(option, ec);
                const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
                asio::write(*socket, asio::buffer(request), ec);
                if (ec)
                {
                    connected = false;
                    break;
                }
                sockets.push_back(std::move(socket));
            }
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->cv.wait_for(lock, std::chrono::seconds(5), [&]() {
                    return state->dispatched >= static_cast<std::size_t>(connection_count);
                });
                if (state->dispatched < static_cast<std::size_t>(connection_count))
                {
                    connected = false;
                }
            }
            if (!connected)
            {
                ++failures;
            }

            for (int index = 0; index < callback_count; ++index)
            {
                runtime->post([](lua_State*) {});
            }
            for (int index = 0; index < callback_count / 4; ++index)
            {
                runtime->post_completion([](lua_State*) {});
            }
            WorkMark op_start = take_work_mark();
            const selenite::RuntimeStats stats = runtime->stats();
            peak_queue = std::max(peak_queue, stats.queued + stats.completions);

            const std::uint64_t begin = steady_now_ns();
            runtime->shutdown(fake_lua_state());
            const std::uint64_t end = steady_now_ns();
            WorkEnd op_end = take_work_end();
            total_cpu_ns += op_end.cpu_ns > op_start.cpu_ns ? op_end.cpu_ns - op_start.cpu_ns : 0;
            total_allocations += op_end.allocations > op_start.allocations ? op_end.allocations - op_start.allocations : 0;
            total_wall_ns += end > begin ? end - begin : 0;
            recorder.add_ns(end > begin ? end - begin : 0);

            for (auto& socket : sockets)
            {
                asio::error_code ec;
                socket->close(ec);
            }
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->exchanges.clear();
            }
            server.reset();
            runtime.reset();
        }
        ScenarioResult result;
        result.name = "shutdown";
        result.note = "iterations=" + std::to_string(iterations) + " connections=" + std::to_string(connection_count)
            + " callbacks=" + std::to_string(callback_count + callback_count / 4) + " failures=" + std::to_string(failures);
        WorkMark synthetic_start;
        WorkEnd synthetic_finish;
        synthetic_finish.cpu_ns = total_cpu_ns;
        synthetic_finish.allocations = total_allocations;
        synthetic_finish.wall_ns = total_wall_ns;
        finish_result(result, synthetic_start, synthetic_finish, static_cast<std::uint64_t>(iterations), recorder.percentiles_us(), peak_queue);
        return result;
    }
}
