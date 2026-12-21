#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace selenite
{
    struct Runtime;
}

namespace selenite_bench
{
    struct BenchOptions
    {
        bool smoke = false;
        int workers = 1;
        int connections = 1;
        bool connections_set = false;
        int cpu_budget = 0;
        std::string cpu_pool = "off";
        std::string cert_path;
        std::string key_path;
        std::size_t body_size = 0;
        std::size_t offload_min_bytes = 0;
        bool has_offload_min = false;
    };

    struct ScenarioResult
    {
        std::string name;
        bool skipped = false;
        std::string note;
        std::uint64_t ops = 0;
        double elapsed_seconds = 0.0;
        double ops_per_second = 0.0;
        double p50_us = 0.0;
        double p95_us = 0.0;
        double p99_us = 0.0;
        double cpu_us_per_op = 0.0;
        double worker_cpu_us_per_op = 0.0;
        double allocations_per_op = 0.0;
        std::size_t peak_queue_depth = 0;
        double rss_mb = 0.0;
    };

    struct LatencyRecorder
    {
        std::vector<std::uint64_t> samples_ns;

        void reserve(std::size_t count);
        void add_ns(std::uint64_t value);
        std::vector<double> percentiles_us();
    };

    struct WorkMark
    {
        std::uint64_t cpu_ns = 0;
        std::uint64_t worker_cpu_ns = 0;
        std::uint64_t allocations = 0;
        std::uint64_t wall_ns = 0;
    };

    struct WorkEnd
    {
        std::uint64_t cpu_ns = 0;
        std::uint64_t worker_cpu_ns = 0;
        std::uint64_t allocations = 0;
        std::uint64_t wall_ns = 0;
    };

    bool apply_cpu_budget(int budget, std::string& error);
    std::uint64_t steady_now_ns();
    std::uint64_t process_cpu_time_ns();
    std::uint64_t allocation_count();
    void reset_allocations();
    double current_rss_mb();
    WorkMark take_work_mark(selenite::Runtime* runtime = nullptr);
    WorkEnd take_work_end(selenite::Runtime* runtime = nullptr);
    void finish_result(
        ScenarioResult& result, const WorkMark& start, const WorkEnd& finish, std::uint64_t ops,
        const std::vector<double>& percentile_us, std::size_t peak_queue_depth);
    void install_lua_stubs();
    ScenarioResult skipped_result(const std::string& name, const std::string& reason);
    void print_results(const std::vector<ScenarioResult>& results, bool markdown);
}
