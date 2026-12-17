#pragma once

#include "bench_common.hpp"

namespace selenite_bench
{
    ScenarioResult run_raw_tcp(const BenchOptions& options, std::size_t message_size, const std::string& name);
    ScenarioResult run_http1(const BenchOptions& options, int concurrency, const std::string& name);
    ScenarioResult run_http1_large_response(const BenchOptions& options);
    ScenarioResult run_http1_gzip_response(const BenchOptions& options);
    ScenarioResult run_http1_large_request(const BenchOptions& options);
    ScenarioResult run_http1_gzip_request(const BenchOptions& options);
    ScenarioResult run_http2(const BenchOptions& options);
    ScenarioResult run_http2_compression(const BenchOptions& options);
    ScenarioResult run_http2_request_compression(const BenchOptions& options);
    ScenarioResult run_websocket(const BenchOptions& options);
    ScenarioResult run_http_stream(const BenchOptions& options);
    ScenarioResult run_http_stream_compression(const BenchOptions& options);
}
