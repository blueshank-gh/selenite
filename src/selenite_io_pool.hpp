#pragma once

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace selenite
{
    constexpr std::size_t k_default_io_workers = 1;
    constexpr std::size_t k_max_io_workers = 64;
    constexpr std::size_t k_max_cpu_workers = 8;
    constexpr std::size_t k_cpu_owner_reserve = 1;
    constexpr std::size_t k_cpu_compress_offload_min_bytes = 8192;
    constexpr std::size_t k_cpu_decode_offload_min_bytes = 65536;
    constexpr std::size_t k_cpu_stream_offload_min_bytes = 32768;

    std::size_t detect_cpu_budget();
    std::size_t resolve_auto_io_workers(std::size_t cpu_budget);
    std::size_t resolve_auto_cpu_workers(std::size_t cpu_budget);
    std::size_t resolve_auto_cpu_workers(std::size_t cpu_budget, std::size_t io_workers);
    std::size_t resolve_budget_cpu_workers(std::size_t requested, std::size_t cpu_budget, std::size_t io_workers);

    struct RuntimeCpuPoolDiagnostics
    {
        std::size_t requested_workers = 0;
        std::size_t effective_workers = 0;
        std::size_t cpu_budget = 0;
        bool force = false;
        std::size_t submissions = 0;
        std::size_t inline_fallbacks = 0;
        std::size_t queue_waits = 0;
        std::size_t cancellations = 0;
        std::size_t rejected_jobs = 0;
        std::size_t pending_jobs = 0;
        bool enabled = false;
        bool stopping = false;
    };

    struct RuntimeCpuCancel
    {
        std::atomic<bool> cancelled{ false };

        bool is_cancelled() const
        {
            return cancelled.load(std::memory_order_relaxed);
        }

        void cancel()
        {
            cancelled.store(true, std::memory_order_relaxed);
        }
    };

    struct RuntimeCpuJob
    {
        virtual ~RuntimeCpuJob() = default;
        virtual void run() = 0;
    };

    struct RuntimeCpuPool
    {
        RuntimeCpuPool();
        ~RuntimeCpuPool();

        RuntimeCpuPool(const RuntimeCpuPool&) = delete;
        RuntimeCpuPool& operator=(const RuntimeCpuPool&) = delete;

        bool configure_workers(std::size_t count, std::string* error = nullptr);
        bool configure_workers_budgeted(
            std::size_t requested, std::size_t cpu_budget, std::size_t io_workers, bool force, std::string* error = nullptr);
        bool configure_auto(std::size_t cpu_budget, std::size_t io_workers = 1, std::string* error = nullptr);
        bool reconfigure_force(bool force, std::size_t cpu_budget, std::size_t io_workers, std::string* error = nullptr);
        bool reapply_budget(std::size_t cpu_budget, std::size_t io_workers, std::string* error = nullptr);
        bool submit_base(std::unique_ptr<RuntimeCpuJob>& job, std::shared_ptr<RuntimeCpuCancel> cancel = nullptr);

        template<typename Job, std::enable_if_t<std::is_base_of_v<RuntimeCpuJob, Job>, int> = 0>
        bool submit(std::unique_ptr<Job>& job, std::shared_ptr<RuntimeCpuCancel> cancel = nullptr)
        {
            if (!job)
            {
                return false;
            }
            std::unique_ptr<RuntimeCpuJob> base = std::move(job);
            if (!submit_base(base, std::move(cancel)))
            {
                job.reset(static_cast<Job*>(base.release()));
                return false;
            }
            return true;
        }

        void shutdown();
        bool started() const;
        bool stopping() const;
        bool enabled() const;
        std::size_t configured_workers() const;
        std::size_t requested_workers() const;
        std::size_t active_worker_count() const;
        std::size_t cpu_budget() const;
        bool force_enabled() const;
        std::size_t pending_jobs() const;
        std::size_t max_queue_depth() const;
        bool has_spare_capacity() const;
        bool admit_job(std::size_t job_bytes, std::size_t io_workers, std::size_t cpu_budget, std::size_t min_job_bytes);
        void record_inline_fallback();
        void record_rejected_job();
        RuntimeCpuPoolDiagnostics diagnostics() const;
        std::uint64_t worker_cpu_time_ns() const;

    private:
        struct Entry
        {
            std::unique_ptr<RuntimeCpuJob> job;
            std::shared_ptr<RuntimeCpuCancel> cancel;
        };

        bool configure_workers_internal(std::size_t requested, std::size_t effective, std::size_t cpu_budget, bool force, std::string* error);
        bool reconfigure_budget_locked(std::size_t cpu_budget, std::size_t io_workers, bool force, std::string* error);
        void worker_loop();

        mutable std::mutex mutex_;
        std::condition_variable cv_;
        std::deque<Entry> jobs_;
        std::vector<std::thread> workers_;
        std::size_t requested_workers_ = 0;
        std::size_t configured_workers_ = 0;
        std::size_t cpu_budget_ = 0;
        bool force_ = false;
        std::atomic<bool> enabled_{ false };
        bool started_ = false;
        bool stopping_ = false;
        std::atomic<std::size_t> busy_jobs_{ 0 };
        std::atomic<std::size_t> submissions_{ 0 };
        std::atomic<std::size_t> inline_fallbacks_{ 0 };
        std::atomic<std::size_t> queue_waits_{ 0 };
        std::atomic<std::size_t> cancellations_{ 0 };
        std::atomic<std::size_t> rejected_jobs_{ 0 };
    };

    struct RuntimeIoShard
    {
        std::size_t index = 0;
        asio::io_context io;
        std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work;
        std::thread thread;
        std::atomic<std::size_t> bindings{ 0 };

        explicit RuntimeIoShard(std::size_t shard_index)
            : index(shard_index)
        {
        }
    };

    class RuntimeIoBinding
    {
    public:
        RuntimeIoBinding() = default;

        explicit RuntimeIoBinding(RuntimeIoShard* shard)
            : shard_(shard)
        {
            if (shard_ != nullptr)
            {
                shard_->bindings.fetch_add(1, std::memory_order_relaxed);
            }
        }

        ~RuntimeIoBinding()
        {
            release();
        }

        RuntimeIoBinding(const RuntimeIoBinding&) = delete;
        RuntimeIoBinding& operator=(const RuntimeIoBinding&) = delete;

        RuntimeIoBinding(RuntimeIoBinding&& other) noexcept
            : shard_(other.shard_)
        {
            other.shard_ = nullptr;
        }

        RuntimeIoBinding& operator=(RuntimeIoBinding&& other) noexcept
        {
            if (this != &other)
            {
                release();
                shard_ = other.shard_;
                other.shard_ = nullptr;
            }
            return *this;
        }

        bool valid() const
        {
            return shard_ != nullptr;
        }

        explicit operator bool() const
        {
            return shard_ != nullptr;
        }

        RuntimeIoShard* shard() const
        {
            return shard_;
        }

        asio::io_context& io() const
        {
            return shard_->io;
        }

        asio::io_context* io_ptr() const
        {
            return shard_ != nullptr ? &shard_->io : nullptr;
        }

        void release()
        {
            if (shard_ != nullptr)
            {
                shard_->bindings.fetch_sub(1, std::memory_order_relaxed);
                shard_ = nullptr;
            }
        }

    private:
        RuntimeIoShard* shard_ = nullptr;
    };

    struct RuntimeIoPool
    {
        using work_guard_type = asio::executor_work_guard<asio::io_context::executor_type>;

        RuntimeIoPool();
        ~RuntimeIoPool();

        RuntimeIoPool(const RuntimeIoPool&) = delete;
        RuntimeIoPool& operator=(const RuntimeIoPool&) = delete;

        asio::io_context& primary_io();
        std::size_t worker_count() const;
        bool inline_mode() const;
        void wake_inline();
        std::size_t poll_inline();
        std::size_t cpu_budget() const;
        RuntimeIoShard& shard(std::size_t index);
        RuntimeIoShard* choose_shard();
        RuntimeIoBinding choose_binding();
        bool owns_io(const asio::io_context* io) const;
        std::vector<RuntimeIoShard*> shards_snapshot() const;
        bool started() const;
        void set_cpu_pool(RuntimeCpuPool* pool);
        RuntimeCpuPool* cpu_pool() const;
        void start();
        void begin_shutdown();
        bool configure_workers(std::size_t count, std::string* error);
        void release_work_guards();
        bool wait_until_idle(std::chrono::milliseconds timeout);
        void force_stop();
        void join_threads();
        std::uint64_t worker_cpu_time_ns() const;

    private:
        void start_shard(RuntimeIoShard& target);

        mutable std::mutex mutex_;
        std::vector<std::unique_ptr<RuntimeIoShard>> shards_;
        std::atomic<std::size_t> worker_count_{ 1 };
        std::atomic<std::size_t> next_shard{ 0 };
        std::size_t cpu_budget_ = 1;
        RuntimeCpuPool* cpu_pool_ = nullptr;
        bool started_ = false;
        bool shutting_down_ = false;

        std::mutex done_mutex_;
        std::condition_variable done_cv_;
        std::size_t active_threads_ = 0;
    };
} // namespace selenite
