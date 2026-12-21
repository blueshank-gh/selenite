#include "bench_common.hpp"
#include "bench_net.hpp"
#include "bench_runtime.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef SELENITE_BENCH_FIXTURE_DIR
    #define SELENITE_BENCH_FIXTURE_DIR "tests/fixtures"
#endif

namespace
{
    std::vector<std::string> split_scenarios(const std::string& value)
    {
        std::vector<std::string> out;
        std::size_t start = 0;
        while (start <= value.size())
        {
            const std::size_t comma = value.find(',', start);
            std::string piece = value.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!piece.empty())
            {
                out.push_back(std::move(piece));
            }
            if (comma == std::string::npos)
            {
                break;
            }
            start = comma + 1;
        }
        return out;
    }

    bool contains_name(const std::vector<std::string>& names, const std::string& name)
    {
        if (names.empty())
        {
            return true;
        }
        for (const std::string& item : names)
        {
            if (item == "all" || item == name)
            {
                return true;
            }
        }
        return false;
    }

    void print_usage()
    {
        std::printf(
            "usage: selenite_bench [--short|--full] [--workers N] [--cpu-pool off|auto|N] [--connections N] [--cpu-budget N] "
            "[--scenario NAME[,NAME...]] [--cert PATH] [--key PATH] [--body-size N] [--offload-min N] [--markdown]\n");
        std::printf("scenarios: all raw_tcp_small raw_tcp_64k http1_low http1_medium http1_large_response http1_gzip_response http1_large_request http1_gzip_request http2_tls http2_gzip_response http2_gzip_request ws_echo http_stream http_stream_gzip callback_queue_single callback_queue_multi shutdown\n");
    }
}

