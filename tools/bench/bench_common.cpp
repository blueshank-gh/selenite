#if defined(__linux__) && !defined(_GNU_SOURCE)
    #define _GNU_SOURCE
#endif

#include "bench_common.hpp"

#include "dyn_sol/dyn_sol.hpp"
#include "selenite_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
    #include <windows.h>
    #include <psapi.h>
#else
    #if defined(__linux__)
        #include <sched.h>
        #include <unistd.h>
    #endif
    #include <sys/resource.h>
    #include <time.h>
#endif

namespace
{
    std::atomic<std::uint64_t> g_allocations{ 0 };

    void* allocate_plain(std::size_t size)
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
        return std::malloc(size == 0 ? 1 : size);
    }

    void* allocate_aligned(std::size_t size, std::align_val_t alignment)
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
        std::size_t align = static_cast<std::size_t>(alignment);
        std::size_t effective = size == 0 ? 1 : size;
#if defined(_WIN32)
        return _aligned_malloc(effective, align);
#else
        void* pointer = nullptr;
        if (posix_memalign(&pointer, align, effective) != 0)
        {
            return nullptr;
        }
        return pointer;
#endif
    }

    void free_aligned(void* pointer) noexcept
    {
#if defined(_WIN32)
        _aligned_free(pointer);
#else
        std::free(pointer);
#endif
    }

    int bench_lua_gettop(lua_State*)
    {
        return 0;
    }

    void bench_lua_settop(lua_State*, int)
    {
    }

    void bench_lua_pushstring(lua_State*, const char*)
    {
    }

    void bench_lua_pushlightuserdata(lua_State*, void*)
    {
    }

    void bench_lua_rawset(lua_State*, int)
    {
    }

    void bench_lua_getfield(lua_State*, int, const char*)
    {
    }
}

void* operator new(std::size_t size)
{
    void* pointer = allocate_plain(size);
    if (pointer == nullptr)
    {
        throw std::bad_alloc();
    }
    return pointer;
}

void* operator new[](std::size_t size)
{
    void* pointer = allocate_plain(size);
    if (pointer == nullptr)
    {
        throw std::bad_alloc();
    }
    return pointer;
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    return allocate_plain(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept
{
    return allocate_plain(size);
}

void operator delete(void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, const std::nothrow_t&) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, const std::nothrow_t&) noexcept
{
    std::free(pointer);
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
    void* pointer = allocate_aligned(size, alignment);
    if (pointer == nullptr)
    {
        throw std::bad_alloc();
    }
    return pointer;
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    void* pointer = allocate_aligned(size, alignment);
    if (pointer == nullptr)
    {
        throw std::bad_alloc();
    }
    return pointer;
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return allocate_aligned(size, alignment);
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return allocate_aligned(size, alignment);
}

void operator delete(void* pointer, std::align_val_t) noexcept
{
    free_aligned(pointer);
}

void operator delete[](void* pointer, std::align_val_t) noexcept
{
    free_aligned(pointer);
}

void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept
{
    free_aligned(pointer);
}

void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept
{
    free_aligned(pointer);
}

void operator delete(void* pointer, std::align_val_t, const std::nothrow_t&) noexcept
{
    free_aligned(pointer);
}

void operator delete[](void* pointer, std::align_val_t, const std::nothrow_t&) noexcept
{
    free_aligned(pointer);
}

namespace selenite_bench
{
    void LatencyRecorder::reserve(std::size_t count)
    {
        samples_ns.reserve(count);
    }

    void LatencyRecorder::add_ns(std::uint64_t value)
    {
        samples_ns.push_back(value);
    }

    std::vector<double> LatencyRecorder::percentiles_us()
    {
        std::vector<double> out(3, 0.0);
        if (samples_ns.empty())
        {
            return out;
        }
        std::sort(samples_ns.begin(), samples_ns.end());
        const std::size_t count = samples_ns.size();
        const double quantiles[3] = { 0.50, 0.95, 0.99 };
        for (int i = 0; i < 3; ++i)
        {
            const double rank = std::ceil(quantiles[i] * static_cast<double>(count));
            std::size_t index = rank <= 1.0 ? 0 : static_cast<std::size_t>(rank) - 1;
            if (index >= count)
            {
                index = count - 1;
            }
            out[static_cast<std::size_t>(i)] = static_cast<double>(samples_ns[index]) / 1000.0;
        }
        return out;
    }

    bool apply_cpu_budget(int budget, std::string& error)
    {
        if (budget <= 0)
        {
            return true;
        }
#if defined(_WIN32)
        DWORD_PTR process_mask = 0;
        DWORD_PTR system_mask = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask))
        {
            error = "GetProcessAffinityMask failed";
            return false;
        }
        const DWORD_PTR available = process_mask != 0 ? process_mask : system_mask;
        DWORD_PTR selected = 0;
        int count = 0;
        for (unsigned int bit = 0; bit < sizeof(DWORD_PTR) * 8 && count < budget; ++bit)
        {
            const DWORD_PTR value = static_cast<DWORD_PTR>(1) << bit;
            if ((available & value) != 0)
            {
                selected |= value;
                ++count;
            }
        }
        if (count == 0)
        {
            error = "no processors available for affinity mask";
            return false;
        }
        if (!SetProcessAffinityMask(GetCurrentProcess(), selected))
        {
            error = "SetProcessAffinityMask failed";
            return false;
        }
        return true;
#elif defined(__linux__)
        cpu_set_t available;
        CPU_ZERO(&available);
        if (sched_getaffinity(0, sizeof(available), &available) != 0)
        {
            error = "sched_getaffinity failed";
            return false;
        }
        cpu_set_t selected;
        CPU_ZERO(&selected);
        int count = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && count < budget; ++cpu)
        {
            if (CPU_ISSET(cpu, &available))
            {
                CPU_SET(cpu, &selected);
                ++count;
            }
        }
        if (count == 0)
        {
            error = "no processors available for affinity mask";
            return false;
        }
        if (sched_setaffinity(0, sizeof(selected), &selected) != 0)
        {
            error = "sched_setaffinity failed";
            return false;
        }
        return true;
