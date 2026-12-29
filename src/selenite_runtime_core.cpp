#include "selenite_runtime.hpp"

#include <algorithm>
#include "selenite_http.hpp"
#include "selenite_rtc.hpp"
#include "selenite_socket_stream.hpp"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <unistd.h>
#endif

#include "selenite_runtime_internal.hpp"

namespace selenite
{
    using namespace runtime_detail;

    namespace
    {
        void remove_unix_socket_path(const std::string& path)
        {
            if (path.empty() || path[0] == '\0')
            {
                return;
            }
#if defined(_WIN32)
            const int length = MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
            if (length <= 0)
            {
                return;
            }
            std::wstring wide(static_cast<std::size_t>(length), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), wide.data(), length);
            DeleteFileW(wide.c_str());
#else
            ::unlink(path.c_str());
#endif
        }

        void close_listener_acceptor(Handle& h)
        {
            asio::error_code ec;
            if (h.kind == handle_kind::unix_listener)
            {
                if (h.unix_acceptor.is_open())
                {
                    h.unix_acceptor.close(ec);
                }
                h.unix_acceptor.cancel(ec);
            }
            else
            {
                if (h.acceptor.is_open())
                {
                    h.acceptor.close(ec);
                }
                h.acceptor.cancel(ec);
            }
        }
    } // namespace

    Handle::Handle(asio::io_context& io, handle_kind k)
        : kind(k)
        , owning_io(&io)
        , tcp_socket(io)
        , acceptor(io)
        , udp_socket(io)
        , unix_socket(io)
        , unix_acceptor(io)
        , read_timer(io)
        , write_timer(io)
    {
    }

    Handle::Handle(RuntimeIoShard& shard, handle_kind k)
        : Handle(shard.io, k)
    {
        owning_shard = &shard;
    }

    asio::io_context& Handle::transport_io() const
    {
        return *owning_io;
    }

    bool Handle::transport_io_stopped() const
    {
        return owning_io == nullptr || owning_io->stopped();
    }

    Runtime::Runtime()
        : owner_thread_id(std::this_thread::get_id())
        , io(io_pool.primary_io())
    {
        io_pool.set_cpu_pool(&cpu_pool);
#if SELENITE_ENABLE_TLS
        tls_context_cache = std::make_shared<ClientTlsContextCache>();
#endif
    }

    void Runtime::assert_owner_thread() const
    {
        assert(owner_thread_id == std::this_thread::get_id());
    }

    bool Runtime::can_reconfigure_io()
    {
        if (closed.load())
        {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            if (!handles.empty())
            {
                return false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(aux_mutex);
            if (!aux_handles.empty())
            {
                return false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(event_targets_mutex);
            if (!event_targets.empty())
            {
                return false;
            }
        }
        return tasks.empty();
    }

    bool Runtime::configure_io_threads(std::size_t count, std::string* error)
    {
        if (!can_reconfigure_io())
        {
            if (error != nullptr)
            {
                *error = "io_threads cannot be changed while handles or transports are active";
            }
            return false;
        }
        const std::size_t previous = io_pool.worker_count();
        if (!io_pool.configure_workers(count, error))
        {
            return false;
        }
        std::string cpu_error;
        if (!cpu_pool.reapply_budget(io_pool.cpu_budget(), io_pool.worker_count(), &cpu_error))
        {
            std::string rollback_error;
            io_pool.configure_workers(previous, &rollback_error);
            if (error != nullptr)
            {
                *error = cpu_error;
            }
            return false;
        }
        return true;
    }

    bool Runtime::configure_io_threads_auto(std::string* error)
    {
        const std::size_t count = resolve_auto_io_workers(io_pool.cpu_budget());
        return configure_io_threads(count, error);
    }

    bool Runtime::configure_io_threads(const std::string& value, std::string* error)
    {
        if (value == "auto")
        {
            return configure_io_threads_auto(error);
        }
        if (value.empty())
        {
            if (error != nullptr)
            {
                *error = "io_threads must be 'auto' or a non-negative integer";
            }
            return false;
        }
        for (char c : value)
        {
            if (c < '0' || c > '9')
            {
                if (error != nullptr)
                {
                    *error = "io_threads must be 'auto' or a non-negative integer";
                }
                return false;
            }
        }
        errno = 0;
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
        if (errno != 0 || end == value.c_str() || *end != '\0' || parsed > k_max_io_workers)
        {
            if (error != nullptr)
            {
                *error = "io_threads must be between 0 and " + std::to_string(k_max_io_workers);
            }
            return false;
        }
        return configure_io_threads(static_cast<std::size_t>(parsed), error);
    }

    bool Runtime::configure_cpu_threads(std::size_t count, std::string* error)
    {
        return configure_cpu_threads(count, false, error);
    }

    bool Runtime::configure_cpu_threads(std::size_t count, bool force, std::string* error)
    {
        if (closed.load())
        {
            if (error != nullptr)
            {
                *error = "runtime is shut down";
            }
            return false;
        }
        return cpu_pool.configure_workers_budgeted(count, io_pool.cpu_budget(), io_pool.worker_count(), force, error);
    }

    bool Runtime::configure_cpu_threads_auto(std::string* error)
    {
        if (closed.load())
        {
            if (error != nullptr)
            {
                *error = "runtime is shut down";
            }
            return false;
        }
        return cpu_pool.configure_auto(io_pool.cpu_budget(), io_pool.worker_count(), error);
    }

    bool Runtime::configure_cpu_force(bool force, std::string* error)
    {
        if (closed.load())
        {
            if (error != nullptr)
            {
                *error = "runtime is shut down";
            }
            return false;
        }
        return cpu_pool.reconfigure_force(force, io_pool.cpu_budget(), io_pool.worker_count(), error);
    }

    bool Runtime::configure_cpu_threads(const std::string& value, std::string* error)
    {
        if (value == "auto")
        {
            return configure_cpu_threads_auto(error);
        }
        if (value == "off" || value == "0")
        {
            return configure_cpu_threads(0, error);
        }
        if (value.empty())
        {
            if (error != nullptr)
            {
                *error = "cpu_threads must be 'off', 'auto', or between 0 and " + std::to_string(k_max_cpu_workers);
            }
            return false;
        }
        for (char c : value)
        {
            if (c < '0' || c > '9')
            {
                if (error != nullptr)
                {
                    *error = "cpu_threads must be 'off', 'auto', or between 0 and " + std::to_string(k_max_cpu_workers);
                }
                return false;
            }
        }
        errno = 0;
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
        if (errno != 0 || end == value.c_str() || *end != '\0' || parsed > k_max_cpu_workers)
        {
            if (error != nullptr)
            {
                *error = "cpu_threads must be between 0 and " + std::to_string(k_max_cpu_workers);
            }
            return false;
        }
        return configure_cpu_threads(static_cast<std::size_t>(parsed), error);
    }

    std::size_t Runtime::io_worker_count()
    {
        return io_pool.worker_count();
    }

    std::size_t Runtime::cpu_worker_count()
    {
        return cpu_pool.configured_workers();
    }

    std::size_t Runtime::cpu_budget()
    {
        return io_pool.cpu_budget();
    }

    std::uint64_t Runtime::worker_cpu_time_ns()
    {
        return io_pool.worker_cpu_time_ns() + cpu_pool.worker_cpu_time_ns();
    }

    void Handle::close_transport()
    {
        asio::error_code ec;
        read_timer.cancel();
        write_timer.cancel();
#if SELENITE_ENABLE_TLS
        if (tls_stream && tls_stream->lowest_layer().is_open())
        {
            tls_stream->lowest_layer().close(ec);
        }
#endif
        if (tcp_socket.is_open())
        {
            tcp_socket.close(ec);
        }
        if (acceptor.is_open())
        {
            acceptor.close(ec);
        }
        if (udp_socket.is_open())
        {
            udp_socket.close(ec);
        }
        if (unix_acceptor.is_open())
        {
            unix_acceptor.close(ec);
        }
        if (unix_socket.is_open())
        {
            unix_socket.close(ec);
        }
        if (unix_bound)
        {
            unix_bound = false;
            remove_unix_socket_path(unix_bound_path);
            unix_bound_path.clear();
        }
    }

    void Handle::cancel_io()
    {
        asio::error_code ec;
#if SELENITE_ENABLE_TLS
        if (tls_stream)
        {
            tls_stream->lowest_layer().cancel(ec);
            return;
        }
#endif
        if (tcp_socket.is_open())
        {
            tcp_socket.cancel(ec);
        }
        if (udp_socket.is_open())
        {
            udp_socket.cancel(ec);
        }
        if (unix_acceptor.is_open())
        {
            unix_acceptor.cancel(ec);
        }
        if (unix_socket.is_open())
        {
            unix_socket.cancel(ec);
        }
    }

    void Handle::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream)
        {
            tls_stream->async_read_some(buffer, std::move(handler));
            return;
        }
#endif
        if (kind == handle_kind::unix_socket)
        {
            unix_socket.async_read_some(buffer, std::move(handler));
            return;
        }
        tcp_socket.async_read_some(buffer, std::move(handler));
    }

    void Handle::async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
    {
#if SELENITE_ENABLE_TLS
        if (tls_stream)
        {
            asio::async_write(*tls_stream, buffer, std::move(handler));
            return;
        }
#endif
        if (kind == handle_kind::unix_socket)
        {
            asio::async_write(unix_socket, buffer, std::move(handler));
            return;
        }
        asio::async_write(tcp_socket, buffer, std::move(handler));
    }

    void Runtime::start()
    {
        io_pool.start();
    }

    void Runtime::defer_gc_cleanup(std::function<void(lua_State*)> fn)
    {
        if (!fn)
        {
            return;
        }
        bool abandoned = false;
        {
            std::lock_guard<std::mutex> lock(gc_cleanup_mutex);
            if (closed.load())
            {
                abandoned = true;
            }
            else
            {
                gc_cleanups.push_back(std::move(fn));
                gc_cleanups_pending.store(true, std::memory_order_release);
            }
        }
        if (abandoned)
        {
            fn(nullptr);
        }
    }

    void Runtime::drain_gc_cleanups(lua_State* L)
    {
        if (!gc_cleanups_pending.load(std::memory_order_acquire))
        {
            return;
        }
        std::vector<std::function<void(lua_State*)>> tasks;
        {
            std::lock_guard<std::mutex> lock(gc_cleanup_mutex);
            tasks.swap(gc_cleanups);
            gc_cleanups_pending.store(false, std::memory_order_release);
        }
        for (auto& task : tasks)
        {
            if (task)
            {
                task(L);
            }
        }
    }

    void Runtime::abandon_gc_cleanups()
    {
        if (!gc_cleanups_pending.load(std::memory_order_acquire))
        {
            return;
        }
        std::vector<std::function<void(lua_State*)>> tasks;
        {
            std::lock_guard<std::mutex> lock(gc_cleanup_mutex);
            tasks.swap(gc_cleanups);
            gc_cleanups_pending.store(false, std::memory_order_release);
        }
        for (auto& task : tasks)
        {
            if (task)
            {
                task(nullptr);
            }
        }
    }

    void Runtime::shutdown(lua_State* L)
    {
        if (closed.exchange(true))
        {
            return;
        }
        notify_queue_waiter(true);

        if (L != nullptr)
        {
            drain_gc_cleanups(L);
            for (int ref : immediate_coroutine_pool)
            {
                if (ref != LUA_NOREF && ref != LUA_REFNIL)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                }
            }
            immediate_coroutine_pool.clear();
        }
        else
        {
            abandon_gc_cleanups();
            immediate_coroutine_pool.clear();
        }
        io_pool.begin_shutdown();

        std::vector<std::shared_ptr<Handle>> live;
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            live.reserve(handles.size());
            for (auto& entry : handles)
            {
                live.push_back(entry.second);
            }
        }
        for (auto& h : live)
        {
            if (h)
            {
                h->closed.store(true);
            }
        }

        struct PhaseState
        {
            std::mutex mutex;
            std::condition_variable cv;
            std::size_t remaining = 0;
        };

        const bool pool_started = io_pool.started();
        const bool inline_io = io_pool.inline_mode();
        auto accept_phase = std::make_shared<PhaseState>();
        for (auto& h : live)
        {
            if (!h || (h->kind != handle_kind::tcp_listener && h->kind != handle_kind::unix_listener))
            {
                continue;
            }
            if (pool_started && io_pool.owns_io(h->owning_io) && !h->owning_io->stopped())
            {
                {
                    std::lock_guard<std::mutex> lock(accept_phase->mutex);
                    ++accept_phase->remaining;
                }
                h->post_transport([h, accept_phase]() {
                    close_listener_acceptor(*h);
                    {
                        std::lock_guard<std::mutex> lock(accept_phase->mutex);
                        if (accept_phase->remaining > 0)
                        {
                            --accept_phase->remaining;
                        }
                    }
                    accept_phase->cv.notify_all();
                });
            }
            else if (!pool_started)
            {
                close_listener_acceptor(*h);
            }
        }
        if (inline_io && pool_started)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
            for (;;)
            {
                {
                    std::lock_guard<std::mutex> lock(accept_phase->mutex);
                    if (accept_phase->remaining == 0)
                    {
                        break;
                    }
                }
                if (std::chrono::steady_clock::now() >= deadline || io_pool.poll_inline() == 0)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    if (std::chrono::steady_clock::now() >= deadline)
                    {
                        break;
                    }
                }
            }
        }
        else
        {
            std::unique_lock<std::mutex> lock(accept_phase->mutex);
            accept_phase->cv.wait_for(lock, std::chrono::milliseconds(1000), [&accept_phase]() { return accept_phase->remaining == 0; });
        }

        std::vector<std::shared_ptr<AuxHandle>> aux;
        {
            std::lock_guard<std::mutex> lock(aux_mutex);
            aux.reserve(aux_handles.size());
            for (auto& entry : aux_handles)
            {
                aux.push_back(entry.second);
            }
        }
        for (auto& h : aux)
        {
            if (h)
            {
                h->closed.store(true);
                h->stop_transport();
            }
        }

        cpu_pool.shutdown();

        for (auto& h : live)
        {
            if (!h)
            {
                continue;
            }
            if (pool_started && io_pool.owns_io(h->owning_io) && !h->owning_io->stopped())
            {
                h->post_transport([h]() {
                    h->cancel_io();
                    h->close_transport();
                });
            }
            else if (!pool_started || !io_pool.owns_io(h->owning_io))
            {
                h->cancel_io();
                h->close_transport();
            }
        }
        if (inline_io && pool_started)
        {
            for (int i = 0; i < 64; ++i)
            {
                if (io_pool.poll_inline() == 0)
                {
                    break;
                }
            }
        }

        io_pool.release_work_guards();
        if (!io_pool.wait_until_idle(std::chrono::milliseconds(2000)))
        {
            io_pool.force_stop();
        }
        io_pool.join_threads();

        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            queue.clear();
            completion_queue.clear();
            event_queue.clear();
            completion_event_queue.clear();
            queued_size = 0;
            completion_size = 0;
        }

        {
            std::lock_guard<std::mutex> lock(event_targets_mutex);
            for (auto& entry : event_targets)
            {
                if (entry.second)
                {
                    entry.second->closed.store(true);
                }
            }
            event_targets.clear();
        }

        cancel_all_tasks(L);

        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            handles.clear();
            handle_count_value.store(0, std::memory_order_release);
        }
        for (auto& h : live)
        {
            if (h)
            {
                unref_all(L, *h);
            }
        }

        {
            std::lock_guard<std::mutex> lock(aux_mutex);
            aux_handles.clear();
            aux_handle_count_value.store(0, std::memory_order_release);
        }
        {
            std::vector<int> refs;
            {
                std::lock_guard<std::mutex> lock(endpoints_mutex);
                for (const auto& entry : endpoints)
                {
                    if (entry.second.userdata_ref != LUA_NOREF)
                    {
                        refs.push_back(entry.second.userdata_ref);
                    }
                }
                endpoints.clear();
            }
            if (L != nullptr)
            {
                for (int ref : refs)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                }
            }
        }
        for (auto& h : aux)
        {
            if (h)
            {
                h->release_refs(L);
            }
        }

        rtc_cleanup_if_idle();

        if (http_client)
        {
            http_client->shutdown();
            http_client.reset();
        }
