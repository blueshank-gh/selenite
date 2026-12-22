#include "selenite_http.hpp"
#include "selenite_runtime.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace selenite
{
    struct HttpClient::Impl
    {
    };

    HttpClient::~HttpClient() = default;

    void HttpClient::shutdown()
    {
    }

    void rtc_cleanup_if_idle()
    {
    }
} // namespace selenite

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

    void check_workers(selenite::Runtime& runtime, std::size_t expected, const char* label)
    {
        const selenite::RuntimeStats stats = runtime.stats();
        if (stats.io_workers != expected)
        {
            std::fprintf(stderr, "FAIL: %s io_workers=%zu expected=%zu\n", label, stats.io_workers, expected);
            ++failures;
        }
        if (runtime.io_worker_count() != expected)
        {
            std::fprintf(stderr, "FAIL: %s runtime io_worker_count=%zu expected=%zu\n", label, runtime.io_worker_count(), expected);
            ++failures;
        }
    }

    bool verify_shard_threads(selenite::Runtime& runtime, std::size_t count, const char* label)
    {
        const std::thread::id main_id = std::this_thread::get_id();
        std::mutex mutex;
        std::condition_variable cv;
        std::size_t completed = 0;
        std::vector<std::thread::id> ids(count);
        for (std::size_t index = 0; index < count; ++index)
        {
            asio::post(runtime.io_pool.shard(index).io, [&, index]() {
                ids[index] = std::this_thread::get_id();
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++completed;
                    cv.notify_all();
                }
            });
        }
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!cv.wait_for(lock, std::chrono::seconds(5), [&]() { return completed >= count; }))
            {
                std::fprintf(stderr, "FAIL: %s shard work did not complete\n", label);
                ++failures;
                return false;
            }
        }
        bool ok = true;
        for (std::size_t index = 0; index < count; ++index)
        {
            if (ids[index] == main_id || ids[index] == std::thread::id())
            {
                std::fprintf(stderr, "FAIL: %s shard %zu did not run on a worker thread\n", label, index);
                ++failures;
                ok = false;
            }
            for (std::size_t other = 0; other < index; ++other)
            {
                if (ids[index] == ids[other])
                {
                    std::fprintf(stderr, "FAIL: %s shards %zu and %zu share a thread\n", label, index, other);
                    ++failures;
                    ok = false;
                }
            }
        }
        return ok;
    }

    struct FunctionJob final : selenite::RuntimeCpuJob
    {
        std::function<void()> fn;

        explicit FunctionJob(std::function<void()> callback)
            : fn(std::move(callback))
        {
        }

        void run() override
        {
            fn();
        }
    };

    template<typename Predicate> bool wait_for(Predicate predicate, int timeout_ms = 5000)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!predicate() && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return predicate();
    }
} // namespace