int main(int argc, char** argv)
{
    selenite_bench::BenchOptions options;
    options.cert_path = std::string(SELENITE_BENCH_FIXTURE_DIR) + "/tls_cert.pem";
    options.key_path = std::string(SELENITE_BENCH_FIXTURE_DIR) + "/tls_key.pem";
    std::string scenario_filter = "all";
    bool markdown = false;
    bool short_mode = false;
    bool full_mode = false;
    int requested_workers = 1;

    for (int index = 1; index < argc; ++index)
    {
        const char* argument = argv[index];
        if (std::strcmp(argument, "--short") == 0 || std::strcmp(argument, "--smoke") == 0)
        {
            short_mode = true;
        }
        else if (std::strcmp(argument, "--full") == 0)
        {
            full_mode = true;
        }
        else if (std::strcmp(argument, "--markdown") == 0)
        {
            markdown = true;
        }
        else if (std::strcmp(argument, "--workers") == 0 && index + 1 < argc)
        {
            requested_workers = std::atoi(argv[++index]);
            if (requested_workers != 1 && requested_workers != 2 && requested_workers != 4 && requested_workers != 8)
            {
                std::fprintf(stderr, "invalid workers value: %d (expected 1, 2, 4, or 8)\n", requested_workers);
                return 2;
            }
        }
        else if (std::strcmp(argument, "--cpu-pool") == 0 && index + 1 < argc)
        {
            const std::string value = argv[++index];
            if (value == "off" || value == "0" || value == "auto")
            {
                options.cpu_pool = value;
            }
            else
            {
                char* end = nullptr;
                errno = 0;
                const long parsed = std::strtol(value.c_str(), &end, 10);
                if (errno != 0 || end == value.c_str() || *end != '\0' || parsed < 1
                    || parsed > static_cast<long>(selenite::k_max_cpu_workers))
                {
                    std::fprintf(stderr, "invalid cpu-pool value: %s (expected off, auto, or 1 to %zu)\n", value.c_str(),
                        selenite::k_max_cpu_workers);
                    return 2;
                }
                options.cpu_pool = value;
            }
        }
        else if (std::strcmp(argument, "--connections") == 0 && index + 1 < argc)
        {
            options.connections = std::atoi(argv[++index]);
            options.connections_set = true;
            if (options.connections < 1 || options.connections > 64)
            {
                std::fprintf(stderr, "invalid connections value: %d (expected 1 to 64)\n", options.connections);
                return 2;
            }
        }
        else if (std::strcmp(argument, "--cpu-budget") == 0 && index + 1 < argc)
        {
            options.cpu_budget = std::atoi(argv[++index]);
            if (options.cpu_budget != 1 && options.cpu_budget != 2 && options.cpu_budget != 4 && options.cpu_budget != 8)
            {
                std::fprintf(stderr, "invalid cpu-budget value: %d (expected 1, 2, 4, or 8)\n", options.cpu_budget);
                return 2;
            }
        }
        else if (std::strcmp(argument, "--scenario") == 0 && index + 1 < argc)
        {
            scenario_filter = argv[++index];
        }
        else if (std::strcmp(argument, "--cert") == 0 && index + 1 < argc)
        {
            options.cert_path = argv[++index];
        }
        else if (std::strcmp(argument, "--key") == 0 && index + 1 < argc)
        {
            options.key_path = argv[++index];
        }
        else if (std::strcmp(argument, "--body-size") == 0 && index + 1 < argc)
        {
            const long parsed = std::strtol(argv[++index], nullptr, 10);
            if (parsed < 1)
            {
                std::fprintf(stderr, "invalid body-size value\n");
                return 2;
            }
            options.body_size = static_cast<std::size_t>(parsed);
        }
        else if (std::strcmp(argument, "--offload-min") == 0 && index + 1 < argc)
        {
            const long parsed = std::strtol(argv[++index], nullptr, 10);
            if (parsed < 0)
            {
                std::fprintf(stderr, "invalid offload-min value\n");
                return 2;
            }
            options.offload_min_bytes = static_cast<std::size_t>(parsed);
            options.has_offload_min = true;
        }
        else if (std::strcmp(argument, "--help") == 0 || std::strcmp(argument, "-h") == 0)
        {
            print_usage();
            return 0;
        }
        else
        {
            std::fprintf(stderr, "unknown argument: %s\n", argument);
            print_usage();
            return 2;
        }
    }

    if (short_mode && full_mode)
    {
        std::fprintf(stderr, "--short and --full are mutually exclusive\n");
        return 2;
    }
    options.smoke = short_mode;
    options.workers = requested_workers;
    if (options.cpu_budget > 0)
    {
        std::string affinity_error;
        if (!selenite_bench::apply_cpu_budget(options.cpu_budget, affinity_error))
        {
            std::fprintf(stderr, "failed to apply cpu-budget %d: %s\n", options.cpu_budget, affinity_error.c_str());
            return 2;
        }
    }

    const std::vector<std::string> selected = split_scenarios(scenario_filter);
    const std::vector<std::string> known = {
        "raw_tcp_small",
        "raw_tcp_64k",
        "http1_low",
        "http1_medium",
        "http1_large_response",
        "http1_gzip_response",
        "http1_large_request",
        "http1_gzip_request",
        "http2_tls",
        "http2_gzip_response",
        "http2_gzip_request",
        "ws_echo",
        "http_stream",
        "http_stream_gzip",
        "callback_queue_single",
        "callback_queue_multi",
        "shutdown"
    };
    for (const std::string& item : selected)
    {
        if (item == "all")
        {
            continue;
        }
        bool found = false;
        for (const std::string& name : known)
        {
            if (item == name)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            std::fprintf(stderr, "unknown scenario: %s\n", item.c_str());
            print_usage();
            return 2;
        }
    }

    selenite_bench::install_lua_stubs();
    const std::size_t detected_budget = selenite::detect_cpu_budget();
    std::size_t requested_cpu_workers = 0;
    if (options.cpu_pool == "auto")
    {
        requested_cpu_workers =
            selenite::resolve_auto_cpu_workers(detected_budget, static_cast<std::size_t>(options.workers));
    }
    else if (options.cpu_pool != "off" && options.cpu_pool != "0")
    {
        requested_cpu_workers = static_cast<std::size_t>(std::strtoull(options.cpu_pool.c_str(), nullptr, 10));
    }
    const std::size_t effective_cpu_workers =
        selenite::resolve_budget_cpu_workers(requested_cpu_workers, detected_budget, static_cast<std::size_t>(options.workers));
    const std::string connections_override =
        options.connections_set ? std::to_string(options.connections) : std::string("none");
    std::printf(
        "mode=%s requested_workers=%d effective_workers=%d detected_cpu_budget=%zu affinity_budget=%d "
        "connections_override=%s cpu_pool=%s cpu_workers=%zu process_cpu=all_threads worker_cpu=runtime_workers\n",
        options.smoke ? "short" : "full", requested_workers, options.workers, detected_budget, options.cpu_budget,
        connections_override.c_str(), options.cpu_pool.c_str(), effective_cpu_workers);

    std::vector<selenite_bench::ScenarioResult> results;
    auto maybe_run = [&](const std::string& name, auto&& runner) {
        if (contains_name(selected, name))
        {
            results.push_back(runner());
        }
    };

    maybe_run("raw_tcp_small", [&]() { return selenite_bench::run_raw_tcp(options, 64, "raw_tcp_small"); });
    maybe_run("raw_tcp_64k", [&]() { return selenite_bench::run_raw_tcp(options, 64 * 1024, "raw_tcp_64k"); });
    const int http1_low_concurrency = options.connections_set ? options.connections : 4;
    const int http1_medium_concurrency = options.connections_set ? options.connections : 32;
    maybe_run("http1_low", [&]() { return selenite_bench::run_http1(options, http1_low_concurrency, "http1_low"); });
    maybe_run("http1_medium", [&]() { return selenite_bench::run_http1(options, http1_medium_concurrency, "http1_medium"); });
    maybe_run("http1_large_response", [&]() { return selenite_bench::run_http1_large_response(options); });
    maybe_run("http1_gzip_response", [&]() { return selenite_bench::run_http1_gzip_response(options); });
    maybe_run("http1_large_request", [&]() { return selenite_bench::run_http1_large_request(options); });
    maybe_run("http1_gzip_request", [&]() { return selenite_bench::run_http1_gzip_request(options); });
    maybe_run("http2_tls", [&]() { return selenite_bench::run_http2(options); });
    maybe_run("http2_gzip_response", [&]() { return selenite_bench::run_http2_compression(options); });
    maybe_run("http2_gzip_request", [&]() { return selenite_bench::run_http2_request_compression(options); });
    maybe_run("ws_echo", [&]() { return selenite_bench::run_websocket(options); });
    maybe_run("http_stream", [&]() { return selenite_bench::run_http_stream(options); });
    maybe_run("http_stream_gzip", [&]() { return selenite_bench::run_http_stream_compression(options); });
    maybe_run("callback_queue_single", [&]() { return selenite_bench::run_callback_queue(options, 1, "callback_queue_single"); });
    maybe_run("callback_queue_multi", [&]() { return selenite_bench::run_callback_queue(options, 4, "callback_queue_multi"); });
    maybe_run("shutdown", [&]() { return selenite_bench::run_shutdown(options); });

    selenite_bench::print_results(results, markdown);
    return 0;
}