#if SELENITE_ENABLE_TLS
        if (tls_context_cache)
        {
            tls_context_cache->clear();
            tls_context_cache.reset();
        }
#endif

        {
            std::lock_guard<std::mutex> lock(errors_mutex);
            errors.clear();
            errors_bytes = 0;
            errors_pending.store(0, std::memory_order_release);
        }
        notify_queue_waiter(true);

        if (on_error_ref != LUA_NOREF && L != nullptr)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, on_error_ref);
            on_error_ref = LUA_NOREF;
        }

        if (L != nullptr)
        {
            set_runtime_pointer(L, nullptr);
        }
        owner = nullptr;
    }

    bool Runtime::post(RuntimeCallback fn)
    {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            if (closed.load())
            {
                return false;
            }
            if (queue.size() + event_queue.size() >= queue_capacity.load(std::memory_order_relaxed))
            {
                ++dropped;
                if (overflow_mode.load(std::memory_order_relaxed) == queue_overflow_mode::error)
                {
                    last_error_queue_full.store(true);
                }
                return false;
            }
            queue.push_back(std::move(fn));
            ++queued_size;
            notify = queue_waiters.load(std::memory_order_relaxed) != 0;
        }
        if (notify)
        {
            notify_queue_waiter();
        }
        return true;
    }

    bool Runtime::post(StabilizedEvent event)
    {
        return post_event(std::move(event));
    }

    bool Runtime::post_event(StabilizedEvent event)
    {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            if (closed.load())
            {
                return false;
            }
            if (queue.size() + event_queue.size() >= queue_capacity.load(std::memory_order_relaxed))
            {
                ++dropped;
                if (overflow_mode.load(std::memory_order_relaxed) == queue_overflow_mode::error)
                {
                    last_error_queue_full.store(true);
                }
                return false;
            }
            event_queue.push_back(std::move(event));
            ++queued_size;
            notify = queue_waiters.load(std::memory_order_relaxed) != 0;
        }
        if (notify)
        {
            notify_queue_waiter();
        }
        return true;
    }

    bool Runtime::post_completion(RuntimeCallback fn)
    {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            if (closed.load())
            {
                return false;
            }
            completion_queue.push_back(std::move(fn));
            ++completion_size;
            notify = queue_waiters.load(std::memory_order_relaxed) != 0;
        }
        if (notify)
        {
            notify_queue_waiter();
        }
        return true;
    }

    bool Runtime::post_completion(StabilizedEvent event)
    {
        return post_completion_event(std::move(event));
    }

    bool Runtime::post_completion_event(StabilizedEvent event)
    {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            if (closed.load())
            {
                return false;
            }
            completion_event_queue.push_back(std::move(event));
            ++completion_size;
            notify = queue_waiters.load(std::memory_order_relaxed) != 0;
        }
        if (notify)
        {
            notify_queue_waiter();
        }
        return true;
    }

    std::size_t Runtime::drain(std::size_t max_events)
    {
        assert_owner_thread();
        if (io_pool.inline_mode() && !io_pool.primary_io().get_executor().running_in_this_thread())
        {
            io_pool.poll_inline();
        }
        DrainStorage local;
        DrainStorage* storage = &local;
        if (!draining)
        {
            draining = true;
            storage = &drain_storage;
            storage->completion_callbacks.clear();
            storage->completion_events.clear();
            storage->callbacks.clear();
            storage->events.clear();
        }
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            const std::size_t reserve_target = std::min<std::size_t>(max_events, 4096);
            if (!completion_queue.empty() && storage->completion_callbacks.capacity() < reserve_target)
            {
                storage->completion_callbacks.reserve(reserve_target);
            }
            if (!completion_event_queue.empty() && storage->completion_events.capacity() < reserve_target)
            {
                storage->completion_events.reserve(reserve_target);
            }
            if (!queue.empty() && storage->callbacks.capacity() < reserve_target)
            {
                storage->callbacks.reserve(reserve_target);
            }
            if (!event_queue.empty() && storage->events.capacity() < reserve_target)
            {
                storage->events.reserve(reserve_target);
            }
            std::size_t taken_queued = 0;
            std::size_t taken_completions = 0;
            std::size_t take = max_events;
            while (take > 0 && (!completion_event_queue.empty() || !completion_queue.empty()))
            {
                if (!completion_event_queue.empty())
                {
                    storage->completion_events.push_back(std::move(completion_event_queue.front()));
                    completion_event_queue.pop_front();
                    --take;
                    ++taken_completions;
                }
                if (take > 0 && !completion_queue.empty())
                {
                    storage->completion_callbacks.push_back(std::move(completion_queue.front()));
                    completion_queue.pop_front();
                    --take;
                    ++taken_completions;
                }
            }
            while (take > 0 && (!event_queue.empty() || !queue.empty()))
            {
                if (!event_queue.empty())
                {
                    storage->events.push_back(std::move(event_queue.front()));
                    event_queue.pop_front();
                    --take;
                    ++taken_queued;
                }
                if (take > 0 && !queue.empty())
                {
                    storage->callbacks.push_back(std::move(queue.front()));
                    queue.pop_front();
                    --take;
                    ++taken_queued;
                }
            }
            queued_size -= taken_queued;
            completion_size -= taken_completions;
        }
        std::size_t executed = 0;
        bool stopped = false;
        auto run_callbacks = [&](std::vector<RuntimeCallback>& batch) {
            for (auto& fn : batch)
            {
                if (closed.load() || owner == nullptr)
                {
                    stopped = true;
                    break;
                }
                assert_owner_thread();
                const int top = lua_gettop(owner);
                try
                {
                    fn(owner);
                }
                catch (const std::exception& exception)
                {
                    if (owner != nullptr)
                    {
                        lua_settop(owner, top);
                        report_callback_error(owner, "runtime", exception.what());
                    }
                }
                catch (...)
                {
                    if (owner != nullptr)
                    {
                        lua_settop(owner, top);
                        report_callback_error(owner, "runtime", "unknown callback error");
                    }
                }
                ++executed;
            }
        };
        auto run_events = [&](std::vector<StabilizedEvent>& batch) {
            for (auto& event : batch)
            {
                if (closed.load() || owner == nullptr)
                {
                    stopped = true;
                    break;
                }
                assert_owner_thread();
                const int top = lua_gettop(owner);
                try
                {
                    dispatch_stabilized_event(*this, event, owner);
                }
                catch (const std::exception& exception)
                {
                    if (owner != nullptr)
                    {
                        lua_settop(owner, top);
                        report_callback_error(owner, "runtime", exception.what());
                    }
                }
                catch (...)
                {
                    if (owner != nullptr)
                    {
                        lua_settop(owner, top);
                        report_callback_error(owner, "runtime", "unknown callback error");
                    }
                }
                ++executed;
            }
        };
        run_events(storage->completion_events);
        if (!stopped)
        {
            run_callbacks(storage->completion_callbacks);
        }
        if (!stopped)
        {
            run_events(storage->events);
        }
        if (!stopped)
        {
            run_callbacks(storage->callbacks);
        }
        storage->completion_callbacks.clear();
        storage->completion_events.clear();
        storage->callbacks.clear();
        storage->events.clear();
        if (storage == &drain_storage)
        {
            draining = false;
        }
        return executed;
    }

    void Runtime::add_handle(const std::shared_ptr<Handle>& h)
    {
        std::lock_guard<std::mutex> lock(handles_mutex);
        if (!h)
        {
            return;
        }
        if (h->generation == 0)
        {
            h->generation = next_generation.fetch_add(1);
        }
        if (auto self = weak_from_this().lock())
        {
            h->runtime_keepalive = std::move(self);
        }
        if (handles.insert_or_assign(h->id, h).second)
        {
            handle_count_value.fetch_add(1, std::memory_order_release);
        }
    }

    void Runtime::remove_handle(std::uint64_t id, lua_State* L)
    {
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            if (handles.erase(id) != 0)
            {
                handle_count_value.fetch_sub(1, std::memory_order_release);
            }
        }
        std::vector<int> refs;
        {
            std::lock_guard<std::mutex> lock(endpoints_mutex);
            for (auto it = endpoints.begin(); it != endpoints.end();)
            {
                if (it->second.id == id)
                {
                    if (it->second.userdata_ref != LUA_NOREF)
                    {
                        refs.push_back(it->second.userdata_ref);
                    }
                    it = endpoints.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        if (L != nullptr)
        {
            for (int ref : refs)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, ref);
            }
        }
    }

    void Runtime::add_aux_handle(const std::shared_ptr<AuxHandle>& h)
    {
        std::lock_guard<std::mutex> lock(aux_mutex);
        if (!h)
        {
            return;
        }
        if (h->generation == 0)
        {
            h->generation = next_generation.fetch_add(1);
        }
        if (auto self = weak_from_this().lock())
        {
            h->runtime_keepalive = std::move(self);
        }
        if (aux_handles.insert_or_assign(h->id, h).second)
        {
            aux_handle_count_value.fetch_add(1, std::memory_order_release);
        }
    }

    void Runtime::remove_aux_handle(std::uint64_t id, lua_State* L)
    {
        {
            std::lock_guard<std::mutex> lock(aux_mutex);
            if (aux_handles.erase(id) != 0)
            {
                aux_handle_count_value.fetch_sub(1, std::memory_order_release);
            }
        }
        std::vector<int> refs;
        {
            std::lock_guard<std::mutex> lock(endpoints_mutex);
            for (auto it = endpoints.begin(); it != endpoints.end();)
            {
                if (it->second.id == id)
                {
                    if (it->second.userdata_ref != LUA_NOREF)
                    {
                        refs.push_back(it->second.userdata_ref);
                    }
                    it = endpoints.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        if (L != nullptr)
        {
            for (int ref : refs)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, ref);
            }
        }
    }

    std::string make_endpoint_key(const char* kind, const std::string& host, uint16_t port)
    {
        std::string key(kind != nullptr ? kind : "");
        key.push_back('|');
        for (char c : host)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
            key.push_back(c);
        }
        key.push_back(':');
        key += std::to_string(static_cast<unsigned>(port));
        return key;
    }

    bool Runtime::push_existing_aux_endpoint(lua_State* L, const std::string& key, std::shared_ptr<AuxHandle>* existing_out)
    {
        std::shared_ptr<AuxHandle> existing;
        {
            std::lock_guard<std::mutex> lock(endpoints_mutex);
            auto it = endpoints.find(key);
            if (it == endpoints.end())
            {
                return false;
            }
            existing = it->second.aux.lock();
            if (!existing || existing->closed.load() || existing->id != it->second.id)
            {
                endpoints.erase(it);
                return false;
            }
        }
        if (existing_out != nullptr)
        {
            *existing_out = existing;
        }
        if (!push_self_reference(L, existing->self_ref))
        {
            unregister_endpoint(key, existing->id, L);
            return false;
        }
        return true;
    }

    bool Runtime::push_existing_handle_endpoint(lua_State* L, const std::string& key)
    {
        std::shared_ptr<Handle> existing;
        {
            std::lock_guard<std::mutex> lock(endpoints_mutex);
            auto it = endpoints.find(key);
            if (it == endpoints.end())
            {
                return false;
            }
            existing = it->second.handle.lock();
            if (!existing || existing->closed.load() || existing->id != it->second.id)
            {
                endpoints.erase(it);
                return false;
            }
        }
        if (!push_self_reference(L, existing->self_ref))
        {
            unregister_endpoint(key, existing->id, L);
            return false;
        }
        return true;
    }

    void Runtime::register_aux_endpoint(const std::string& key, const std::shared_ptr<AuxHandle>& h, int userdata_ref)
    {
        if (key.empty() || !h)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(endpoints_mutex);
        EndpointEntry entry;
        entry.id = h->id;
        entry.userdata_ref = userdata_ref;
        entry.aux = h;
        endpoints[key] = std::move(entry);
    }

    void Runtime::register_handle_endpoint(const std::string& key, const std::shared_ptr<Handle>& h, int userdata_ref)
    {
        if (key.empty() || !h)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(endpoints_mutex);
        EndpointEntry entry;
        entry.id = h->id;
        entry.userdata_ref = userdata_ref;
        entry.handle = h;
        endpoints[key] = std::move(entry);
    }

    void Runtime::unregister_endpoint(const std::string& key, std::uint64_t id, lua_State* L)
    {
        int ref = LUA_NOREF;
        {
            std::lock_guard<std::mutex> lock(endpoints_mutex);
            auto it = endpoints.find(key);
            if (it != endpoints.end() && it->second.id == id)
            {
                ref = it->second.userdata_ref;
                endpoints.erase(it);
            }
        }
        if (ref != LUA_NOREF && L != nullptr)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
    }

    void Runtime::release_endpoint_async(const std::string& key, std::uint64_t id)
    {
        if (key.empty())
        {
            return;
        }
        auto self = shared_from_this();
        if (!post([self, key, id](lua_State* L) { self->unregister_endpoint(key, id, L); }))
        {
            unregister_endpoint(key, id, nullptr);
        }
    }

    bool Runtime::add_event_target(const std::shared_ptr<EventTargetBase>& target)
    {
        if (!target)
        {
            return false;
        }
        std::lock_guard<std::mutex> lock(event_targets_mutex);
        if (closed.load())
        {
            target->closed.store(true);
            return false;
        }
        if (target->generation == 0)
        {
            target->id = next_id.fetch_add(1);
            target->generation = next_generation.fetch_add(1);
        }
        event_targets[target->id] = target;
        return true;
    }

    void Runtime::remove_event_target(std::uint64_t id)
    {
        std::lock_guard<std::mutex> lock(event_targets_mutex);
        event_targets.erase(id);
    }

    void Runtime::retire_event_target(const std::shared_ptr<EventTargetBase>& target)
    {
        if (!target)
        {
            return;
        }
        target->closed.store(true);
        remove_event_target(target->id);
    }

    std::size_t Runtime::handle_count()
    {
        return handle_count_value.load(std::memory_order_acquire) + aux_handle_count_value.load(std::memory_order_acquire);
    }

    std::size_t Runtime::aux_handle_count()
    {
        return aux_handle_count_value.load(std::memory_order_acquire);
    }

    std::size_t Runtime::queued_count()
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        return queued_size;
    }

    void Runtime::configure(std::size_t capacity, queue_overflow_mode mode)
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        queue_capacity.store(capacity, std::memory_order_relaxed);
        overflow_mode.store(mode, std::memory_order_relaxed);
    }

    void Runtime::configure_pump(std::size_t max_events, std::size_t max_tasks)
    {
        pump_max_events_.store(max_events, std::memory_order_relaxed);
        pump_max_tasks_.store(max_tasks, std::memory_order_relaxed);
    }

    void Runtime::configure_errors(std::size_t max_entries, std::size_t max_bytes)
    {
        std::lock_guard<std::mutex> lock(errors_mutex);
        max_callback_errors = max_entries;
        max_callback_error_bytes = max_bytes;
    }

    std::size_t Runtime::error_max_entries()
    {
        std::lock_guard<std::mutex> lock(errors_mutex);
        return max_callback_errors;
    }

    std::size_t Runtime::error_max_bytes()
    {
        std::lock_guard<std::mutex> lock(errors_mutex);
        return max_callback_error_bytes;
    }

    void Runtime::notify_queue_waiter(bool all)
    {
        if (all)
        {
            queue_cv.notify_all();
        }
        else
        {
            queue_cv.notify_one();
        }
        if (io_pool.inline_mode() && std::this_thread::get_id() != owner_thread_id)
        {
            io_pool.wake_inline();
        }
    }

    bool Runtime::wait_for_work(bool has_timeout, std::chrono::steady_clock::time_point deadline, bool include_errors)
    {
        assert_owner_thread();
        auto has_work = [this, include_errors]() {
            return !queue.empty() || !completion_queue.empty() || !event_queue.empty() || !completion_event_queue.empty() || !ready_tasks.empty()
                || (include_errors && errors_pending.load(std::memory_order_acquire) > 0);
        };
        if (closed.load())
        {
            return false;
        }
        if (!io_pool.inline_mode())
        {
            std::unique_lock<std::mutex> lock(queue_mutex);
            if (closed.load())
            {
                return false;
            }
            if (has_work())
            {
                return true;
            }
            auto ready = [&]() { return closed.load() || has_work(); };
            queue_waiters.fetch_add(1, std::memory_order_relaxed);
            if (has_timeout)
            {
                queue_cv.wait_until(lock, deadline, ready);
            }
            else
            {
                queue_cv.wait(lock, ready);
            }
            queue_waiters.fetch_sub(1, std::memory_order_relaxed);
            return !closed.load() && has_work();
        }
        auto check_work = [&]() {
            std::lock_guard<std::mutex> lock(queue_mutex);
            return !closed.load() && has_work();
        };
        for (;;)
        {
            if (closed.load())
            {
                return false;
            }
            if (check_work())
            {
                return true;
            }
            if (has_timeout && std::chrono::steady_clock::now() >= deadline)
            {
                io_pool.poll_inline();
                return check_work();
            }
            queue_waiters.fetch_add(1, std::memory_order_relaxed);
            bool ready_work = false;
            {
                std::lock_guard<std::mutex> lock(queue_mutex);
                ready_work = has_work();
            }
            if (closed.load() || ready_work)
            {
                queue_waiters.fetch_sub(1, std::memory_order_relaxed);
                return !closed.load() && ready_work;
            }
            bool ran = false;
            try
            {
                asio::io_context& io = io_pool.primary_io();
                if (io.stopped())
                {
                    queue_waiters.fetch_sub(1, std::memory_order_relaxed);
                    return check_work();
                }
                if (has_timeout)
                {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline)
                    {
                        queue_waiters.fetch_sub(1, std::memory_order_relaxed);
                        continue;
                    }
                    ran = io.run_one_for(deadline - now) > 0;
                }
                else
                {
                    ran = io.run_one() > 0;
                }
            }
            catch (...)
            {
                queue_waiters.fetch_sub(1, std::memory_order_relaxed);
                return check_work();
            }
            queue_waiters.fetch_sub(1, std::memory_order_relaxed);
            if (!ran && has_timeout && std::chrono::steady_clock::now() >= deadline)
            {
                io_pool.poll_inline();
                return check_work();
            }
        }
    }

    std::size_t Runtime::pump_max_events() const
    {
        return pump_max_events_.load(std::memory_order_relaxed);
    }

    std::size_t Runtime::pump_max_tasks() const
    {
        return pump_max_tasks_.load(std::memory_order_relaxed);
    }

    std::size_t Runtime::capacity()
    {
        return queue_capacity.load(std::memory_order_relaxed);
    }

    queue_overflow_mode Runtime::overflow_mode_value()
    {
        return overflow_mode.load(std::memory_order_relaxed);
    }

    RuntimeStats Runtime::stats()
    {
        RuntimeStats out;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            out.queued = queued_size;
            out.completions = completion_size;
            out.capacity = queue_capacity.load(std::memory_order_relaxed);
            out.max_events = pump_max_events_.load(std::memory_order_relaxed);
            out.max_tasks = pump_max_tasks_.load(std::memory_order_relaxed);
            out.overflow = overflow_mode.load(std::memory_order_relaxed);
        }
        out.dropped = dropped.load();
        out.last_error_queue_full = last_error_queue_full.load();
        out.errors_pending = errors_pending.load(std::memory_order_acquire);
        out.errors_dropped = errors_dropped.load(std::memory_order_acquire);
        out.errors_total = errors_total.load(std::memory_order_acquire);
        out.io_workers = io_pool.worker_count();
        out.cpu_budget = io_pool.cpu_budget();
        const RuntimeCpuPoolDiagnostics cpu = cpu_pool.diagnostics();
        out.cpu_workers = cpu.effective_workers;
        out.cpu_workers_requested = cpu.requested_workers;
        out.cpu_force = cpu.force;
        out.cpu_pool_submissions = cpu.submissions;
        out.cpu_inline_fallbacks = cpu.inline_fallbacks;
        out.cpu_queue_waits = cpu.queue_waits;
        out.cpu_cancellations = cpu.cancellations;
        out.cpu_rejected_jobs = cpu.rejected_jobs;
        return out;
    }

    bool Runtime::push_error(CallbackError error)
    {
        error.message = clamp_callback_message(std::move(error.message));
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(errors_mutex);
            ++errors_total;
            const std::size_t bytes = error.source.size() + error.message.size();
            if (errors.size() >= max_callback_errors || bytes > max_callback_error_bytes || errors_bytes + bytes > max_callback_error_bytes)
            {
                ++errors_dropped;
            }
            else
            {
                errors.push_back(std::move(error));
                errors_bytes += bytes;
                errors_pending.store(errors.size(), std::memory_order_release);
                accepted = true;
            }
        }
        if (accepted)
        {
            notify_queue_waiter();
        }
        return accepted;
    }

    std::vector<CallbackError> Runtime::take_errors()
    {
        if (errors_pending.load(std::memory_order_acquire) == 0)
        {
            return {};
        }
        std::lock_guard<std::mutex> lock(errors_mutex);
        std::vector<CallbackError> out;
        out.swap(errors);
        errors_bytes = 0;
        errors_pending.store(0, std::memory_order_release);
        return out;
    }

    void Runtime::requeue_errors(std::vector<CallbackError>& batch, std::size_t start)
    {
        if (start >= batch.size())
        {
            return;
        }
        std::vector<CallbackError> remaining;
        remaining.reserve(batch.size() - start);
        std::size_t bytes = 0;
        for (std::size_t i = start; i < batch.size(); ++i)
        {
            bytes += batch[i].source.size() + batch[i].message.size();
            remaining.push_back(std::move(batch[i]));
        }
        {
            std::lock_guard<std::mutex> lock(errors_mutex);
            errors.insert(errors.begin(), std::make_move_iterator(remaining.begin()), std::make_move_iterator(remaining.end()));
            errors_bytes += bytes;
            errors_pending.store(errors.size(), std::memory_order_release);
        }
        notify_queue_waiter(true);
    }
} // namespace selenite
