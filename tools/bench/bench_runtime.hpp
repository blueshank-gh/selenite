#pragma once

#include "bench_common.hpp"

#include "selenite_runtime.hpp"

#include <asio.hpp>

#include <future>
#include <memory>

namespace selenite_bench
{
    lua_State* fake_lua_state();
    std::shared_ptr<selenite::Runtime> make_bench_runtime(int workers = 1, const std::string& cpu_pool = "off");
    void shutdown_bench_runtime(const std::shared_ptr<selenite::Runtime>& runtime);

    template<typename Fn>
    void run_on_io(selenite::Runtime& runtime, Fn&& fn)
    {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> future = done->get_future();
        asio::post(runtime.io, [callback = std::forward<Fn>(fn), done]() mutable {
            callback();
            done->set_value();
        });
        future.wait();
    }

    template<typename Fn>
    void run_on_shard(selenite::RuntimeIoShard& shard, Fn&& fn)
    {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> future = done->get_future();
        asio::post(shard.io, [callback = std::forward<Fn>(fn), done]() mutable {
            callback();
            done->set_value();
        });
        future.wait();
    }

    ScenarioResult run_callback_queue(const BenchOptions& options, int producers, const std::string& name);
    ScenarioResult run_shutdown(const BenchOptions& options);
}
