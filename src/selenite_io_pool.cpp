#if defined(__linux__) && !defined(_GNU_SOURCE)
    #define _GNU_SOURCE
#endif

#include "selenite_io_pool.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

#if defined(_WIN32)
    #include <windows.h>
#elif defined(__linux__)
    #include <pthread.h>
    #include <sched.h>
    #include <time.h>
    #include <unistd.h>
#endif

namespace selenite
{
    namespace
    {
        std::uint64_t thread_cpu_time_ns(const std::thread& worker)
        {
#if defined(_WIN32)
            if (!worker.joinable())
            {
                return 0;
            }
            FILETIME creation{};
            FILETIME exit_time{};
            FILETIME kernel{};
            FILETIME user{};
            std::thread& mutable_worker = const_cast<std::thread&>(worker);
            if (!GetThreadTimes(reinterpret_cast<HANDLE>(mutable_worker.native_handle()), &creation, &exit_time, &kernel, &user))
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
#elif defined(__linux__)
            if (!worker.joinable())
            {
                return 0;
            }
            clockid_t clock_id{};
            std::thread& mutable_worker = const_cast<std::thread&>(worker);
            if (pthread_getcpuclockid(mutable_worker.native_handle(), &clock_id) != 0)
            {
                return 0;
            }
            timespec value{};
            if (clock_gettime(clock_id, &value) != 0)
            {
                return 0;
            }
            return static_cast<std::uint64_t>(value.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(value.tv_nsec);
#else
            (void)worker;
            return 0;
#endif
        }

#if defined(__linux__)
        bool read_first_line(const std::string& path, std::string& out)
        {
            std::FILE* file = std::fopen(path.c_str(), "rb");
            if (file == nullptr)
            {
                return false;
            }
            char buffer[4096];
            const char* line = std::fgets(buffer, sizeof(buffer), file);
            std::fclose(file);
            if (line == nullptr)
            {
                out.clear();
                return false;
            }
            std::size_t length = std::strlen(buffer);
            while (length > 0 && (buffer[length - 1] == '\n' || buffer[length - 1] == '\r'))
            {
                --length;
            }
            out.assign(buffer, length);
            return !out.empty();
        }

        std::size_t cpus_from_quota(long long quota, long long period)
        {
            if (quota <= 0 || period <= 0)
            {
                return 0;
            }
            const long long cpus = quota / period;
            return static_cast<std::size_t>(cpus > 0 ? cpus : 1);
        }

        bool parse_cpu_max(const std::string& line, std::size_t& out)
        {
            const char* cursor = line.c_str();
            while (*cursor == ' ' || *cursor == '\t')
            {
                ++cursor;
            }
            const char* token_end = cursor;
            while (*token_end != '\0' && *token_end != ' ' && *token_end != '\t')
            {
                ++token_end;
            }
            if (token_end == cursor)
            {
                return false;
            }
            const std::string quota_text(cursor, token_end);
            char* period_end = nullptr;
            const long long period = std::strtoll(token_end, &period_end, 10);
            if (period_end == token_end || period <= 0)
            {
                return false;
            }
            if (quota_text == "max")
            {
                return false;
            }
            char* end = nullptr;
            const long long quota = std::strtoll(quota_text.c_str(), &end, 10);
            if (end == quota_text.c_str() || (end != nullptr && *end != '\0'))
            {
                return false;
            }
            const std::size_t cpus = cpus_from_quota(quota, period);
            if (cpus == 0)
            {
                return false;
            }
            out = out == 0 ? cpus : std::min(out, cpus);
            return true;
        }

        bool parse_cgroup_v1_pair(const std::string& quota_path, const std::string& period_path, std::size_t& out)
        {
            std::string quota_text;
            std::string period_text;
            if (!read_first_line(quota_path, quota_text) || !read_first_line(period_path, period_text))
            {
                return false;
            }
            char* quota_end = nullptr;
            char* period_end = nullptr;
            const long long quota = std::strtoll(quota_text.c_str(), &quota_end, 10);
            const long long period = std::strtoll(period_text.c_str(), &period_end, 10);
            if (quota_end == quota_text.c_str() || period_end == period_text.c_str() || period <= 0 || quota <= 0)
            {
                return false;
            }
            const std::size_t cpus = cpus_from_quota(quota, period);
            if (cpus == 0)
            {
                return false;
            }
            out = out == 0 ? cpus : std::min(out, cpus);
            return true;
        }

        void walk_cgroup_parents(const std::string& mount, const std::string& relative, const std::string& file, std::size_t& out)
        {
            std::string path = relative;
            for (;;)
            {
                std::string candidate = mount;
                if (!path.empty() && path != "/")
                {
                    if (path.front() == '/')
                    {
                        candidate += path;
                    }
                    else
                    {
                        candidate += '/';
                        candidate += path;
                    }
                }
                candidate += '/';
                candidate += file;
                std::string text;
                if (read_first_line(candidate, text))
                {
                    parse_cpu_max(text, out);
                }
                if (path.empty() || path == "/")
                {
                    break;
                }
                const std::size_t slash = path.find_last_of('/');
                if (slash == std::string::npos || slash == 0)
                {
                    path.clear();
                }
                else
                {
                    path.erase(slash);
                }
            }
        }

        void walk_cgroup_v1_parents(
            const std::string& mount, const std::string& relative, const std::string& quota_file, const std::string& period_file, std::size_t& out)
        {
            std::string path = relative;
            for (;;)
            {
                std::string dir = mount;
                if (!path.empty() && path != "/")
                {
                    if (path.front() == '/')
                    {
                        dir += path;
                    }
                    else
                    {
                        dir += '/';
                        dir += path;
                    }
                }
                parse_cgroup_v1_pair(dir + '/' + quota_file, dir + '/' + period_file, out);
                if (path.empty() || path == "/")
                {
                    break;
                }
                const std::size_t slash = path.find_last_of('/');
                if (slash == std::string::npos || slash == 0)
                {
                    path.clear();
                }
                else
                {
                    path.erase(slash);
                }
            }
        }

        std::size_t detect_linux_cgroup_cpus()
        {
            std::string cgroup_v2_path;
            std::string cgroup_v1_cpu_path;
            bool has_v1_cpu = false;
            std::FILE* file = std::fopen("/proc/self/cgroup", "rb");
            if (file != nullptr)
            {
                char buffer[8192];
                while (std::fgets(buffer, sizeof(buffer), file) != nullptr)
                {
                    std::string_view line(buffer, std::strlen(buffer));
                    while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                    {
                        line.remove_suffix(1);
                    }
                    const std::size_t first_colon = line.find(':');
                    if (first_colon == std::string_view::npos)
                    {
                        continue;
                    }
                    const std::size_t second_colon = line.find(':', first_colon + 1);
                    if (second_colon == std::string_view::npos)
                    {
                        continue;
                    }
                    const std::string_view hierarchy = line.substr(0, first_colon);
                    const std::string_view controllers = line.substr(first_colon + 1, second_colon - first_colon - 1);
                    const std::string_view path = line.substr(second_colon + 1);
                    if (hierarchy == "0" && controllers.empty())
                    {
                        cgroup_v2_path.assign(path.data(), path.size());
                    }
                    if (!has_v1_cpu)
                    {
                        std::size_t start = 0;
                        for (;;)
                        {
                            const std::size_t comma = controllers.find(',', start);
                            const std::size_t end = comma == std::string_view::npos ? controllers.size() : comma;
                            if (controllers.substr(start, end - start) == "cpu")
                            {
                                has_v1_cpu = true;
                                cgroup_v1_cpu_path.assign(path.data(), path.size());
                                break;
                            }
                            if (comma == std::string_view::npos)
                            {
                                break;
                            }
                            start = comma + 1;
                        }
                    }
                }
                std::fclose(file);
            }

            std::size_t budget = 0;
            walk_cgroup_parents("/sys/fs/cgroup", cgroup_v2_path, "cpu.max", budget);
            if (has_v1_cpu)
            {
                walk_cgroup_v1_parents("/sys/fs/cgroup/cpu", cgroup_v1_cpu_path, "cpu.cfs_quota_us", "cpu.cfs_period_us", budget);
                walk_cgroup_v1_parents("/sys/fs/cgroup/cpu,cpuacct", cgroup_v1_cpu_path, "cpu.cfs_quota_us", "cpu.cfs_period_us", budget);
            }
            parse_cgroup_v1_pair("/sys/fs/cgroup/cpu/cpu.cfs_quota_us", "/sys/fs/cgroup/cpu/cpu.cfs_period_us", budget);
            parse_cgroup_v1_pair("/sys/fs/cgroup/cpu,cpuacct/cpu.cfs_quota_us", "/sys/fs/cgroup/cpu,cpuacct/cpu.cfs_period_us", budget);
            return budget;
        }
#endif

#if defined(_WIN32)
        std::size_t popcount_mask(DWORD_PTR mask)
        {
            std::size_t count = 0;
            while (mask != 0)
            {
                mask &= mask - 1;
                ++count;
            }
            return count;
        }
#endif
    } // namespace