int main()
{
    const std::size_t budget = selenite::detect_cpu_budget();
    check(budget >= 1, "cpu budget is at least one");

    check(selenite::resolve_auto_io_workers(1) == 0, "auto one-core budget uses inline io");
    check(selenite::resolve_auto_io_workers(2) == 1, "auto two-core budget returns one worker");
    const std::size_t auto_workers = selenite::resolve_auto_io_workers(budget);
    check(auto_workers <= budget && (budget == 1 ? auto_workers == 0 : auto_workers >= 1), "auto worker count stays within budget");
    check(selenite::resolve_auto_cpu_workers(1) == 0, "auto cpu pool disabled on one-core budget");
    check(selenite::resolve_auto_cpu_workers(2) == 0, "auto cpu pool disabled on two-core budget");
    check(selenite::resolve_auto_cpu_workers(4) == 2, "auto cpu pool uses two workers on four-core budget");
    check(selenite::resolve_auto_cpu_workers(8) == 4, "auto cpu pool uses four workers on eight-core budget");
    check(selenite::resolve_auto_cpu_workers(64) == 4, "auto cpu pool caps at four workers");
    check(selenite::resolve_auto_cpu_workers(4, 2) == 0, "auto cpu pool disables on two io workers with four-core budget");
    check(selenite::resolve_auto_cpu_workers(8, 2) == 4, "auto cpu pool scales with two io workers on eight-core budget");
    check(selenite::resolve_auto_cpu_workers(8, 4) == 0, "auto cpu pool disables on four io workers with eight-core budget");
    check(selenite::resolve_budget_cpu_workers(8, 8, 1) == 6, "explicit cpu workers clamped for owner reserve");
    check(selenite::resolve_budget_cpu_workers(4, 4, 1) == 2, "explicit cpu workers clamped to spare budget");
    check(selenite::resolve_budget_cpu_workers(2, 4, 2) == 1, "explicit cpu workers share with io workers");
    check(selenite::resolve_budget_cpu_workers(2, 1, 1) == 0, "explicit cpu workers clamp to zero on one-core budget");
    check(selenite::resolve_budget_cpu_workers(0, 8, 1) == 0, "off cpu workers stay zero");

    {
        auto runtime = std::make_shared<selenite::Runtime>();
        const selenite::RuntimeStats initial = runtime->stats();
        check(initial.io_workers == 1, "default runtime uses one io worker");
        check(initial.cpu_workers == 0, "default runtime cpu pool is off");
        check(runtime->cpu_pool.started() == false, "default cpu pool has no worker threads");
        check(initial.cpu_budget == budget, "stats report detected cpu budget");
        check(initial.capacity == selenite::k_default_queue_capacity, "existing stats fields preserved");
        check(initial.overflow == selenite::queue_overflow_mode::drop, "existing overflow field preserved");
        check(initial.queued == 0 && initial.completions == 0 && initial.dropped == 0, "existing counters initialized");

        std::string error;
        check(runtime->configure_io_threads(1, &error), "configure one worker before start");
        check_workers(*runtime, 1, "one worker before start");
        check(runtime->configure_io_threads(2, &error), "configure two workers before start");
        check_workers(*runtime, 2, "two workers before start");
        check(runtime->configure_io_threads(4, &error), "configure four workers before start");
        check_workers(*runtime, 4, "four workers before start");

        runtime->start();
        verify_shard_threads(*runtime, 4, "four worker pool");

        error.clear();
        check(runtime->configure_io_threads(0, &error), "zero workers enables inline io");
        check_workers(*runtime, 0, "inline io mode");
        bool inline_ran = false;
        asio::post(runtime->io_pool.primary_io(), [&inline_ran]() { inline_ran = true; });
        check(runtime->io_pool.poll_inline() > 0 && inline_ran, "inline io polls on owner thread");
        error.clear();
        check(!runtime->configure_io_threads(selenite::k_max_io_workers + 1, &error), "too many workers rejected");
        check(!error.empty(), "too many worker error message present");
        error.clear();
        check(!runtime->configure_io_threads(std::string("bogus"), &error), "non numeric override rejected");
        check(!error.empty(), "non numeric override error message present");
        error.clear();
        check(runtime->configure_io_threads(std::string("0"), &error), "zero string override accepted");
        check_workers(*runtime, 0, "inline io string mode");
        error.clear();
        check(runtime->configure_io_threads(std::string("auto"), &error), "auto override accepted");
        check_workers(*runtime, auto_workers, "auto workers");
        check(runtime->configure_io_threads(4, &error), "restore four workers before handles");

        auto handle = std::make_shared<selenite::Handle>(runtime->io, selenite::handle_kind::tcp_socket);
        handle->id = runtime->next_id.fetch_add(1);
        handle->runtime = runtime;
        runtime->add_handle(handle);
        error.clear();
        check(!runtime->configure_io_threads(2, &error), "resize rejected while handle active");
        check(!error.empty(), "busy resize error message present");
        runtime->remove_handle(handle->id);
        handle->closed.store(true);
        handle->close_transport();
        handle.reset();
        check(runtime->configure_io_threads(2, &error), "resize accepted after handle removed");
        check_workers(*runtime, 2, "resize down to two workers");
        runtime->start();
        verify_shard_threads(*runtime, 2, "resized two worker pool");
        check(runtime->configure_io_threads(1, &error), "resize down to one worker");
        check_workers(*runtime, 1, "resize down to one worker");
        runtime->start();
        verify_shard_threads(*runtime, 1, "resized one worker pool");
        runtime->shutdown(nullptr);
        check(runtime->io_worker_count() == 1, "worker count retained after shutdown");
    }

    {
        auto runtime = std::make_shared<selenite::Runtime>();
        runtime->start();
        verify_shard_threads(*runtime, 1, "single default worker pool");
        std::string error;
        check(runtime->configure_io_threads_auto(&error), "direct auto configure");
        check_workers(*runtime, auto_workers, "direct auto workers");
        runtime->shutdown(nullptr);
    }

    if (budget <= selenite::k_max_io_workers)
    {
        auto runtime = std::make_shared<selenite::Runtime>();
        std::string error;
        check(runtime->configure_io_threads(budget, &error), "configure budget-spanning io workers");
        check(runtime->configure_cpu_threads(2, &error), "configure clamped cpu workers");
        selenite::RuntimeStats clamped = runtime->stats();
        check(clamped.cpu_workers_requested == 2, "stats report requested cpu workers");
        check(clamped.cpu_workers == 0, "cpu workers clamp to zero when io workers and reserve consume budget");
        check(clamped.cpu_force == false, "default clamping does not force oversubscription");
        check(runtime->configure_cpu_force(true, &error), "enable cpu force");
        selenite::RuntimeStats forced = runtime->stats();
        check(forced.cpu_workers_requested == 2, "forced stats keep requested cpu workers");
        check(forced.cpu_workers == 2, "cpu force bypasses budget clamp");
        check(forced.cpu_force == true, "stats report cpu force");
        check(runtime->configure_io_threads(1, &error), "restore io workers with force enabled");
        check(runtime->stats().cpu_workers == 2, "forced cpu workers survive io resize");
        check(runtime->configure_cpu_force(false, &error), "disable cpu force");
        const std::size_t expected_after = selenite::resolve_budget_cpu_workers(2, runtime->cpu_budget(), 1);
        check(runtime->stats().cpu_workers == expected_after, "removing force reapplies budget clamp");
    }

    {
        auto runtime = std::make_shared<selenite::Runtime>();
        std::string error;
        check(runtime->configure_cpu_threads(2, &error), "configure cpu workers before start");
        check(runtime->cpu_worker_count() == selenite::resolve_budget_cpu_workers(2, budget, 1), "cpu worker count reflects budget clamp");
        check(runtime->stats().cpu_workers == runtime->cpu_worker_count(), "stats report chosen cpu workers");
        check(runtime->stats().cpu_workers_requested == 2, "stats report requested cpu workers before force");
        check(runtime->cpu_pool.started() == false, "cpu pool remains lazy before first job");
        check(runtime->cpu_pool.active_worker_count() == 0, "cpu pool creates no idle threads");
        error.clear();
        check(!runtime->configure_cpu_threads(selenite::k_max_cpu_workers + 1, &error), "too many cpu workers rejected");
        check(!error.empty(), "too many cpu workers error present");
        error.clear();
        check(!runtime->configure_cpu_threads(std::string("bogus"), &error), "invalid cpu override rejected");
        check(!error.empty(), "invalid cpu override error present");
        check(runtime->configure_cpu_threads(std::string("off"), &error), "cpu off override accepted");
        check(runtime->cpu_worker_count() == 0, "cpu off sets zero workers");
        check(runtime->configure_cpu_threads_auto(&error), "direct cpu auto configure");
        check(runtime->cpu_worker_count() == selenite::resolve_auto_cpu_workers(runtime->cpu_budget()), "cpu auto matches resolver");
        check(runtime->configure_cpu_threads(2, true, &error), "restore forced cpu workers before start");
        check(runtime->cpu_worker_count() == 2, "forced cpu workers configured before start");
        runtime->start();

        std::atomic<int> counter{ 0 };
        std::promise<void> ran;
        auto future = ran.get_future();
        auto job = std::make_unique<FunctionJob>([&counter, &ran]() {
            counter.fetch_add(1);
            ran.set_value();
        });
        check(runtime->cpu_pool.submit(job), "submit cpu job");
        check(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "cpu job completed");
        check(counter.load() == 1, "cpu job ran once");
        check(runtime->cpu_pool.started(), "cpu pool started lazily on first job");
        check(runtime->cpu_pool.active_worker_count() == 2, "cpu pool started configured threads");
        error.clear();
        check(!runtime->configure_cpu_threads(1, &error), "cpu resize rejected while pool running");
        check(!error.empty(), "cpu resize busy error present");
        runtime->shutdown(nullptr);
        check(runtime->cpu_pool.active_worker_count() == 0, "cpu pool joined on runtime shutdown");
    }

    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(!pool.enabled(), "standalone cpu pool disabled by default");
        auto rejected = std::make_unique<FunctionJob>([]() {});
        check(!pool.submit(rejected), "disabled cpu pool rejects jobs");
        check(pool.configure_workers(1, &error), "configure standalone cpu pool");
        check(!pool.admit_job(1024, 1, 4, 16384), "admission rejects small jobs");
        check(pool.diagnostics().inline_fallbacks == 1, "small job increments inline fallback counter");
        check(!pool.admit_job(32768, 2, 4, 16384), "admission prefers shard-local with enough io parallelism");
        check(pool.diagnostics().inline_fallbacks == 2, "parallel-shard fallback increments inline fallback counter");
        check(pool.admit_job(32768, 1, 4, 16384), "admission accepts large job with spare shard budget");

        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool gate_started = false;
        bool release_gate = false;
        std::promise<void> gate_promise;
        auto gate_future = gate_promise.get_future();
        auto gate = std::make_unique<FunctionJob>([&]() {
            {
                std::lock_guard<std::mutex> lock(gate_mutex);
                gate_started = true;
            }
            gate_promise.set_value();
            std::unique_lock<std::mutex> lock(gate_mutex);
            gate_cv.wait(lock, [&]() { return release_gate; });
        });
        check(pool.submit(gate), "submit blocking job");
        check(
            wait_for([&]() {
                std::lock_guard<std::mutex> lock(gate_mutex);
                return gate_started;
            }),
            "blocking job started");

        std::atomic<bool> cancelled_job_ran{ false };
        auto cancel = std::make_shared<selenite::RuntimeCpuCancel>();
        auto cancelled_job = std::make_unique<FunctionJob>([&]() { cancelled_job_ran.store(true); });
        check(pool.submit(cancelled_job, cancel), "submit cancellable queued job");
        cancel->cancel();
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            release_gate = true;
        }
        gate_cv.notify_all();
        check(gate_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "blocking job released");
        std::promise<void> marker_promise;
        auto marker_future = marker_promise.get_future();
        auto marker = std::make_unique<FunctionJob>([&marker_promise]() { marker_promise.set_value(); });
        check(pool.submit(marker), "submit marker job");
        check(marker_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "marker job completed");
        check(!cancelled_job_ran.load(), "cancelled queued job did not run");
        const selenite::RuntimeCpuPoolDiagnostics diag = pool.diagnostics();
        check(diag.submissions >= 3, "pool diagnostics count submissions");
        check(diag.queue_waits >= 1, "pool diagnostics count queued jobs that waited");
        check(diag.cancellations >= 1, "pool diagnostics count cancelled jobs");
        check(diag.requested_workers == 1 && diag.effective_workers == 1, "standalone pool diagnostics report workers");

        std::promise<void> running_promise;
        auto running_future = running_promise.get_future();
        std::mutex wait_mutex;
        std::condition_variable wait_cv;
        bool running_release = false;
        std::atomic<bool> running_finished{ false };
        auto running = std::make_unique<FunctionJob>([&]() {
            running_promise.set_value();
            std::unique_lock<std::mutex> lock(wait_mutex);
            wait_cv.wait(lock, [&]() { return running_release; });
            running_finished.store(true);
        });
        check(pool.submit(running), "submit in-flight job");
        check(running_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "in-flight job started");
        std::atomic<bool> queued_ran{ false };
        auto queued = std::make_unique<FunctionJob>([&]() { queued_ran.store(true); });
        check(pool.submit(queued), "submit queued job before shutdown");
        std::atomic<bool> shutdown_done{ false };
        std::thread stopper([&]() {
            pool.shutdown();
            shutdown_done.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        check(!shutdown_done.load(), "shutdown waits for in-flight job");
        {
            std::lock_guard<std::mutex> lock(wait_mutex);
            running_release = true;
        }
        wait_cv.notify_all();
        stopper.join();
        check(shutdown_done.load(), "shutdown completed after in-flight job");
        check(running_finished.load(), "in-flight job finished before shutdown returned");
        check(!queued_ran.load(), "queued job cancelled during shutdown");
        check(pool.active_worker_count() == 0, "shutdown joins all cpu workers");
        check(!pool.started(), "cpu pool not started after shutdown");
        check(pool.stopping(), "cpu pool remains stopped after shutdown");
        auto late = std::make_unique<FunctionJob>([]() {});
        check(!pool.submit(late), "shut down cpu pool rejects jobs");
    }

    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(pool.configure_workers(1, &error), "configure queue limit pool");
        std::mutex gate_mutex;
        std::condition_variable gate_cv;
        bool gate_started = false;
        bool release_gate = false;
        auto gate = std::make_unique<FunctionJob>([&]() {
            {
                std::lock_guard<std::mutex> lock(gate_mutex);
                gate_started = true;
            }
            std::unique_lock<std::mutex> lock(gate_mutex);
            gate_cv.wait(lock, [&]() { return release_gate; });
        });
        check(pool.submit(gate), "submit queue limit blocking job");
        check(
            wait_for([&]() {
                std::lock_guard<std::mutex> lock(gate_mutex);
                return gate_started;
            }),
            "queue limit blocking job started");
        const std::size_t limit = pool.max_queue_depth();
        std::vector<std::unique_ptr<FunctionJob>> queued;
        queued.reserve(limit);
        for (std::size_t index = 0; index < limit; ++index)
        {
            auto job = std::make_unique<FunctionJob>([]() {});
            check(pool.submit(job), "submit queued job up to limit");
            queued.push_back(std::move(job));
        }
        auto overflow_job = std::make_unique<FunctionJob>([]() {});
        check(!pool.submit(overflow_job), "submit rejects job when queue limit reached");
        check(pool.diagnostics().rejected_jobs == 1, "queue limit rejection increments rejected counter");
        check(!pool.admit_job(32768, 1, 8, 16384), "admission rejects when queue limit reached");
        check(pool.diagnostics().rejected_jobs == 2, "admission queue rejection increments rejected counter");
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            release_gate = true;
        }
        gate_cv.notify_all();
        pool.shutdown();
    }

    {
        selenite::RuntimeCpuPool pool;
        std::string error;
        check(pool.configure_workers(1, &error), "configure cooperative cancel pool");
        auto token = std::make_shared<selenite::RuntimeCpuCancel>();
        std::atomic<bool> started{ false };
        std::atomic<bool> observed{ false };
        auto job = std::make_unique<FunctionJob>([&]() {
            started.store(true);
            while (!token->is_cancelled())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            observed.store(true);
        });
        check(pool.submit(job, token), "submit cooperatively cancellable job");
        check(wait_for([&]() { return started.load(); }), "cooperative job started");
        token->cancel();
        check(wait_for([&]() { return observed.load(); }), "running job observed cancellation");
        pool.shutdown();
    }

    for (int iteration = 0; iteration < 10; ++iteration)
    {
        auto runtime = std::make_shared<selenite::Runtime>();
        std::string error;
        check(runtime->configure_cpu_threads(2, true, &error), "repeated cycle configure cpu pool");
        runtime->start();
        std::promise<void> ran;
        auto future = ran.get_future();
        auto job = std::make_unique<FunctionJob>([&ran]() { ran.set_value(); });
        check(runtime->cpu_pool.submit(job), "repeated cycle submit cpu job");
        check(future.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "repeated cycle job completed");
        runtime->shutdown(nullptr);
        check(runtime->cpu_pool.active_worker_count() == 0, "repeated cycle cpu pool joined");
    }

    if (failures != 0)
    {
        std::printf("runtime_io_pool: %d failures\n", failures);
        return 1;
    }
    std::printf("runtime_io_pool: ok (budget=%zu auto=%zu)\n", budget, auto_workers);
    return 0;
}