#else
        (void)budget;
        error = "cpu affinity is unsupported on this platform";
        return false;
#endif
    }

    std::uint64_t steady_now_ns()
    {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    }

    std::uint64_t process_cpu_time_ns()
    {
#if defined(_WIN32)
        FILETIME creation{};
        FILETIME exit_time{};
        FILETIME kernel{};
        FILETIME user{};
        if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user))
        {
            return 0;
        }
        ULARGE_INTEGER kernel_value{};
        ULARGE_INTEGER user_value{};
        kernel_value.LowPart = kernel.dwLowDateTime;
        kernel_value.HighPart = kernel.dwHighDateTime;
        user_value.LowPart = user.dwLowDateTime;
        user_value.HighPart = user.dwHighDateTime;
        return (kernel_value.QuadPart + user_value.QuadPart) * 100ull;
#else
        timespec value{};
        if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value) != 0)
        {
            return 0;
        }
        return static_cast<std::uint64_t>(value.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(value.tv_nsec);
#endif
    }

    std::uint64_t allocation_count()
    {
        return g_allocations.load(std::memory_order_relaxed);
    }

    void reset_allocations()
    {
        g_allocations.store(0, std::memory_order_relaxed);
    }

    double current_rss_mb()
    {
#if defined(_WIN32)
        PROCESS_MEMORY_COUNTERS counters{};
        counters.cb = sizeof(counters);
        if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        {
            return 0.0;
        }
        return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#elif defined(__linux__)
        FILE* file = std::fopen("/proc/self/statm", "r");
        if (file != nullptr)
        {
            long total_pages = 0;
            long resident_pages = 0;
            const int parsed = std::fscanf(file, "%ld %ld", &total_pages, &resident_pages);
            std::fclose(file);
            const long page_size = sysconf(_SC_PAGESIZE);
            if (parsed == 2 && page_size > 0)
            {
                return static_cast<double>(resident_pages) * static_cast<double>(page_size) / (1024.0 * 1024.0);
            }
        }
        rusage usage{};
        if (getrusage(RUSAGE_SELF, &usage) != 0)
        {
            return 0.0;
        }
        return static_cast<double>(usage.ru_maxrss) * 1024.0 / (1024.0 * 1024.0);
#else
        rusage usage{};
        if (getrusage(RUSAGE_SELF, &usage) != 0)
        {
            return 0.0;
        }
        return static_cast<double>(usage.ru_maxrss) * 1024.0 / (1024.0 * 1024.0);
#endif
    }

    WorkMark take_work_mark(selenite::Runtime* runtime)
    {
        WorkMark mark;
        mark.cpu_ns = process_cpu_time_ns();
        mark.worker_cpu_ns = runtime != nullptr ? runtime->worker_cpu_time_ns() : 0;
        mark.allocations = allocation_count();
        mark.wall_ns = steady_now_ns();
        return mark;
    }

    WorkEnd take_work_end(selenite::Runtime* runtime)
    {
        WorkEnd finish;
        finish.cpu_ns = process_cpu_time_ns();
        finish.worker_cpu_ns = runtime != nullptr ? runtime->worker_cpu_time_ns() : 0;
        finish.allocations = allocation_count();
        finish.wall_ns = steady_now_ns();
        return finish;
    }

    void finish_result(
        ScenarioResult& result, const WorkMark& start, const WorkEnd& finish, std::uint64_t ops,
        const std::vector<double>& percentile_us, std::size_t peak_queue_depth)
    {
        result.ops = ops;
        const std::uint64_t elapsed_ns = finish.wall_ns > start.wall_ns ? finish.wall_ns - start.wall_ns : 0;
        const std::uint64_t cpu_ns = finish.cpu_ns > start.cpu_ns ? finish.cpu_ns - start.cpu_ns : 0;
        const std::uint64_t worker_cpu_ns =
            finish.worker_cpu_ns > start.worker_cpu_ns ? finish.worker_cpu_ns - start.worker_cpu_ns : 0;
        const std::uint64_t allocations = finish.allocations > start.allocations ? finish.allocations - start.allocations : 0;
        result.elapsed_seconds = static_cast<double>(elapsed_ns) / 1000000000.0;
        result.ops_per_second = elapsed_ns > 0 ? static_cast<double>(ops) * 1000000000.0 / static_cast<double>(elapsed_ns) : 0.0;
        if (percentile_us.size() >= 3)
        {
            result.p50_us = percentile_us[0];
            result.p95_us = percentile_us[1];
            result.p99_us = percentile_us[2];
        }
        result.cpu_us_per_op = ops > 0 ? static_cast<double>(cpu_ns) / static_cast<double>(ops) / 1000.0 : 0.0;
        result.worker_cpu_us_per_op =
            ops > 0 ? static_cast<double>(worker_cpu_ns) / static_cast<double>(ops) / 1000.0 : 0.0;
        result.allocations_per_op = ops > 0 ? static_cast<double>(allocations) / static_cast<double>(ops) : 0.0;
        result.peak_queue_depth = peak_queue_depth;
        result.rss_mb = current_rss_mb();
    }

    void install_lua_stubs()
    {
        dyn_sol::api.lua_gettop = &bench_lua_gettop;
        dyn_sol::api.lua_settop = &bench_lua_settop;
        dyn_sol::api.lua_pushstring = &bench_lua_pushstring;
        dyn_sol::api.lua_pushlightuserdata = &bench_lua_pushlightuserdata;
        dyn_sol::api.lua_rawset = &bench_lua_rawset;
        dyn_sol::api.lua_getfield = &bench_lua_getfield;
    }

    ScenarioResult skipped_result(const std::string& name, const std::string& reason)
    {
        ScenarioResult result;
        result.name = name;
        result.skipped = true;
        result.note = "skipped: " + reason;
        result.rss_mb = current_rss_mb();
        return result;
    }

    void print_results(const std::vector<ScenarioResult>& results, bool markdown)
    {
        if (markdown)
        {
            std::printf("| Scenario | Ops | Ops/s | p50 us | p95 us | p99 us | Process CPU us/op | Worker CPU us/op | Alloc/op | Max queue | RSS MB | Notes |\n");
            std::printf("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |\n");
            for (const ScenarioResult& result : results)
            {
                std::printf(
                    "| %s | %llu | %.1f | %.1f | %.1f | %.1f | %.2f | %.2f | %.2f | %llu | %.1f | %s |\n", result.name.c_str(),
                    static_cast<unsigned long long>(result.ops), result.ops_per_second, result.p50_us, result.p95_us, result.p99_us,
                    result.cpu_us_per_op, result.worker_cpu_us_per_op, result.allocations_per_op,
                    static_cast<unsigned long long>(result.peak_queue_depth), result.rss_mb, result.note.c_str());
            }
            return;
        }
        std::printf(
            "%-24s %10s %12s %10s %10s %10s %12s %12s %10s %10s %8s  %s\n", "scenario", "ops", "ops/s", "p50_us", "p95_us",
            "p99_us", "proc_cpu_us", "worker_cpu_us", "alloc/op", "max_queue", "rss_mb", "notes");
        for (const ScenarioResult& result : results)
        {
            std::printf(
                "%-24s %10llu %12.1f %10.1f %10.1f %10.1f %12.2f %12.2f %10.2f %10llu %8.1f  %s\n", result.name.c_str(),
                static_cast<unsigned long long>(result.ops), result.ops_per_second, result.p50_us, result.p95_us, result.p99_us,
                result.cpu_us_per_op, result.worker_cpu_us_per_op, result.allocations_per_op,
                static_cast<unsigned long long>(result.peak_queue_depth), result.rss_mb, result.note.c_str());
        }
    }
}