    std::size_t detect_cpu_budget()
    {
#if defined(_WIN32)
        DWORD_PTR process_mask = 0;
        DWORD_PTR system_mask = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask))
        {
            const std::size_t affinity = popcount_mask(process_mask != 0 ? process_mask : system_mask);
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            const std::size_t processors = info.dwNumberOfProcessors;
            if (affinity != 0)
            {
                return processors != 0 ? std::min(affinity, processors) : affinity;
            }
            if (processors != 0)
            {
                return processors;
            }
        }
        else
        {
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            if (info.dwNumberOfProcessors != 0)
            {
                return info.dwNumberOfProcessors;
            }
        }
        const unsigned int fallback = std::thread::hardware_concurrency();
        return fallback != 0 ? fallback : 1;
#elif defined(__linux__)
        std::size_t affinity = 0;
        cpu_set_t set;
        CPU_ZERO(&set);
        if (sched_getaffinity(0, sizeof(set), &set) == 0)
        {
            affinity = static_cast<std::size_t>(CPU_COUNT(&set));
        }
        const std::size_t cgroup = detect_linux_cgroup_cpus();
        if (affinity != 0 && cgroup != 0)
        {
            return std::min(affinity, cgroup);
        }
        if (affinity != 0)
        {
            return affinity;
        }
        if (cgroup != 0)
        {
            return cgroup;
        }
        const unsigned int fallback = std::thread::hardware_concurrency();
        return fallback != 0 ? fallback : 1;
#else
        const unsigned int fallback = std::thread::hardware_concurrency();
        return fallback != 0 ? fallback : 1;
#endif
    }

    std::size_t resolve_auto_io_workers(std::size_t cpu_budget)
    {
        if (cpu_budget <= 1)
        {
            return 0;
        }
        if (cpu_budget <= 2)
        {
            return 1;
        }
        std::size_t workers = cpu_budget / 2;
        if (workers < 1)
        {
            workers = 1;
        }
        if (workers > 8)
        {
            workers = 8;
        }
        return workers;
    }

    std::size_t resolve_auto_cpu_workers(std::size_t cpu_budget)
    {
        return resolve_auto_cpu_workers(cpu_budget, 1);
    }

    std::size_t resolve_auto_cpu_workers(std::size_t cpu_budget, std::size_t io_workers)
    {
        if (cpu_budget < 4)
        {
            return 0;
        }
        if (io_workers > 0 && io_workers * 2 >= cpu_budget)
        {
            return 0;
        }
        std::size_t workers = cpu_budget / 2;
        if (io_workers + 1 < cpu_budget)
        {
            const std::size_t spare = cpu_budget - io_workers - 1;
            if (workers > spare)
            {
                workers = spare;
            }
        }
        else
        {
            return 0;
        }
        if (workers < 1)
        {
            workers = 1;
        }
        if (workers > 4)
        {
            workers = 4;
        }
        return workers;
    }

    std::size_t resolve_budget_cpu_workers(std::size_t requested, std::size_t cpu_budget, std::size_t io_workers)
    {
        if (requested == 0)
        {
            return 0;
        }
        if (cpu_budget == 0)
        {
            return requested;
        }
        const std::size_t reserved = io_workers + k_cpu_owner_reserve;
        if (reserved >= cpu_budget)
        {
            return 0;
        }
        const std::size_t available = cpu_budget - reserved;
        return std::min(requested, available);
    }

    RuntimeCpuPool::RuntimeCpuPool() = default;

    RuntimeCpuPool::~RuntimeCpuPool()
    {
        shutdown();
    }

    bool RuntimeCpuPool::configure_workers_internal(
        std::size_t requested, std::size_t effective, std::size_t cpu_budget, bool force, std::string* error)
    {
        if (requested > k_max_cpu_workers)
        {
            if (error != nullptr)
            {
                *error = "cpu_threads must be between 0 and " + std::to_string(k_max_cpu_workers);
            }
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_)
        {
            if (error != nullptr)
            {
                *error = "cpu pool is shut down";
            }
            return false;
        }
        if (started_ && configured_workers_ != effective)
        {
            if (error != nullptr)
            {
                *error = "cpu_threads cannot be changed while the cpu pool is running";
            }
            return false;
        }
        requested_workers_ = requested;
        configured_workers_ = effective;
        cpu_budget_ = cpu_budget;
        force_ = force;
        enabled_.store(effective > 0, std::memory_order_relaxed);
        return true;
    }

    bool RuntimeCpuPool::configure_workers(std::size_t count, std::string* error)
    {
        return configure_workers_internal(count, count, 0, false, error);
    }

    bool RuntimeCpuPool::configure_workers_budgeted(
        std::size_t requested, std::size_t cpu_budget, std::size_t io_workers, bool force, std::string* error)
    {
        if (requested > k_max_cpu_workers)
        {
            if (error != nullptr)
            {
                *error = "cpu_threads must be between 0 and " + std::to_string(k_max_cpu_workers);
            }
            return false;
        }
        const std::size_t effective = force ? requested : resolve_budget_cpu_workers(requested, cpu_budget, io_workers);
        return configure_workers_internal(requested, effective, cpu_budget, force, error);
    }

    bool RuntimeCpuPool::configure_auto(std::size_t cpu_budget, std::size_t io_workers, std::string* error)
    {
        const std::size_t requested = resolve_auto_cpu_workers(cpu_budget, io_workers);
        const std::size_t effective = resolve_budget_cpu_workers(requested, cpu_budget, io_workers);
        return configure_workers_internal(requested, effective, cpu_budget, false, error);
    }

    bool RuntimeCpuPool::reconfigure_budget_locked(std::size_t cpu_budget, std::size_t io_workers, bool force, std::string* error)
    {
        const std::size_t effective = force ? requested_workers_ : resolve_budget_cpu_workers(requested_workers_, cpu_budget, io_workers);
        if (started_ && configured_workers_ != effective)
        {
            if (error != nullptr)
            {
                *error = "cpu_threads cannot be changed while the cpu pool is running";
            }
            return false;
        }
        configured_workers_ = effective;
        cpu_budget_ = cpu_budget;
        force_ = force;
        enabled_.store(effective > 0, std::memory_order_relaxed);
        return true;
    }

    bool RuntimeCpuPool::reconfigure_force(bool force, std::size_t cpu_budget, std::size_t io_workers, std::string* error)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_)
        {
            if (error != nullptr)
            {
                *error = "cpu pool is shut down";
            }
            return false;
        }
        return reconfigure_budget_locked(cpu_budget, io_workers, force, error);
    }

    bool RuntimeCpuPool::reapply_budget(std::size_t cpu_budget, std::size_t io_workers, std::string* error)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_)
        {
            if (error != nullptr)
            {
                *error = "cpu pool is shut down";
            }
            return false;
        }
        return reconfigure_budget_locked(cpu_budget, io_workers, force_, error);
    }

    bool RuntimeCpuPool::submit_base(std::unique_ptr<RuntimeCpuJob>& job, std::shared_ptr<RuntimeCpuCancel> cancel)
    {
        if (!job)
        {
            return false;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopping_ || configured_workers_ == 0)
        {
            if (stopping_)
            {
                rejected_jobs_.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        if (jobs_.size() >= std::max<std::size_t>(8, configured_workers_ * 4))
        {
            rejected_jobs_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (!started_)
        {
            started_ = true;
            workers_.reserve(configured_workers_);
            try
            {
                for (std::size_t index = 0; index < configured_workers_; ++index)
                {
                    workers_.emplace_back([this]() { worker_loop(); });
                }
            }
            catch (...)
            {
                stopping_ = true;
                cv_.notify_all();
                std::vector<std::thread> failed = std::move(workers_);
                lock.unlock();
                for (std::thread& thread : failed)
                {
                    if (thread.joinable())
                    {
                        thread.join();
                    }
                }
                lock.lock();
                stopping_ = false;
                started_ = false;
                configured_workers_ = 0;
                enabled_.store(false, std::memory_order_relaxed);
                return false;
            }
        }
        if (busy_jobs_.load(std::memory_order_relaxed) >= configured_workers_ || !jobs_.empty())
        {
            queue_waits_.fetch_add(1, std::memory_order_relaxed);
        }
        Entry entry;
        entry.job = std::move(job);
        entry.cancel = std::move(cancel);
        jobs_.push_back(std::move(entry));
        submissions_.fetch_add(1, std::memory_order_relaxed);
        cv_.notify_one();
        return true;
    }

    void RuntimeCpuPool::shutdown()
    {
        std::vector<std::thread> joining;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            enabled_.store(false, std::memory_order_relaxed);
            if (!jobs_.empty())
            {
                for (Entry& entry : jobs_)
                {
                    if (entry.cancel)
                    {
                        entry.cancel->cancel();
                    }
                    cancellations_.fetch_add(1, std::memory_order_relaxed);
                }
                jobs_.clear();
            }
            if (workers_.empty())
            {
                started_ = false;
                return;
            }
            joining.swap(workers_);
        }
        cv_.notify_all();
        for (std::thread& thread : joining)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            started_ = false;
        }
    }

    bool RuntimeCpuPool::started() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return started_;
    }

    bool RuntimeCpuPool::stopping() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopping_;
    }

    bool RuntimeCpuPool::enabled() const
    {
        return enabled_.load(std::memory_order_relaxed);
    }

    std::size_t RuntimeCpuPool::configured_workers() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return configured_workers_;
    }

    std::size_t RuntimeCpuPool::requested_workers() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return requested_workers_;
    }

    std::size_t RuntimeCpuPool::active_worker_count() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return workers_.size();
    }

    std::size_t RuntimeCpuPool::cpu_budget() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return cpu_budget_;
    }

    bool RuntimeCpuPool::force_enabled() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return force_;
    }

    std::size_t RuntimeCpuPool::pending_jobs() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return jobs_.size();
    }

    std::size_t RuntimeCpuPool::max_queue_depth() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::max<std::size_t>(8, configured_workers_ * 4);
    }

    bool RuntimeCpuPool::has_spare_capacity() const
    {
        if (!enabled_.load(std::memory_order_relaxed))
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || configured_workers_ == 0)
        {
            return false;
        }
        return jobs_.empty() && busy_jobs_.load(std::memory_order_relaxed) < configured_workers_;
    }

    bool RuntimeCpuPool::admit_job(std::size_t job_bytes, std::size_t io_workers, std::size_t cpu_budget, std::size_t min_job_bytes)
    {
        if (!enabled_.load(std::memory_order_relaxed))
        {
            return false;
        }
        if (job_bytes < min_job_bytes)
        {
            inline_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (cpu_budget > 0 && io_workers > 0 && io_workers * 2 >= cpu_budget)
        {
            inline_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || configured_workers_ == 0)
        {
            rejected_jobs_.fetch_add(1, std::memory_order_relaxed);
            inline_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (jobs_.size() >= std::max<std::size_t>(8, configured_workers_ * 4))
        {
            rejected_jobs_.fetch_add(1, std::memory_order_relaxed);
            inline_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    void RuntimeCpuPool::record_inline_fallback()
    {
        inline_fallbacks_.fetch_add(1, std::memory_order_relaxed);
    }

    void RuntimeCpuPool::record_rejected_job()
    {
        rejected_jobs_.fetch_add(1, std::memory_order_relaxed);
    }

    std::uint64_t RuntimeCpuPool::worker_cpu_time_ns() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::uint64_t total = 0;
        for (const auto& worker : workers_)
        {
            total += thread_cpu_time_ns(worker);
        }
        return total;
    }

    RuntimeCpuPoolDiagnostics RuntimeCpuPool::diagnostics() const
    {
        RuntimeCpuPoolDiagnostics out;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            out.requested_workers = requested_workers_;
            out.effective_workers = configured_workers_;
            out.cpu_budget = cpu_budget_;
            out.force = force_;
            out.pending_jobs = jobs_.size();
            out.enabled = configured_workers_ > 0 && !stopping_;
            out.stopping = stopping_;
        }
        out.submissions = submissions_.load(std::memory_order_relaxed);
        out.inline_fallbacks = inline_fallbacks_.load(std::memory_order_relaxed);
        out.queue_waits = queue_waits_.load(std::memory_order_relaxed);
        out.cancellations = cancellations_.load(std::memory_order_relaxed);
        out.rejected_jobs = rejected_jobs_.load(std::memory_order_relaxed);
        return out;
    }

    void RuntimeCpuPool::worker_loop()
    {
        for (;;)
        {
            Entry entry;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return stopping_ || !jobs_.empty(); });
                if (stopping_)
                {
                    break;
                }
                if (jobs_.empty())
                {
                    continue;
                }
                entry = std::move(jobs_.front());
                jobs_.pop_front();
            }
            if (entry.cancel && entry.cancel->is_cancelled())
            {
                cancellations_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            busy_jobs_.fetch_add(1, std::memory_order_relaxed);
            if (entry.job)
            {
                try
                {
                    entry.job->run();
                }
                catch (...)
                {
                }
            }
            if (entry.cancel && entry.cancel->is_cancelled())
            {
                cancellations_.fetch_add(1, std::memory_order_relaxed);
            }
            busy_jobs_.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    RuntimeIoPool::RuntimeIoPool()
        : cpu_budget_(detect_cpu_budget())
    {
        shards_.push_back(std::make_unique<RuntimeIoShard>(0));
        next_shard.store(0);
    }

    RuntimeIoPool::~RuntimeIoPool()
    {
        begin_shutdown();
        release_work_guards();
        force_stop();
        join_threads();
    }

    asio::io_context& RuntimeIoPool::primary_io()
    {
        return shards_.front()->io;
    }

    std::size_t RuntimeIoPool::worker_count() const
    {
        return worker_count_.load(std::memory_order_acquire);
    }

    bool RuntimeIoPool::inline_mode() const
    {
        return worker_count_.load(std::memory_order_acquire) == 0;
    }

    std::size_t RuntimeIoPool::poll_inline()
    {
        if (!inline_mode() || shards_.empty())
        {
            return 0;
        }
        asio::io_context& io = shards_.front()->io;
        if (io.stopped())
        {
            return 0;
        }
        try
        {
            return io.poll();
        }
        catch (...)
        {
            return 0;
        }
    }

    void RuntimeIoPool::wake_inline()
    {
        if (!inline_mode())
        {
            return;
        }
        asio::io_context* io = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ || shards_.empty())
            {
                return;
            }
            io = &shards_.front()->io;
        }
        if (io->stopped())
        {
            return;
        }
        try
        {
            asio::post(*io, []() {});
        }
        catch (...)
        {
        }
    }

    std::size_t RuntimeIoPool::cpu_budget() const
    {
        return cpu_budget_;
    }

    RuntimeIoShard& RuntimeIoPool::shard(std::size_t index)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return *shards_.at(index);
    }

    RuntimeIoShard* RuntimeIoPool::choose_shard()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shards_.empty())
        {
            return nullptr;
        }
        const std::size_t index = next_shard.fetch_add(1, std::memory_order_relaxed) % shards_.size();
        return shards_[index].get();
    }

    RuntimeIoBinding RuntimeIoPool::choose_binding()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shards_.empty())
        {
            return RuntimeIoBinding();
        }
        const std::size_t index = next_shard.fetch_add(1, std::memory_order_relaxed) % shards_.size();
        return RuntimeIoBinding(shards_[index].get());
    }

    bool RuntimeIoPool::owns_io(const asio::io_context* io) const
    {
        if (io == nullptr)
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : shards_)
        {
            if (&entry->io == io)
            {
                return true;
            }
        }
        return false;
    }

    std::vector<RuntimeIoShard*> RuntimeIoPool::shards_snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<RuntimeIoShard*> out;
        out.reserve(shards_.size());
        for (const auto& entry : shards_)
        {
            out.push_back(entry.get());
        }
        return out;
    }

    bool RuntimeIoPool::started() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return started_;
    }

    void RuntimeIoPool::set_cpu_pool(RuntimeCpuPool* pool)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cpu_pool_ = pool;
    }

    RuntimeCpuPool* RuntimeIoPool::cpu_pool() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return cpu_pool_;
    }

    std::uint64_t RuntimeIoPool::worker_cpu_time_ns() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::uint64_t total = 0;
        for (const auto& shard : shards_)
        {
            if (shard)
            {
                total += thread_cpu_time_ns(shard->thread);
            }
        }
        return total;
    }

    void RuntimeIoPool::start_shard(RuntimeIoShard& target)
    {
        if (target.thread.joinable())
        {
            return;
        }
        if (!target.work)
        {
            target.work = std::make_unique<work_guard_type>(target.io.get_executor());
        }
        {
            std::lock_guard<std::mutex> lock(done_mutex_);
            ++active_threads_;
        }
        try
        {
            RuntimeIoShard* shard_ptr = &target;
            target.thread = std::thread([this, shard_ptr]() {
                try
                {
                    shard_ptr->io.run();
                }
                catch (...)
                {
                }
                {
                    std::lock_guard<std::mutex> lock(done_mutex_);
                    if (active_threads_ > 0)
                    {
                        --active_threads_;
                    }
                }
                done_cv_.notify_all();
            });
        }
        catch (...)
        {
            target.work.reset();
            {
                std::lock_guard<std::mutex> lock(done_mutex_);
                if (active_threads_ > 0)
                {
                    --active_threads_;
                }
            }
            done_cv_.notify_all();
            throw;
        }
    }

    void RuntimeIoPool::start()
    {
        std::vector<RuntimeIoShard*> to_start;
        RuntimeIoShard* inline_primary = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (started_ || shutting_down_)
            {
                return;
            }
            started_ = true;
            if (worker_count_.load(std::memory_order_acquire) == 0)
            {
                inline_primary = shards_.empty() ? nullptr : shards_.front().get();
            }
            else
            {
                to_start.reserve(shards_.size());
                for (const auto& entry : shards_)
                {
                    to_start.push_back(entry.get());
                }
            }
        }
        if (inline_primary != nullptr)
        {
            if (!inline_primary->work)
            {
                inline_primary->work = std::make_unique<work_guard_type>(inline_primary->io.get_executor());
            }
            return;
        }
        for (RuntimeIoShard* entry : to_start)
        {
            start_shard(*entry);
        }
    }

    void RuntimeIoPool::begin_shutdown()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutting_down_ = true;
    }

    bool RuntimeIoPool::configure_workers(std::size_t count, std::string* error)
    {
        if (count > k_max_io_workers)
        {
            if (error != nullptr)
            {
                *error = "io_threads must be between 0 and " + std::to_string(k_max_io_workers);
            }
            return false;
        }
        const std::size_t desired_shards = count == 0 ? 1 : count;
        std::vector<std::unique_ptr<RuntimeIoShard>> removed;
        std::vector<RuntimeIoShard*> added;
        RuntimeIoShard* primary = nullptr;
        bool was_started = false;
        bool stop_primary = false;
        bool start_primary = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (shutting_down_)
            {
                if (error != nullptr)
                {
                    *error = "runtime is shut down";
                }
                return false;
            }
            was_started = started_;
            const std::size_t previous_count = worker_count_.load(std::memory_order_acquire);
            if (shards_.size() == desired_shards && previous_count == count)
            {
                return true;
            }
            if (shards_.size() > desired_shards)
            {
                for (std::size_t index = desired_shards; index < shards_.size(); ++index)
                {
                    if (shards_[index] && shards_[index]->bindings.load(std::memory_order_relaxed) != 0)
                    {
                        if (error != nullptr)
                        {
                            *error = "io_threads cannot be changed while transports reference removed shards";
                        }
                        return false;
                    }
                }
                removed.reserve(shards_.size() - desired_shards);
                while (shards_.size() > desired_shards)
                {
                    removed.push_back(std::move(shards_.back()));
                    shards_.pop_back();
                }
            }
            else if (shards_.size() < desired_shards)
            {
                added.reserve(desired_shards - shards_.size());
                while (shards_.size() < desired_shards)
                {
                    auto entry = std::make_unique<RuntimeIoShard>(shards_.size());
                    added.push_back(entry.get());
                    shards_.push_back(std::move(entry));
                }
            }
            primary = shards_.front().get();
            if (was_started && previous_count > 0 && count == 0)
            {
                stop_primary = true;
            }
            else if (was_started && previous_count == 0 && count > 0)
            {
                start_primary = true;
            }
            worker_count_.store(count, std::memory_order_release);
            next_shard.store(0);
        }

        for (auto& entry : removed)
        {
            if (entry->work)
            {
                entry->work->reset();
                entry->work.reset();
            }
            entry->io.stop();
            if (entry->thread.joinable())
            {
                entry->thread.join();
            }
        }
        if (stop_primary && primary != nullptr)
        {
            if (primary->work)
            {
                primary->work->reset();
                primary->work.reset();
            }
            primary->io.stop();
            if (primary->thread.joinable())
            {
                primary->thread.join();
            }
            primary->io.restart();
            if (!primary->work)
            {
                primary->work = std::make_unique<work_guard_type>(primary->io.get_executor());
            }
        }
        else if (start_primary && primary != nullptr)
        {
            if (primary->io.stopped())
            {
                primary->io.restart();
            }
            start_shard(*primary);
        }
        if (was_started)
        {
            for (RuntimeIoShard* entry : added)
            {
                start_shard(*entry);
            }
        }
        return true;
    }

    void RuntimeIoPool::release_work_guards()
    {
        const std::vector<RuntimeIoShard*> snapshot = shards_snapshot();
        for (RuntimeIoShard* entry : snapshot)
        {
            if (entry->work)
            {
                entry->work->reset();
                entry->work.reset();
            }
        }
    }

    bool RuntimeIoPool::wait_until_idle(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(done_mutex_);
        return done_cv_.wait_for(lock, timeout, [this]() { return active_threads_ == 0; });
    }

    void RuntimeIoPool::force_stop()
    {
        const std::vector<RuntimeIoShard*> snapshot = shards_snapshot();
        for (RuntimeIoShard* entry : snapshot)
        {
            entry->io.stop();
        }
    }

    void RuntimeIoPool::join_threads()
    {
        const std::vector<RuntimeIoShard*> snapshot = shards_snapshot();
        for (RuntimeIoShard* entry : snapshot)
        {
            if (entry->thread.joinable())
            {
                entry->thread.join();
            }
        }
    }
} // namespace selenite
