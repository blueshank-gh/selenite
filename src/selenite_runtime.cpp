#include "selenite_runtime.hpp"

#include <algorithm>
#include "selenite_http.hpp"
#include "selenite_rtc.hpp"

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

namespace selenite
{
    namespace
    {
        thread_local bool g_in_runtime = false;
        std::atomic<int> g_next_self_token{ 1 };

        constexpr int k_weak_self_base = -3;
        constexpr const char* k_self_registry_key = "selenite.self.weak";
        constexpr std::size_t k_max_callback_error_message_bytes = 16384;

        std::string clamp_callback_message(std::string text)
        {
            if (text.size() > k_max_callback_error_message_bytes)
            {
                text.resize(k_max_callback_error_message_bytes);
            }
            return text;
        }

        void ensure_self_registry(lua_State* L)
        {
            lua_getfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
            if (lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pop(L, 1);

            lua_newtable(L);
            lua_createtable(L, 0, 1);
            lua_pushstring(L, "v");
            lua_setfield(L, -2, "__mode");
            lua_setmetatable(L, -2);
            lua_setfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
        }

        bool is_weak_self(int ref)
        {
            return ref <= k_weak_self_base;
        }

        void set_runtime_pointer(lua_State* L, Runtime* rt)
        {
            lua_pushstring(L, "selenite.runtime.pointer");
            lua_pushlightuserdata(L, static_cast<void*>(rt));
            lua_rawset(L, LUA_REGISTRYINDEX);
        }

        Runtime* fetch_runtime_pointer(lua_State* L)
        {
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.runtime.pointer");
            Runtime* rt = static_cast<Runtime*>(lua_touserdata(L, -1));
            lua_pop(L, 1);
            return rt;
        }

        struct RuntimeSentinel
        {
            std::shared_ptr<Runtime> runtime;
        };

        int runtime_sentinel_gc(lua_State* L)
        {
            RuntimeSentinel* box = static_cast<RuntimeSentinel*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->runtime)
                {
                    box->runtime->assert_owner_thread();
                    box->runtime->shutdown(L);
                }
                box->~RuntimeSentinel();
            }
            return 0;
        }

        void ensure_sentinel_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.runtime.sentinel") != 0)
            {
                lua_pushcclosure(L, &runtime_sentinel_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }
    } // namespace

    Handle::Handle(asio::io_context& io, handle_kind k)
        : kind(k)
        , owning_io(&io)
        , tcp_socket(io)
        , acceptor(io)
        , udp_socket(io)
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
                *error = "io_threads must be 'auto' or a positive integer";
            }
            return false;
        }
        for (char c : value)
        {
            if (c < '0' || c > '9')
            {
                if (error != nullptr)
                {
                    *error = "io_threads must be 'auto' or a positive integer";
                }
                return false;
            }
        }
        errno = 0;
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
        if (errno != 0 || end == value.c_str() || *end != '\0' || parsed < 1 || parsed > k_max_io_workers)
        {
            if (error != nullptr)
            {
                *error = "io_threads must be between 1 and " + std::to_string(k_max_io_workers);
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
        asio::async_write(tcp_socket, buffer, std::move(handler));
    }

    void Runtime::start()
    {
        io_pool.start();
    }

    void Runtime::shutdown(lua_State* L)
    {
        if (closed.exchange(true))
        {
            return;
        }
        queue_cv.notify_all();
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
        auto accept_phase = std::make_shared<PhaseState>();
        for (auto& h : live)
        {
            if (!h || h->kind != handle_kind::tcp_listener)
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
                    asio::error_code ec;
                    if (h->acceptor.is_open())
                    {
                        h->acceptor.close(ec);
                    }
                    h->acceptor.cancel(ec);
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
                asio::error_code ec;
                if (h->acceptor.is_open())
                {
                    h->acceptor.close(ec);
                }
                h->acceptor.cancel(ec);
            }
        }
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

        {
            std::lock_guard<std::mutex> lock(errors_mutex);
            errors.clear();
            errors_bytes = 0;
            errors_pending.store(0, std::memory_order_release);
        }
        queue_cv.notify_all();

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
        std::lock_guard<std::mutex> lock(queue_mutex);
        if (closed.load())
        {
            return false;
        }
        if (queue.size() + event_queue.size() >= queue_capacity)
        {
            ++dropped;
            if (overflow_mode == queue_overflow_mode::error)
            {
                last_error_queue_full.store(true);
            }
            return false;
        }
        queue.push_back(std::move(fn));
        queue_cv.notify_all();
        return true;
    }

    bool Runtime::post(StabilizedEvent event)
    {
        return post_event(std::move(event));
    }

    bool Runtime::post_event(StabilizedEvent event)
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        if (closed.load())
        {
            return false;
        }
        if (queue.size() + event_queue.size() >= queue_capacity)
        {
            ++dropped;
            if (overflow_mode == queue_overflow_mode::error)
            {
                last_error_queue_full.store(true);
            }
            return false;
        }
        event_queue.push_back(std::move(event));
        queue_cv.notify_all();
        return true;
    }

    bool Runtime::post_completion(RuntimeCallback fn)
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        if (closed.load())
        {
            return false;
        }
        completion_queue.push_back(std::move(fn));
        queue_cv.notify_all();
        return true;
    }

    bool Runtime::post_completion(StabilizedEvent event)
    {
        return post_completion_event(std::move(event));
    }

    bool Runtime::post_completion_event(StabilizedEvent event)
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        if (closed.load())
        {
            return false;
        }
        completion_event_queue.push_back(std::move(event));
        queue_cv.notify_all();
        return true;
    }

    std::size_t Runtime::drain(std::size_t max_events)
    {
        assert_owner_thread();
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
            std::size_t take = max_events;
            while (take > 0 && (!completion_event_queue.empty() || !completion_queue.empty()))
            {
                if (!completion_event_queue.empty())
                {
                    storage->completion_events.push_back(std::move(completion_event_queue.front()));
                    completion_event_queue.pop_front();
                    --take;
                }
                if (take > 0 && !completion_queue.empty())
                {
                    storage->completion_callbacks.push_back(std::move(completion_queue.front()));
                    completion_queue.pop_front();
                    --take;
                }
            }
            while (take > 0 && (!event_queue.empty() || !queue.empty()))
            {
                if (!event_queue.empty())
                {
                    storage->events.push_back(std::move(event_queue.front()));
                    event_queue.pop_front();
                    --take;
                }
                if (take > 0 && !queue.empty())
                {
                    storage->callbacks.push_back(std::move(queue.front()));
                    queue.pop_front();
                    --take;
                }
            }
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
        handles[h->id] = h;
    }

    void Runtime::remove_handle(std::uint64_t id, lua_State* L)
    {
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            handles.erase(id);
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
        aux_handles[h->id] = h;
    }

    void Runtime::remove_aux_handle(std::uint64_t id, lua_State* L)
    {
        {
            std::lock_guard<std::mutex> lock(aux_mutex);
            aux_handles.erase(id);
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
        std::lock_guard<std::mutex> lock(handles_mutex);
        return handles.size() + aux_handle_count();
    }

    std::size_t Runtime::aux_handle_count()
    {
        std::lock_guard<std::mutex> lock(aux_mutex);
        return aux_handles.size();
    }

    std::size_t Runtime::queued_count()
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        return queue.size() + event_queue.size();
    }

    void Runtime::configure(std::size_t capacity, queue_overflow_mode mode)
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        queue_capacity = capacity;
        overflow_mode = mode;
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

    bool Runtime::wait_for_work(bool has_timeout, std::chrono::steady_clock::time_point deadline, bool include_errors)
    {
        assert_owner_thread();
        std::unique_lock<std::mutex> lock(queue_mutex);
        auto has_work = [this, include_errors]() {
            return !queue.empty() || !completion_queue.empty() || !event_queue.empty() || !completion_event_queue.empty() || !ready_tasks.empty()
                || (include_errors && errors_pending.load(std::memory_order_acquire) > 0);
        };
        if (closed.load())
        {
            return false;
        }
        if (has_work())
        {
            return true;
        }
        auto ready = [&]() { return closed.load() || has_work(); };
        if (has_timeout)
        {
            queue_cv.wait_until(lock, deadline, ready);
        }
        else
        {
            queue_cv.wait(lock, ready);
        }
        return !closed.load() && has_work();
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
        std::lock_guard<std::mutex> lock(queue_mutex);
        return queue_capacity;
    }

    queue_overflow_mode Runtime::overflow_mode_value()
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        return overflow_mode;
    }

    RuntimeStats Runtime::stats()
    {
        RuntimeStats out;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            out.queued = queue.size() + event_queue.size();
            out.completions = completion_queue.size() + completion_event_queue.size();
            out.capacity = queue_capacity;
            out.max_events = pump_max_events_.load(std::memory_order_relaxed);
            out.max_tasks = pump_max_tasks_.load(std::memory_order_relaxed);
            out.overflow = overflow_mode;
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
            queue_cv.notify_all();
        }
        return accepted;
    }

    std::vector<CallbackError> Runtime::take_errors()
    {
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
        queue_cv.notify_all();
    }

    std::shared_ptr<Runtime> ensure_runtime(lua_State* L)
    {
        Runtime* existing = fetch_runtime_pointer(L);
        if (existing != nullptr && !existing->closed.load())
        {
            return existing->shared_from_this();
        }

        auto rt = std::make_shared<Runtime>();
        rt->owner = L;
        rt->start();

        ensure_sentinel_metatable(L);

        lua_newuserdata(L, sizeof(RuntimeSentinel));
        void* memory = lua_touserdata(L, -1);
        new (memory) RuntimeSentinel{ rt };
        lua_getfield(L, LUA_REGISTRYINDEX, "selenite.runtime.sentinel");
        lua_setmetatable(L, -2);

        lua_pushstring(L, "selenite.sentinel.instance");
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
        lua_pop(L, 1);

        set_runtime_pointer(L, rt.get());
        return rt;
    }

    std::shared_ptr<Runtime> get_runtime(lua_State* L)
    {
        Runtime* rt = fetch_runtime_pointer(L);
        if (rt == nullptr || rt->closed.load())
        {
            return nullptr;
        }
        return rt->shared_from_this();
    }

    void destroy_runtime(lua_State* L)
    {
        Runtime* rt = fetch_runtime_pointer(L);
        if (rt != nullptr)
        {
            rt->assert_owner_thread();
            rt->shutdown(L);
        }
    }

    void unref_ref(lua_State* L, int& ref)
    {
        if (ref != LUA_NOREF && ref != LUA_REFNIL)
        {
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
        ref = LUA_NOREF;
    }

    int register_self_reference(lua_State* L, int index, bool weak)
    {
        if (index < 0)
        {
            index = lua_gettop(L) + index + 1;
        }
        if (!weak)
        {
            lua_pushvalue(L, index);
            return luaL_ref(L, LUA_REGISTRYINDEX);
        }

        int token = g_next_self_token.fetch_add(1);
        if (token < 1)
        {
            token = 1;
        }

        ensure_self_registry(L);
        lua_getfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
        lua_pushvalue(L, index);
        lua_rawseti(L, -2, token);
        lua_pop(L, 1);
        return -2 - token;
    }

    bool push_self_reference(lua_State* L, int ref)
    {
        if (ref == LUA_NOREF || ref == LUA_REFNIL)
        {
            return false;
        }
        if (!is_weak_self(ref))
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            return lua_type(L, -1) != LUA_TNIL;
        }

        int token = -2 - ref;
        ensure_self_registry(L);
        lua_getfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
        lua_rawgeti(L, -1, token);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, "selenite.self.temp");
        lua_pop(L, 2);
        lua_getfield(L, LUA_REGISTRYINDEX, "selenite.self.temp");
        lua_pushnil(L);
        lua_setfield(L, LUA_REGISTRYINDEX, "selenite.self.temp");
        if (lua_type(L, -1) == LUA_TUSERDATA)
        {
            return true;
        }
        lua_pop(L, 1);
        return false;
    }

    void unref_self_reference(lua_State* L, int& ref)
    {
        if (ref == LUA_NOREF || ref == LUA_REFNIL)
        {
            ref = LUA_NOREF;
            return;
        }
        if (is_weak_self(ref))
        {
            int token = -2 - ref;
            ensure_self_registry(L);
            lua_getfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
            lua_pushnil(L);
            lua_rawseti(L, -2, token);
            lua_pop(L, 1);
        }
        else
        {
            luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
        ref = LUA_NOREF;
    }

    void unref_all(lua_State* L, Handle& h)
    {
        unref_self_reference(L, h.self_ref);
        unref_ref(L, h.on_connect_ref);
        unref_ref(L, h.on_accept_ref);
        unref_ref(L, h.on_data_ref);
        unref_ref(L, h.on_close_ref);
        unref_ref(L, h.on_error_ref);
    }

    void push_error_table(lua_State* L, const char* code, const std::string& message)
    {
        lua_createtable(L, 0, 2);
        lua_pushstring(L, code);
        lua_setfield(L, -2, "code");
        lua_pushlstring(L, message.data(), message.size());
        lua_setfield(L, -2, "message");
    }

    std::string lua_error_message(lua_State* L, int index)
    {
        if (index < 0)
        {
            index = lua_gettop(L) + index + 1;
        }
        if (lua_type(L, index) == LUA_TSTRING || lua_type(L, index) == LUA_TNUMBER)
        {
            std::size_t length = 0;
            const char* text = lua_tolstring(L, index, &length);
            if (text != nullptr)
            {
                return std::string(text, length);
            }
        }
        switch (lua_type(L, index))
        {
            case LUA_TNIL:
                return "nil";
            case LUA_TBOOLEAN:
                return lua_toboolean(L, index) ? "true" : "false";
            case LUA_TTABLE:
                return "<table error>";
            case LUA_TFUNCTION:
                return "<function error>";
            case LUA_TUSERDATA:
            case LUA_TLIGHTUSERDATA:
                return "<userdata error>";
            case LUA_TTHREAD:
                return "<thread error>";
            default:
                return "<non-string error>";
        }
    }

    bool pcall_callback(lua_State* L, int nargs, int nresults, const char* source)
    {
        if (lua_pcall(L, nargs, nresults, 0) == 0)
        {
            return true;
        }
        std::string message = lua_error_message(L, -1);
        lua_pop(L, 1);
        report_callback_error(L, source, message);
        return false;
    }

    void report_callback_error(lua_State* L, const char* source, const char* message)
    {
        report_callback_error(L, source, std::string(message != nullptr ? message : "<non-string error>"));
    }

    void report_callback_error(lua_State* L, const char* source, const std::string& message)
    {
        const char* label = source != nullptr ? source : "callback";
        std::string text = clamp_callback_message(message);
        Runtime* rt = fetch_runtime_pointer(L);
        if (rt != nullptr && !rt->closed.load())
        {
            if (!rt->push_error(CallbackError{ std::string(label), text }))
            {
                return;
            }
        }
        std::fprintf(stderr, "selenite: %s: %s\n", label, text.c_str());
    }

    void report_callback_error(lua_State* L, const char* source)
    {
        report_callback_error(L, source, lua_error_message(L, -1));
    }

    void invoke_self(lua_State* L, const std::shared_ptr<Handle>& h, int ref, const std::function<int(lua_State*)>& push_args)
    {
        if (h->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || h->self_ref == LUA_NOREF)
        {
            return;
        }

        int top = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        if (!push_self_reference(L, h->self_ref))
        {
            lua_settop(L, top);
            return;
        }
        int nargs = 1 + (push_args ? push_args(L) : 0);
        pcall_callback(L, nargs, 0, "callback");
        lua_settop(L, top);
    }

    static void dispatch_runtime_errors(lua_State* L, Runtime& rt, std::vector<CallbackError>& errors, bool requeue_remaining)
    {
        int handler_ref = rt.on_error_ref;
        if (handler_ref == LUA_NOREF || handler_ref == LUA_REFNIL)
        {
            if (requeue_remaining)
            {
                rt.requeue_errors(errors, 0);
            }
            return;
        }
        for (std::size_t i = 0; i < errors.size(); ++i)
        {
            if (rt.on_error_ref != handler_ref)
            {
                if (requeue_remaining)
                {
                    rt.requeue_errors(errors, i);
                }
                break;
            }
            const CallbackError& error = errors[i];
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, handler_ref);
            lua_createtable(L, 0, 2);
            lua_pushlstring(L, error.source.data(), error.source.size());
            lua_setfield(L, -2, "source");
            lua_pushlstring(L, error.message.data(), error.message.size());
            lua_setfield(L, -2, "message");
            if (lua_pcall(L, 1, 0, 0) != 0)
            {
                std::string failure = lua_error_message(L, -1);
                lua_pop(L, 1);
                report_callback_error(L, "on_error", failure);
            }
            lua_settop(L, top);
        }
    }

    namespace
    {
        struct RuntimePumpOptions
        {
            std::size_t max_events = k_default_max_events;
            std::size_t max_tasks = k_default_max_tasks;
        };

        RuntimePumpOptions read_runtime_pump_options(lua_State* L, Runtime& rt, int options_index)
        {
            RuntimePumpOptions options{ rt.pump_max_events(), rt.pump_max_tasks() };
            if (options_index > 0 && lua_gettop(L) >= options_index && lua_type(L, options_index) == LUA_TTABLE)
            {
                lua_getfield(L, options_index, "max_events");
                if (lua_type(L, -1) == LUA_TNUMBER)
                {
                    long long value = static_cast<long long>(lua_tointeger(L, -1));
                    if (value > 0)
                    {
                        options.max_events = static_cast<std::size_t>(value);
                    }
                }
                lua_pop(L, 1);
                lua_getfield(L, options_index, "max_tasks");
                if (lua_type(L, -1) == LUA_TNUMBER)
                {
                    long long value = static_cast<long long>(lua_tointeger(L, -1));
                    if (value > 0)
                    {
                        options.max_tasks = static_cast<std::size_t>(value);
                    }
                }
                lua_pop(L, 1);
            }
            return options;
        }

        void push_runtime_stats(lua_State* L, const RuntimeStats& stats);

        void push_runtime_pump_stats(lua_State* L, const RuntimeStats& stats, std::size_t drained, std::size_t handles)
        {
            push_runtime_stats(L, stats);
            lua_pushinteger(L, static_cast<lua_Integer>(drained));
            lua_setfield(L, -2, "drained");
            lua_pushinteger(L, static_cast<lua_Integer>(handles));
            lua_setfield(L, -2, "handles");
        }

        void push_runtime_errors_table(lua_State* L, const std::vector<CallbackError>& errors)
        {
            lua_createtable(L, static_cast<int>(errors.size()), 0);
            for (std::size_t i = 0; i < errors.size(); ++i)
            {
                lua_createtable(L, 0, 2);
                lua_pushlstring(L, errors[i].source.data(), errors[i].source.size());
                lua_setfield(L, -2, "source");
                lua_pushlstring(L, errors[i].message.data(), errors[i].message.size());
                lua_setfield(L, -2, "message");
                lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
            }
        }
    } // namespace

    static int selenite_runtime_poll_impl(lua_State* L, int options_index)
    {
        if (g_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }

        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();

        RuntimePumpOptions options = read_runtime_pump_options(L, *rt, options_index);
        g_in_runtime = true;
        std::size_t drained = rt->drain(options.max_events);
        rt->resume_ready_tasks(L, options.max_tasks);
        g_in_runtime = false;

        push_runtime_pump_stats(L, rt->stats(), drained, rt->handle_count());
        return 1;
    }

    static int selenite_runtime_impl(lua_State* L, int options_index)
    {
        if (g_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }

        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();

        RuntimePumpOptions options = read_runtime_pump_options(L, *rt, options_index);
        g_in_runtime = true;
        std::size_t drained = rt->drain(options.max_events);
        rt->resume_ready_tasks(L, options.max_tasks);
        std::vector<CallbackError> errors = rt->take_errors();
        dispatch_runtime_errors(L, *rt, errors, false);
        g_in_runtime = false;

        push_runtime_pump_stats(L, rt->stats(), drained, rt->handle_count());
        push_runtime_errors_table(L, errors);
        return 2;
    }

    int selenite_runtime(lua_State* L)
    {
        return selenite_runtime_impl(L, 1);
    }

    int selenite_runtime_poll(lua_State* L)
    {
        return selenite_runtime_poll_impl(L, 1);
    }

    int selenite_runtime_errors(lua_State* L)
    {
        if (g_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();

        g_in_runtime = true;
        std::vector<CallbackError> errors = rt->take_errors();
        dispatch_runtime_errors(L, *rt, errors, false);
        g_in_runtime = false;
        push_runtime_errors_table(L, errors);
        return 1;
    }

    namespace
    {
        void push_runtime_stats(lua_State* L, const RuntimeStats& stats)
        {
            lua_createtable(L, 0, 18);
            lua_pushinteger(L, static_cast<lua_Integer>(stats.queued));
            lua_setfield(L, -2, "queued");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.completions));
            lua_setfield(L, -2, "completions");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.capacity));
            lua_setfield(L, -2, "capacity");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.max_events));
            lua_setfield(L, -2, "max_events");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.max_tasks));
            lua_setfield(L, -2, "max_tasks");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.errors_pending));
            lua_setfield(L, -2, "errors_pending");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.errors_dropped));
            lua_setfield(L, -2, "errors_dropped");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.errors_total));
            lua_setfield(L, -2, "errors_total");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.dropped));
            lua_setfield(L, -2, "dropped");
            lua_pushstring(L, stats.overflow == queue_overflow_mode::error ? "error" : "drop");
            lua_setfield(L, -2, "overflow");
            if (stats.last_error_queue_full)
            {
                lua_pushstring(L, "queue_full");
                lua_setfield(L, -2, "last_error");
            }
            lua_pushinteger(L, static_cast<lua_Integer>(stats.io_workers));
            lua_setfield(L, -2, "io_workers");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_budget));
            lua_setfield(L, -2, "cpu_budget");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_workers));
            lua_setfield(L, -2, "cpu_workers");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_workers_requested));
            lua_setfield(L, -2, "cpu_workers_requested");
            lua_pushboolean(L, stats.cpu_force ? 1 : 0);
            lua_setfield(L, -2, "cpu_force");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_pool_submissions));
            lua_setfield(L, -2, "cpu_pool_submissions");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_inline_fallbacks));
            lua_setfield(L, -2, "cpu_inline_fallbacks");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_queue_waits));
            lua_setfield(L, -2, "cpu_queue_waits");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_cancellations));
            lua_setfield(L, -2, "cpu_cancellations");
            lua_pushinteger(L, static_cast<lua_Integer>(stats.cpu_rejected_jobs));
            lua_setfield(L, -2, "cpu_rejected_jobs");
        }
    } // namespace

    int selenite_runtime_call(lua_State* L)
    {
        return selenite_runtime_impl(L, 2);
    }

    int selenite_runtime_on_error(lua_State* L)
    {
        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();

        int index = lua_istable(L, 1) ? 2 : 1;
        if (lua_isfunction(L, index))
        {
            lua_pushvalue(L, index);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            int previous = rt->on_error_ref;
            rt->on_error_ref = ref;
            if (previous != LUA_NOREF)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, previous);
            }
            lua_pushboolean(L, 1);
            return 1;
        }
        if (lua_is_removal_sentinel(L, index))
        {
            int previous = rt->on_error_ref;
            rt->on_error_ref = LUA_NOREF;
            if (previous != LUA_NOREF)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, previous);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        lua_pushnil(L);
        lua_pushstring(L, "invalid_argument");
        return 2;
    }

    int selenite_runtime_configure(lua_State* L)
    {
        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();
        if (!lua_istable(L, 1))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, "configure expects a table");
            return 3;
        }

        std::size_t capacity = rt->capacity();
        std::size_t pump_max_events = rt->pump_max_events();
        std::size_t pump_max_tasks = rt->pump_max_tasks();
        std::size_t max_errors = rt->error_max_entries();
        std::size_t max_error_bytes = rt->error_max_bytes();
        queue_overflow_mode mode = rt->overflow_mode_value();
        bool has_io_threads = false;
        bool io_threads_auto = false;
        std::size_t io_threads_count = 0;
        bool has_cpu_threads = false;
        bool cpu_threads_auto = false;
        bool cpu_threads_off = false;
        std::size_t cpu_threads_count = 0;
        bool has_cpu_force = false;
        bool cpu_force = false;

        lua_getfield(L, 1, "capacity");
        if (!lua_isnil(L, -1))
        {
            if (lua_type(L, -1) != LUA_TNUMBER)
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "capacity must be a positive integer");
                return 3;
            }
            lua_Integer value = lua_tointeger(L, -1);
            if (value < 1 || static_cast<std::size_t>(value) > k_max_queue_capacity)
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "capacity is out of range");
                return 3;
            }
            capacity = static_cast<std::size_t>(value);
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "overflow");
        if (!lua_isnil(L, -1))
        {
            if (lua_type(L, -1) != LUA_TSTRING)
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "overflow must be 'drop' or 'error'");
                return 3;
            }
            std::size_t length = 0;
            const char* value = lua_tolstring(L, -1, &length);
            std::string text(value != nullptr ? value : "", value != nullptr ? length : 0);
            if (text == "drop")
            {
                mode = queue_overflow_mode::drop;
            }
            else if (text == "error")
            {
                mode = queue_overflow_mode::error;
            }
            else
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "overflow must be 'drop' or 'error'");
                return 3;
            }
        }
        lua_pop(L, 1);

        auto read_pump_field = [&](const char* field, const char* message, std::size_t& out) -> bool {
            lua_getfield(L, 1, field);
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            if (lua_type(L, -1) != LUA_TNUMBER)
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, message);
                return false;
            }
            const double raw = static_cast<double>(lua_tonumber(L, -1));
            lua_pop(L, 1);
            if (!std::isfinite(raw) || raw != std::floor(raw) || raw < 1.0 || raw > static_cast<double>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, message);
                return false;
            }
            out = static_cast<std::size_t>(raw);
            return true;
        };

        if (!read_pump_field("max_events", "max_events must be a positive integer", pump_max_events))
        {
            return 3;
        }
        if (!read_pump_field("max_tasks", "max_tasks must be a positive integer", pump_max_tasks))
        {
            return 3;
        }
        if (!read_pump_field("max_errors", "max_errors must be a positive integer", max_errors))
        {
            return 3;
        }
        if (!read_pump_field("max_error_bytes", "max_error_bytes must be a positive integer", max_error_bytes))
        {
            return 3;
        }
        if (max_errors > k_limit_max_callback_errors)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, "max_errors is out of range");
            return 3;
        }
        if (max_error_bytes > k_limit_max_callback_error_bytes)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            lua_pushstring(L, "max_error_bytes is out of range");
            return 3;
        }

        lua_getfield(L, 1, "io_threads");
        if (!lua_isnil(L, -1))
        {
            has_io_threads = true;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                std::string text(value != nullptr ? value : "", value != nullptr ? length : 0);
                if (text == "auto")
                {
                    io_threads_auto = true;
                }
                else
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    lua_pushstring(L, "io_threads must be 'auto' or a positive integer");
                    return 3;
                }
            }
            else if (lua_type(L, -1) == LUA_TNUMBER)
            {
                const double raw = static_cast<double>(lua_tonumber(L, -1));
                if (!std::isfinite(raw) || raw != std::floor(raw) || raw < 1.0 || raw > static_cast<double>(k_max_io_workers))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    lua_pushstring(L, "io_threads must be 'auto' or a positive integer");
                    return 3;
                }
                io_threads_count = static_cast<std::size_t>(raw);
            }
            else
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "io_threads must be 'auto' or a positive integer");
                return 3;
            }
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "cpu_threads");
        if (!lua_isnil(L, -1))
        {
            has_cpu_threads = true;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                std::string text(value != nullptr ? value : "", value != nullptr ? length : 0);
                if (text == "auto")
                {
                    cpu_threads_auto = true;
                }
                else if (text == "off" || text == "0")
                {
                    cpu_threads_off = true;
                }
                else
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    lua_pushstring(L, "cpu_threads must be 'off', 'auto', or a positive integer");
                    return 3;
                }
            }
            else if (lua_type(L, -1) == LUA_TNUMBER)
            {
                const double raw = static_cast<double>(lua_tonumber(L, -1));
                if (!std::isfinite(raw) || raw != std::floor(raw) || raw < 0.0 || raw > static_cast<double>(k_max_cpu_workers))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    lua_pushstring(L, "cpu_threads must be 'off', 'auto', or a positive integer");
                    return 3;
                }
                cpu_threads_count = static_cast<std::size_t>(raw);
            }
            else
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "cpu_threads must be 'off', 'auto', or a positive integer");
                return 3;
            }
        }
        lua_pop(L, 1);

        lua_getfield(L, 1, "cpu_force");
        if (!lua_isnil(L, -1))
        {
            if (lua_type(L, -1) != LUA_TBOOLEAN)
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                lua_pushstring(L, "cpu_force must be a boolean");
                return 3;
            }
            has_cpu_force = true;
            cpu_force = lua_toboolean(L, -1) != 0;
        }
        lua_pop(L, 1);

        if (has_io_threads)
        {
            std::string error;
            const bool ok = io_threads_auto ? rt->configure_io_threads_auto(&error) : rt->configure_io_threads(io_threads_count, &error);
            if (!ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, "busy");
                lua_pushlstring(L, error.data(), error.size());
                return 3;
            }
        }

        if (has_cpu_threads)
        {
            std::string error;
            bool ok = false;
            const bool effective_force = has_cpu_force ? cpu_force : rt->stats().cpu_force;
            if (cpu_threads_auto)
            {
                ok = rt->configure_cpu_threads_auto(&error);
            }
            else if (cpu_threads_off)
            {
                ok = rt->configure_cpu_threads(static_cast<std::size_t>(0), effective_force, &error);
            }
            else
            {
                ok = rt->configure_cpu_threads(cpu_threads_count, effective_force, &error);
            }
            if (!ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, "busy");
                lua_pushlstring(L, error.data(), error.size());
                return 3;
            }
        }
        else if (has_cpu_force)
        {
            std::string error;
            if (!rt->configure_cpu_force(cpu_force, &error))
            {
                lua_pushnil(L);
                lua_pushstring(L, "busy");
                lua_pushlstring(L, error.data(), error.size());
                return 3;
            }
        }

        rt->configure(capacity, mode);
        rt->configure_pump(pump_max_events, pump_max_tasks);
        rt->configure_errors(max_errors, max_error_bytes);
        push_runtime_stats(L, rt->stats());
        return 1;
    }

    int selenite_runtime_stats(lua_State* L)
    {
        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();
        push_runtime_stats(L, rt->stats());
        return 1;
    }

    int selenite_runtime_wait(lua_State* L)
    {
        if (g_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        rt->assert_owner_thread();

        bool has_timeout = false;
        double timeout = 0.0;
        if (!lua_isnoneornil(L, 1))
        {
            if (lua_type(L, 1) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            timeout = static_cast<double>(lua_tonumber(L, 1));
            if (!std::isfinite(timeout) || timeout < 0.0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            has_timeout = true;
        }
        auto deadline = std::chrono::steady_clock::now()
            + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(timeout));
        const bool ready = rt->wait_for_work(has_timeout, deadline);
        lua_pushboolean(L, ready ? 1 : 0);
        return 1;
    }

    int util_now(lua_State* L)
    {
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        double seconds = std::chrono::duration<double>(now).count();
        lua_pushnumber(L, seconds);
        return 1;
    }

    int util_sleep(lua_State* L)
    {
        double seconds = static_cast<double>(luaL_checknumber(L, 1));
        if (seconds < 0.0)
        {
            seconds = 0.0;
        }
        std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
        return 0;
    }

    namespace
    {
        struct AwaitContext
        {
            lua_State* co = nullptr;
            int coroutine_ref = LUA_NOREF;
            bool alive = true;
            bool pending = false;
            int nargs = 0;
        };

        struct AwaitContextBox
        {
            std::shared_ptr<AwaitContext> context;
        };

        int await_context_gc(lua_State* L)
        {
            AwaitContextBox* box = static_cast<AwaitContextBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~AwaitContextBox();
            }
            return 0;
        }

        void ensure_await_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.await.context") != 0)
            {
                lua_pushcclosure(L, &await_context_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        void push_await_context(lua_State* L, const std::shared_ptr<AwaitContext>& context)
        {
            ensure_await_metatable(L);
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(AwaitContextBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(AwaitContextBox));
#endif
            new (memory) AwaitContextBox{ context };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.await.context");
            lua_setmetatable(L, -2);
        }

        int await_resume(lua_State* L)
        {
            AwaitContextBox* box = static_cast<AwaitContextBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            std::shared_ptr<AwaitContext> context = box != nullptr ? box->context : nullptr;
            if (!context || !context->alive || context->pending)
            {
                return 0;
            }
            int nargs = lua_gettop(L);
            if (nargs > 0)
            {
                lua_xmove(L, context->co, nargs);
            }
            context->nargs = nargs;
            context->pending = true;
            return 0;
        }

        int resume_coroutine(lua_State* co, int nargs)
        {
#if defined(DYN_SOL_USE_LUA54)
            int nresults = 0;
            return lua_resume(co, nullptr, nargs, &nresults);
#elif defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53)
            return lua_resume(co, nullptr, nargs);
#else
            return lua_resume(co, nargs);
#endif
        }

        void extract_coroutine_error(lua_State* co, std::string& message, std::string& traceback)
        {
            message = "coroutine error";
            if (co != nullptr && lua_gettop(co) >= 1)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(co, -1, &length);
                if (value != nullptr)
                {
                    message.assign(value, length);
                }
            }

            traceback = message;
            if (co != nullptr)
            {
                lua_getglobal(co, "debug");
                if (lua_istable(co, -1))
                {
                    lua_getfield(co, -1, "traceback");
                    if (lua_isfunction(co, -1))
                    {
                        lua_pushlstring(co, message.data(), message.size());
                        if (lua_pcall(co, 1, 1, 0) == 0)
                        {
                            std::size_t length = 0;
                            const char* value = lua_tolstring(co, -1, &length);
                            if (value != nullptr)
                            {
                                traceback.assign(value, length);
                            }
                        }
                    }
                }
                lua_settop(co, 0);
            }
        }

        void push_coroutine_error(lua_State* L, lua_State* co)
        {
            std::string message;
            std::string traceback;
            extract_coroutine_error(co, message, traceback);
            lua_pushnil(L);
            lua_pushlstring(L, message.data(), message.size());
            lua_pushlstring(L, traceback.data(), traceback.size());
        }

        struct TaskResumeBox
        {
            std::weak_ptr<TaskState> task;
        };

        int task_resume_box_gc(lua_State* L)
        {
            TaskResumeBox* box = static_cast<TaskResumeBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~TaskResumeBox();
            }
            return 0;
        }

        void ensure_task_resume_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.task.resume") != 0)
            {
                lua_pushcclosure(L, &task_resume_box_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        void push_task_resume_box(lua_State* L, const std::shared_ptr<TaskState>& task)
        {
            ensure_task_resume_metatable(L);
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(TaskResumeBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(TaskResumeBox));
#endif
            new (memory) TaskResumeBox{ task };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.task.resume");
            lua_setmetatable(L, -2);
        }

        int task_resume_callback(lua_State* L)
        {
            TaskResumeBox* box = static_cast<TaskResumeBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            std::shared_ptr<TaskState> task = box != nullptr ? box->task.lock() : nullptr;
            if (!task || !task->alive || task->cancelled || !task->awaiting || task->co == nullptr)
            {
                lua_settop(L, 0);
                return 0;
            }
            int nargs = lua_gettop(L);
            if (nargs > 0)
            {
                lua_xmove(L, task->co, nargs);
            }
            task->resume_nargs = nargs;
            task->awaiting = false;
            task->first_resume = false;
            if (auto rt = task->runtime.lock())
            {
                rt->mark_task_ready(task);
            }
            return 0;
        }

        void pump_runtime_once(lua_State* L)
        {
            if (g_in_runtime)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                return;
            }
            g_in_runtime = true;
            rt->drain(rt->pump_max_events());
            rt->resume_ready_tasks(L, rt->pump_max_tasks());
            if (rt->on_error_ref != LUA_NOREF)
            {
                std::vector<CallbackError> errors = rt->take_errors();
                dispatch_runtime_errors(L, *rt, errors, true);
            }
            g_in_runtime = false;
        }

        void wait_for_runtime_work(lua_State* L, bool has_timeout, std::chrono::steady_clock::time_point deadline)
        {
            if (auto rt = get_runtime(L))
            {
                rt->wait_for_work(has_timeout, deadline, false);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        struct PromiseState : std::enable_shared_from_this<PromiseState>, EventTargetBase
        {
            struct Waiter
            {
                int resume_ref = LUA_NOREF;
            };

            std::weak_ptr<Runtime> runtime;
            lua_State* lua_owner = nullptr;
            bool resolved = false;
            bool settled = false;
            bool success = false;
            bool handled = false;
            bool rejection_reported = false;
            int value_ref = LUA_NOREF;
            int error_ref = LUA_NOREF;
            std::shared_ptr<PromiseState> adopting;
            std::vector<Waiter> waiters;
            std::vector<std::weak_ptr<PromiseState>> adopters;
            std::vector<int> on_result_refs;
            std::vector<int> on_error_refs;
            std::vector<int> on_settle_refs;
            std::shared_ptr<asio::steady_timer> timer;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;

            ~PromiseState()
            {
                auto timer_local = std::move(timer);
                if (timer_local)
                {
                    auto rt = runtime.lock();
                    if (rt)
                    {
                        asio::post(rt->io, [timer_local]() { timer_local->cancel(); });
                    }
                }
                release_refs();
            }

            void release_refs()
            {
                if (lua_owner == nullptr)
                {
                    value_ref = LUA_NOREF;
                    error_ref = LUA_NOREF;
                    waiters.clear();
                    on_result_refs.clear();
                    on_error_refs.clear();
                    on_settle_refs.clear();
                    return;
                }
                if (value_ref != LUA_NOREF)
                {
                    luaL_unref(lua_owner, LUA_REGISTRYINDEX, value_ref);
                    value_ref = LUA_NOREF;
                }
                if (error_ref != LUA_NOREF)
                {
                    luaL_unref(lua_owner, LUA_REGISTRYINDEX, error_ref);
                    error_ref = LUA_NOREF;
                }
                for (auto& waiter : waiters)
                {
                    if (waiter.resume_ref != LUA_NOREF)
                    {
                        luaL_unref(lua_owner, LUA_REGISTRYINDEX, waiter.resume_ref);
                        waiter.resume_ref = LUA_NOREF;
                    }
                }
                waiters.clear();
                for (int& ref : on_result_refs)
                {
                    luaL_unref(lua_owner, LUA_REGISTRYINDEX, ref);
                    ref = LUA_NOREF;
                }
                on_result_refs.clear();
                for (int& ref : on_error_refs)
                {
                    luaL_unref(lua_owner, LUA_REGISTRYINDEX, ref);
                    ref = LUA_NOREF;
                }
                on_error_refs.clear();
                for (int& ref : on_settle_refs)
                {
                    luaL_unref(lua_owner, LUA_REGISTRYINDEX, ref);
                    ref = LUA_NOREF;
                }
                on_settle_refs.clear();
            }

            void push_ref(lua_State* L, int ref) const
            {
                if (ref == LUA_NOREF || ref == LUA_REFNIL)
                {
                    lua_pushnil(L);
                }
                else
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                }
            }

            void push_value(lua_State* L) const
            {
                push_ref(L, value_ref);
            }

            void push_error(lua_State* L) const
            {
                push_ref(L, error_ref);
            }

            void push_result(lua_State* L) const
            {
                push_value(L);
                if (success)
                {
                    lua_pushnil(L);
                }
                else
                {
                    push_error(L);
                }
            }
        };

        struct PromiseBox
        {
            std::shared_ptr<PromiseState> state;
        };

        void promise_cancel_timer(const std::shared_ptr<PromiseState>& state);
        void promise_schedule_delivery(const std::shared_ptr<PromiseState>& state);
        bool promise_settle(const std::shared_ptr<PromiseState>& state, lua_State* L, bool success, int value_idx, int error_idx);
        void promise_settle_reject_table(
            lua_State* L, const std::shared_ptr<PromiseState>& state, const char* code, const std::string& message, const std::string* traceback);
        int promise_index(lua_State* L);
        int promise_gc(lua_State* L);
        int promise_resolve(lua_State* L);

        void ensure_promise_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.util.promise") != 0)
            {
                lua_pushcclosure(L, &promise_gc, 0);
                lua_setfield(L, -2, "__gc");
                lua_pushcclosure(L, &promise_index, 0);
                lua_setfield(L, -2, "__index");
            }
            lua_pop(L, 1);
        }

        void push_promise_userdata(lua_State* L, const std::shared_ptr<PromiseState>& state)
        {
            ensure_promise_metatable(L);
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(PromiseBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(PromiseBox));
#endif
            new (memory) PromiseBox{ state };
            luaL_getmetatable(L, "selenite.util.promise");
            lua_setmetatable(L, -2);
        }

        PromiseBox* check_promise_box(lua_State* L, int index)
        {
            return static_cast<PromiseBox*>(luaL_checkudata(L, index, "selenite.util.promise"));
        }

        std::shared_ptr<PromiseState> test_promise_state(lua_State* L, int index)
        {
            if (lua_type(L, index) != LUA_TUSERDATA)
            {
                return nullptr;
            }
            if (!lua_getmetatable(L, index))
            {
                return nullptr;
            }
            luaL_getmetatable(L, "selenite.util.promise");
            bool match = lua_rawequal(L, -1, -2) != 0;
            lua_pop(L, 2);
            if (!match)
            {
                return nullptr;
            }
            PromiseBox* box = static_cast<PromiseBox*>(lua_touserdata(L, index));
            return box != nullptr ? box->state : nullptr;
        }

        int promise_make_ref(lua_State* src, int index)
        {
            if (src == nullptr || index <= 0 || lua_isnoneornil(src, index))
            {
                return LUA_NOREF;
            }
            lua_pushvalue(src, index);
            return luaL_ref(src, LUA_REGISTRYINDEX);
        }

        void promise_cancel_timer(const std::shared_ptr<PromiseState>& state)
        {
            if (!state || !state->timer)
            {
                return;
            }
            auto timer = std::move(state->timer);
            auto rt = state->runtime.lock();
            if (rt)
            {
                asio::post(rt->io, [timer]() { timer->cancel(); });
            }
        }

        bool promise_cycle_check(const std::shared_ptr<PromiseState>& origin, const std::shared_ptr<PromiseState>& target)
        {
            auto current = target;
            int guard = 0;
            while (current && guard++ < 4096)
            {
                if (current.get() == origin.get())
                {
                    return true;
                }
                current = current->adopting;
            }
            return false;
        }

        struct PromiseWeakBox
        {
            std::weak_ptr<PromiseState> state;
        };

        int promise_weak_gc(lua_State* L)
        {
            PromiseWeakBox* box = static_cast<PromiseWeakBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~PromiseWeakBox();
            }
            return 0;
        }

        void ensure_promise_weak_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.util.promise.weak") != 0)
            {
                lua_pushcclosure(L, &promise_weak_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        void push_promise_weak_box(lua_State* L, const std::shared_ptr<PromiseState>& state)
        {
            ensure_promise_weak_metatable(L);
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(PromiseWeakBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(PromiseWeakBox));
#endif
            new (memory) PromiseWeakBox{ state };
            luaL_getmetatable(L, "selenite.util.promise.weak");
            lua_setmetatable(L, -2);
        }

        int promise_adopt_target_resolver(lua_State* L)
        {
            PromiseWeakBox* box = static_cast<PromiseWeakBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            std::shared_ptr<PromiseState> state = box != nullptr ? box->state.lock() : nullptr;
            if (!state || state->settled)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            int top = lua_gettop(L);
            bool has_value = top >= 1;
            bool has_error = top >= 2 && !lua_isnil(L, 2);
            bool result = promise_settle(state, L, !has_error, has_value ? 1 : 0, has_error ? 2 : 0);
            lua_pushboolean(L, result ? 1 : 0);
            return 1;
        }

        bool promise_try_adopt_awaitable(lua_State* L, const std::shared_ptr<PromiseState>& state, int value_index)
        {
            int value_type = lua_type(L, value_index);
            if (value_type != LUA_TUSERDATA && value_type != LUA_TTABLE)
            {
                return false;
            }
            lua_getfield(L, value_index, "await");
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                return false;
            }
            lua_pop(L, 1);
            auto rt = state->runtime.lock();
            if (!rt)
            {
                return false;
            }
            int base_top = lua_gettop(L);
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.util.promise.adopt_fn");
            if (!lua_isfunction(L, -1))
            {
                lua_pop(L, 1);
                const char* code = "return function(value, resolve)\n local result, err = value:await()\n return resolve(result, err)\nend";
                if (luaL_loadstring(L, code) != 0)
                {
                    lua_pop(L, 1);
                    return false;
                }
                if (lua_pcall(L, 0, 1, 0) != 0)
                {
                    lua_pop(L, 1);
                    return false;
                }
                lua_pushvalue(L, -1);
                lua_setfield(L, LUA_REGISTRYINDEX, "selenite.util.promise.adopt_fn");
            }
            state->resolved = true;
            lua_pushvalue(L, value_index);
            push_promise_weak_box(L, state);
            lua_pushcclosure(L, &promise_adopt_target_resolver, 1);
            auto on_complete = [](lua_State*, lua_State*) {};
            auto on_error = [state](lua_State* L, const std::string& message, const std::string& traceback) {
                if (!state)
                {
                    return;
                }
                if (state->settled)
                {
                    report_callback_error(L, "promise", traceback.empty() ? message : traceback);
                    return;
                }
                int top = lua_gettop(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "lua_error");
                lua_setfield(L, -2, "code");
                lua_pushlstring(L, message.data(), message.size());
                lua_setfield(L, -2, "message");
                lua_pushlstring(L, traceback.data(), traceback.size());
                lua_setfield(L, -2, "traceback");
                int error_idx = lua_gettop(L);
                promise_settle(state, L, false, 0, error_idx);
                lua_settop(L, top);
            };
            rt->start_task(L, 2, on_complete, on_error);
            lua_settop(L, base_top);
            return true;
        }

        void promise_adopt(lua_State* L, const std::shared_ptr<PromiseState>& state, const std::shared_ptr<PromiseState>& other)
        {
            other->handled = true;
            if (other->settled)
            {
                int top = lua_gettop(L);
                other->push_value(L);
                int value_idx = lua_gettop(L);
                if (other->success)
                {
                    lua_pushnil(L);
                }
                else
                {
                    other->push_error(L);
                }
                int error_idx = lua_gettop(L);
                promise_settle(state, L, other->success, value_idx, error_idx);
                lua_settop(L, top);
                return;
            }
            state->resolved = true;
            state->adopting = other;
            other->adopters.push_back(state);
        }

        bool promise_settle(const std::shared_ptr<PromiseState>& state, lua_State* L, bool success, int value_idx, int error_idx)
        {
            if (!state || state->settled || state->closed.load())
            {
                return false;
            }
            state->settled = true;
            state->resolved = true;
            state->success = success;
            state->value_ref = promise_make_ref(L, value_idx);
            state->error_ref = success ? LUA_NOREF : promise_make_ref(L, error_idx);
            state->adopting.reset();
            promise_cancel_timer(state);

            std::vector<std::weak_ptr<PromiseState>> adopters = std::move(state->adopters);
            state->adopters.clear();
            for (auto& weak : adopters)
            {
                auto adopter = weak.lock();
                if (!adopter || adopter->settled)
                {
                    continue;
                }
                adopter->adopting.reset();
                int top = lua_gettop(L);
                state->push_value(L);
                int value_idx2 = lua_gettop(L);
                if (state->success)
                {
                    lua_pushnil(L);
                }
                else
                {
                    state->push_error(L);
                }
                int error_idx2 = lua_gettop(L);
                promise_settle(adopter, L, state->success, value_idx2, error_idx2);
                lua_settop(L, top);
            }

            promise_schedule_delivery(state);
            return true;
        }

        void promise_settle_reject_table(
            lua_State* L, const std::shared_ptr<PromiseState>& state, const char* code, const std::string& message, const std::string* traceback)
        {
            int top = lua_gettop(L);
            lua_createtable(L, 0, traceback != nullptr ? 3 : 2);
            lua_pushstring(L, code != nullptr ? code : "promise_error");
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            if (traceback != nullptr)
            {
                lua_pushlstring(L, traceback->data(), traceback->size());
                lua_setfield(L, -2, "traceback");
            }
            int error_idx = lua_gettop(L);
            promise_settle(state, L, false, 0, error_idx);
            lua_settop(L, top);
        }

        bool promise_resolve_values(
            lua_State* L, const std::shared_ptr<PromiseState>& state, bool has_value, int value_idx, bool has_error, int error_idx)
        {
            if (!state || state->resolved || state->settled)
            {
                return false;
            }
            if (has_error)
            {
                return promise_settle(state, L, false, has_value ? value_idx : 0, error_idx);
            }
            if (has_value)
            {
                auto other = test_promise_state(L, value_idx);
                if (other)
                {
                    if (other.get() == state.get() || promise_cycle_check(state, other))
                    {
                        promise_settle_reject_table(L, state, "invalid_argument", "promise adoption cycle", nullptr);
                        return true;
                    }
                    promise_adopt(L, state, other);
                    return true;
                }
                if (promise_try_adopt_awaitable(L, state, value_idx))
                {
                    return true;
                }
                return promise_settle(state, L, true, value_idx, 0);
            }
            return promise_settle(state, L, true, 0, 0);
        }

        std::string promise_error_text(lua_State* L, const std::shared_ptr<PromiseState>& state)
        {
            if (!state || state->error_ref == LUA_NOREF || state->error_ref == LUA_REFNIL)
            {
                return "promise rejected";
            }
            int top = lua_gettop(L);
            state->push_error(L);
            std::string text = "promise rejected";
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                if (value != nullptr)
                {
                    text.assign(value, length);
                }
            }
            else if (lua_type(L, -1) == LUA_TTABLE)
            {
                lua_getfield(L, -1, "message");
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, -1, &length);
                    if (value != nullptr)
                    {
                        text.assign(value, length);
                    }
                }
                lua_pop(L, 1);
            }
            lua_settop(L, top);
            return text;
        }

        void promise_invoke_callback(lua_State* L, const std::shared_ptr<PromiseState>& state, int ref, int arg_kind)
        {
            int top = lua_gettop(L);
            if (arg_kind == 1)
            {
                if (!state->success)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                    return;
                }
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                luaL_unref(L, LUA_REGISTRYINDEX, ref);
                state->push_value(L);
                if (lua_pcall(L, 1, 0, 0) != 0)
                {
                    const char* message = lua_tolstring(L, -1, nullptr);
                    report_callback_error(L, "promise", message);
                }
            }
            else if (arg_kind == 2)
            {
                if (state->success)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                    return;
                }
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                luaL_unref(L, LUA_REGISTRYINDEX, ref);
                state->push_error(L);
                if (lua_pcall(L, 1, 0, 0) != 0)
                {
                    const char* message = lua_tolstring(L, -1, nullptr);
                    report_callback_error(L, "promise", message);
                }
            }
            else
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                luaL_unref(L, LUA_REGISTRYINDEX, ref);
                state->push_value(L);
                if (state->success)
                {
                    lua_pushnil(L);
                }
                else
                {
                    state->push_error(L);
                }
                if (lua_pcall(L, 2, 0, 0) != 0)
                {
                    const char* message = lua_tolstring(L, -1, nullptr);
                    report_callback_error(L, "promise", message);
                }
            }
            lua_settop(L, top);
        }

        void promise_deliver(lua_State* L, const std::shared_ptr<PromiseState>& state)
        {
            if (!state)
            {
                return;
            }
            std::vector<int> on_result = std::move(state->on_result_refs);
            state->on_result_refs.clear();
            std::vector<int> on_error = std::move(state->on_error_refs);
            state->on_error_refs.clear();
            std::vector<int> on_settle = std::move(state->on_settle_refs);
            state->on_settle_refs.clear();
            std::vector<PromiseState::Waiter> waiters = std::move(state->waiters);
            state->waiters.clear();

            for (int ref : on_result)
            {
                promise_invoke_callback(L, state, ref, 1);
            }
            for (int ref : on_error)
            {
                promise_invoke_callback(L, state, ref, 2);
            }
            for (int ref : on_settle)
            {
                promise_invoke_callback(L, state, ref, 3);
            }
            for (auto& waiter : waiters)
            {
                if (waiter.resume_ref == LUA_NOREF || waiter.resume_ref == LUA_REFNIL)
                {
                    continue;
                }
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, waiter.resume_ref);
                luaL_unref(L, LUA_REGISTRYINDEX, waiter.resume_ref);
                waiter.resume_ref = LUA_NOREF;
                state->push_value(L);
                if (state->success)
                {
                    lua_pushnil(L);
                }
                else
                {
                    state->push_error(L);
                }
                if (lua_pcall(L, 2, 0, 0) != 0)
                {
                    const char* message = lua_tolstring(L, -1, nullptr);
                    report_callback_error(L, "promise", message);
                }
                lua_settop(L, top);
            }
            if (!state->success && !state->handled && !state->rejection_reported)
            {
                state->rejection_reported = true;
                std::string text = "unhandled promise rejection: " + promise_error_text(L, state);
                report_callback_error(L, "promise", text);
            }
        }

        bool PromiseState::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<PromiseState> state = std::static_pointer_cast<PromiseState>(self);
            if (std::holds_alternative<PromiseDeliveryEvent>(payload))
            {
                promise_deliver(L, state);
                return true;
            }
            if (std::holds_alternative<PromiseTimeoutEvent>(payload))
            {
                if (!state->settled && !state->closed.load())
                {
                    promise_settle_reject_table(L, state, "timeout", "promise timed out", nullptr);
                }
                return true;
            }
            return false;
        }

        void promise_schedule_delivery(const std::shared_ptr<PromiseState>& state)
        {
            auto rt = state ? state->runtime.lock() : nullptr;
            if (!rt || state->closed.load())
            {
                return;
            }
            PromiseDeliveryEvent event;
            event.target = make_event_target(*state);
            rt->post_completion_event(make_stabilized_event(std::move(event)));
        }

        int promise_resolve(lua_State* L)
        {
            PromiseBox* box = static_cast<PromiseBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            if (!box || !box->state)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            int top = lua_gettop(L);
            bool has_value = top >= 1;
            bool has_error = top >= 2 && !lua_isnil(L, 2);
            bool result = promise_resolve_values(L, box->state, has_value, 1, has_error, 2);
            lua_pushboolean(L, result ? 1 : 0);
            return 1;
        }

        int promise_await_thunk(lua_State* L)
        {
            PromiseBox* box = static_cast<PromiseBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            if (!box || !box->state || !lua_isfunction(L, 1))
            {
                lua_settop(L, 0);
                return 0;
            }
            auto state = box->state;
            state->handled = true;
            if (state->settled)
            {
                lua_pushvalue(L, 1);
                state->push_result(L);
                if (lua_pcall(L, 2, 0, 0) != 0)
                {
                    const char* message = lua_tolstring(L, -1, nullptr);
                    report_callback_error(L, "promise", message);
                }
                lua_settop(L, 0);
                return 0;
            }
            lua_pushvalue(L, 1);
            int resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            state->waiters.push_back(PromiseState::Waiter{ resume_ref });
            lua_settop(L, 0);
            return 0;
        }

        int promise_await(lua_State* L)
        {
            PromiseBox* box = check_promise_box(L, 1);
            if (!box || !box->state)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto state = box->state;
            state->handled = true;
            if (state->settled)
            {
                state->push_result(L);
                return 2;
            }
            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &promise_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int promise_cancel(lua_State* L)
        {
            PromiseBox* box = check_promise_box(L, 1);
            if (!box || !box->state)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            auto state = box->state;
            if (state->settled)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            promise_settle_reject_table(L, state, "cancelled", "promise cancelled", nullptr);
            lua_pushboolean(L, 1);
            return 1;
        }

        int promise_is_settled(lua_State* L)
        {
            PromiseBox* box = check_promise_box(L, 1);
            lua_pushboolean(L, box && box->state && box->state->settled ? 1 : 0);
            return 1;
        }

        int promise_is_pending(lua_State* L)
        {
            PromiseBox* box = check_promise_box(L, 1);
            lua_pushboolean(L, box && box->state && !box->state->settled ? 1 : 0);
            return 1;
        }

        int promise_register_callback(lua_State* L, int kind)
        {
            PromiseBox* box = check_promise_box(L, 1);
            luaL_checktype(L, 2, LUA_TFUNCTION);
            if (!box || !box->state)
            {
                lua_pushvalue(L, 1);
                return 1;
            }
            auto state = box->state;
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            if (kind == 1)
            {
                state->on_result_refs.push_back(ref);
            }
            else if (kind == 2)
            {
                state->handled = true;
                state->on_error_refs.push_back(ref);
            }
            else
            {
                state->handled = true;
                state->on_settle_refs.push_back(ref);
            }
            if (state->settled)
            {
                promise_schedule_delivery(state);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int promise_on_result(lua_State* L)
        {
            return promise_register_callback(L, 1);
        }

        int promise_on_error(lua_State* L)
        {
            return promise_register_callback(L, 2);
        }

        int promise_on_settle(lua_State* L)
        {
            return promise_register_callback(L, 3);
        }

        int promise_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "await") == 0)
                {
                    fn = &promise_await;
                }
                else if (std::strcmp(key, "cancel") == 0)
                {
                    fn = &promise_cancel;
                }
                else if (std::strcmp(key, "is_settled") == 0)
                {
                    fn = &promise_is_settled;
                }
                else if (std::strcmp(key, "is_pending") == 0)
                {
                    fn = &promise_is_pending;
                }
                else if (std::strcmp(key, "on_result") == 0)
                {
                    fn = &promise_on_result;
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = &promise_on_error;
                }
                else if (std::strcmp(key, "on_settle") == 0)
                {
                    fn = &promise_on_settle;
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        int promise_gc(lua_State* L)
        {
            PromiseBox* box = static_cast<PromiseBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<PromiseState> state = box->state;
                if (state)
                {
                    state->closed.store(true);
                    if (auto rt = state->runtime.lock())
                    {
                        rt->remove_event_target(state->id);
                    }
                    state->release_refs();
                    state->lua_owner = nullptr;
                }
                box->~PromiseBox();
            }
            return 0;
        }

        void promise_register_option_callbacks(lua_State* L, int options_index, const std::shared_ptr<PromiseState>& state)
        {
            if (options_index <= 0 || !lua_istable(L, options_index))
            {
                return;
            }
            auto register_one = [&](const char* field, int kind) {
                lua_getfield(L, options_index, field);
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, -1);
                    int ref = luaL_ref(L, LUA_REGISTRYINDEX);
                    if (kind == 1)
                    {
                        state->on_result_refs.push_back(ref);
                    }
                    else if (kind == 2)
                    {
                        state->handled = true;
                        state->on_error_refs.push_back(ref);
                    }
                    else
                    {
                        state->handled = true;
                        state->on_settle_refs.push_back(ref);
                    }
                }
                lua_pop(L, 1);
            };
            register_one("on_result", 1);
            register_one("on_error", 2);
            register_one("on_settle", 3);
        }

    } // namespace

    int util_await(lua_State* L)
    {
        if (g_in_runtime)
        {
            lua_pushnil(L);
            lua_pushstring(L, "reentrant");
            return 2;
        }
        if (auto promise = test_promise_state(L, 1))
        {
            bool has_timeout = false;
            double timeout = 0.0;
            if (!lua_isnoneornil(L, 2))
            {
                if (lua_type(L, 2) != LUA_TNUMBER)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                timeout = static_cast<double>(lua_tonumber(L, 2));
                if (!std::isfinite(timeout) || timeout < 0.0)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                has_timeout = true;
            }
            promise->handled = true;
            auto deadline = std::chrono::steady_clock::now()
                + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(timeout));
            while (!promise->settled)
            {
                pump_runtime_once(L);
                if (promise->settled)
                {
                    break;
                }
                if (has_timeout && std::chrono::steady_clock::now() >= deadline)
                {
                    lua_pushnil(L);
                    lua_createtable(L, 0, 2);
                    lua_pushstring(L, "timeout");
                    lua_setfield(L, -2, "code");
                    lua_pushstring(L, "await timeout");
                    lua_setfield(L, -2, "message");
                    return 2;
                }
                wait_for_runtime_work(L, has_timeout, deadline);
            }
            promise->push_result(L);
            return 2;
        }
        if (!lua_isfunction(L, 1))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        bool has_timeout = false;
        double timeout = 0.0;
        if (!lua_isnoneornil(L, 2))
        {
            if (lua_type(L, 2) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            timeout = static_cast<double>(lua_tonumber(L, 2));
            has_timeout = true;
            if (timeout < 0.0)
            {
                timeout = 0.0;
            }
        }

        auto deadline = std::chrono::steady_clock::now()
            + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(timeout));

        lua_State* co = lua_newthread(L);
        auto context = std::make_shared<AwaitContext>();
        context->co = co;
        context->coroutine_ref = luaL_ref(L, LUA_REGISTRYINDEX);

        lua_pushvalue(L, 1);
        lua_xmove(L, co, 1);

        int status = resume_coroutine(co, 0);
        for (;;)
        {
            if (status == 0)
            {
                int nresults = lua_gettop(co);
                if (nresults > 0)
                {
                    lua_xmove(co, L, nresults);
                }
                context->alive = false;
                unref_ref(L, context->coroutine_ref);
                return nresults;
            }

            if (status != LUA_YIELD)
            {
                context->alive = false;
                push_coroutine_error(L, co);
                unref_ref(L, context->coroutine_ref);
                return 3;
            }

            if (lua_gettop(co) < 1 || !lua_isfunction(co, -1))
            {
                lua_settop(co, 0);
                context->alive = false;
                unref_ref(L, context->coroutine_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid yield");
                return 2;
            }

            lua_xmove(co, L, 1);
            push_await_context(L, context);
            lua_pushcclosure(L, &await_resume, 1);

            if (lua_pcall(L, 1, 0, 0) != 0)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                std::string message = value != nullptr ? std::string(value, length) : std::string("await thunk error");
                lua_pop(L, 1);
                context->alive = false;
                unref_ref(L, context->coroutine_ref);
                lua_pushnil(L);
                lua_pushlstring(L, message.data(), message.size());
                return 2;
            }

            while (!context->pending)
            {
                pump_runtime_once(L);
                if (context->pending)
                {
                    break;
                }
                if (has_timeout && std::chrono::steady_clock::now() >= deadline)
                {
                    context->alive = false;
                    unref_ref(L, context->coroutine_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "timeout");
                    return 2;
                }
                wait_for_runtime_work(L, has_timeout, deadline);
            }

            int nargs = context->nargs;
            context->pending = false;
            context->nargs = 0;
            status = resume_coroutine(co, nargs);
        }
    }

    int util_promise(lua_State* L)
    {
        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "no runtime");
            return 2;
        }
        if (!lua_isfunction(L, 1))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool has_timeout = false;
        double timeout = 0.0;
        int options_index = 0;
        if (!lua_isnoneornil(L, 2))
        {
            if (lua_type(L, 2) == LUA_TNUMBER)
            {
                timeout = static_cast<double>(lua_tonumber(L, 2));
                if (!std::isfinite(timeout) || timeout < 0.0)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                has_timeout = true;
            }
            else if (lua_type(L, 2) == LUA_TTABLE)
            {
                options_index = 2;
                lua_getfield(L, 2, "timeout");
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TNUMBER)
                    {
                        lua_pop(L, 1);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    timeout = static_cast<double>(lua_tonumber(L, -1));
                    if (!std::isfinite(timeout) || timeout < 0.0)
                    {
                        lua_pop(L, 1);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    has_timeout = true;
                }
                lua_pop(L, 1);
                if (!has_timeout)
                {
                    lua_getfield(L, 2, "timeout_ms");
                    if (!lua_isnil(L, -1))
                    {
                        if (lua_type(L, -1) != LUA_TNUMBER)
                        {
                            lua_pop(L, 1);
                            lua_pushnil(L);
                            lua_pushstring(L, "invalid_argument");
                            return 2;
                        }
                        timeout = static_cast<double>(lua_tonumber(L, -1)) / 1000.0;
                        if (!std::isfinite(timeout) || timeout < 0.0)
                        {
                            lua_pop(L, 1);
                            lua_pushnil(L);
                            lua_pushstring(L, "invalid_argument");
                            return 2;
                        }
                        has_timeout = true;
                    }
                    lua_pop(L, 1);
                }
                const char* fields[] = { "on_result", "on_error", "on_settle" };
                for (const char* field : fields)
                {
                    lua_getfield(L, 2, field);
                    if (!lua_isnil(L, -1) && lua_type(L, -1) != LUA_TFUNCTION)
                    {
                        lua_pop(L, 1);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    lua_pop(L, 1);
                }
            }
            else
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
        }

        auto state = std::make_shared<PromiseState>();
        state->runtime = rt;
        state->lua_owner = rt->owner != nullptr ? rt->owner : L;
        if (!rt->add_event_target(state))
        {
            lua_pushnil(L);
            lua_pushstring(L, "thread_error");
            return 2;
        }
        if (has_timeout)
        {
            auto timer = std::make_shared<asio::steady_timer>(rt->io);
            timer->expires_after(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(timeout)));
            std::weak_ptr<PromiseState> weak_state = state;
            std::weak_ptr<Runtime> weak_rt = rt;
            timer->async_wait([weak_state, weak_rt](const asio::error_code& ec) {
                if (ec)
                {
                    return;
                }
                auto locked_rt = weak_rt.lock();
                if (!locked_rt || locked_rt->closed.load())
                {
                    return;
                }
                auto locked = weak_state.lock();
                if (!locked || locked->settled || locked->closed.load())
                {
                    return;
                }
                PromiseTimeoutEvent event;
                event.target = make_event_target(*locked);
                locked_rt->post_completion_event(make_stabilized_event(std::move(event)));
            });
            state->timer = timer;
        }
        promise_register_option_callbacks(L, options_index, state);
        push_promise_userdata(L, state);
        int promise_index = lua_gettop(L);
        lua_pushvalue(L, 1);
        lua_pushvalue(L, promise_index);
        lua_pushcclosure(L, &promise_resolve, 1);

        auto on_complete = [state](lua_State* L, lua_State* co) {
            if (!state || state->resolved || state->settled)
            {
                return;
            }
            int nargs = lua_gettop(co);
            int top = lua_gettop(L);
            if (nargs >= 1)
            {
                lua_pushvalue(co, 1);
                lua_xmove(co, L, 1);
            }
            else
            {
                lua_pushnil(L);
            }
            int value_idx = lua_gettop(L);
            if (nargs >= 2)
            {
                lua_pushvalue(co, 2);
                lua_xmove(co, L, 1);
            }
            else
            {
                lua_pushnil(L);
            }
            int error_idx = lua_gettop(L);
            bool has_value = nargs >= 1;
            bool has_error = nargs >= 2 && !lua_isnil(L, error_idx);
            promise_resolve_values(L, state, has_value, value_idx, has_error, error_idx);
            lua_settop(L, top);
        };
        auto on_error = [state](lua_State* L, const std::string& message, const std::string& traceback) {
            if (!state)
            {
                return;
            }
            if (state->resolved || state->settled)
            {
                report_callback_error(L, "promise", traceback.empty() ? message : traceback);
                return;
            }
            int top = lua_gettop(L);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, "lua_error");
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            lua_pushlstring(L, traceback.data(), traceback.size());
            lua_setfield(L, -2, "traceback");
            int error_idx = lua_gettop(L);
            promise_settle(state, L, false, 0, error_idx);
            lua_settop(L, top);
        };

        rt->start_task(L, 1, on_complete, on_error);
        return 1;
    }

    std::shared_ptr<TaskState> Runtime::start_task(
        lua_State* L, int nargs, std::function<void(lua_State*, lua_State*)> on_complete,
        std::function<void(lua_State*, const std::string&, const std::string&)> on_error)
    {
        lua_State* co = lua_newthread(L);
        auto task = std::make_shared<TaskState>();
        task->id = next_task_id++;
        task->runtime = shared_from_this();
        task->co = co;
        task->coroutine_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        task->resume_nargs = nargs;
        task->first_resume = true;
        task->on_complete = std::move(on_complete);
        task->on_error = std::move(on_error);
        if (nargs >= 0)
        {
            lua_xmove(L, co, nargs + 1);
        }
        tasks[task->id] = task;
        mark_task_ready(task);
        return task;
    }

    void Runtime::mark_task_ready(const std::shared_ptr<TaskState>& task)
    {
        if (!task || !task->alive || task->cancelled || task->queued)
        {
            return;
        }
        task->queued = true;
        ready_tasks.push_back(task);
        queue_cv.notify_all();
    }

    void Runtime::resume_ready_tasks(lua_State* L, std::size_t max_resumes)
    {
        while (max_resumes > 0 && !ready_tasks.empty())
        {
            std::shared_ptr<TaskState> task = ready_tasks.front();
            ready_tasks.pop_front();
            if (!task || !task->alive || task->cancelled || task->co == nullptr)
            {
                continue;
            }
            task->queued = false;
            --max_resumes;
            lua_State* co = task->co;
            int nargs = task->resume_nargs;
            task->resume_nargs = 0;
            task->first_resume = false;
            int status = resume_coroutine(co, nargs);
            if (status == 0)
            {
                auto on_complete = std::move(task->on_complete);
                task->alive = false;
                tasks.erase(task->id);
                if (on_complete && !closed.load())
                {
                    int top = lua_gettop(L);
                    try
                    {
                        on_complete(L, co);
                    }
                    catch (...)
                    {
                        lua_settop(L, top);
                        report_callback_error(L, "task", "task completion error");
                    }
                    lua_settop(L, top);
                }
                unref_ref(L, task->coroutine_ref);
                task->co = nullptr;
                continue;
            }
            if (status == LUA_YIELD)
            {
                if (lua_gettop(co) < 1 || !lua_isfunction(co, -1))
                {
                    lua_settop(co, 0);
                    auto on_error = std::move(task->on_error);
                    task->alive = false;
                    task->cancelled = true;
                    tasks.erase(task->id);
                    unref_ref(L, task->coroutine_ref);
                    task->co = nullptr;
                    if (on_error)
                    {
                        int top = lua_gettop(L);
                        try
                        {
                            on_error(L, "invalid yield", "invalid yield");
                        }
                        catch (...)
                        {
                        }
                        lua_settop(L, top);
                    }
                    else
                    {
                        report_callback_error(L, "task", "invalid yield");
                    }
                    continue;
                }
                int base_top = lua_gettop(L);
                lua_xmove(co, L, 1);
                task->awaiting = true;
                push_task_resume_box(L, task);
                lua_pushcclosure(L, &task_resume_callback, 1);
                if (lua_pcall(L, 1, 0, 0) != 0)
                {
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, -1, &length);
                    std::string message = value != nullptr ? std::string(value, length) : std::string("await thunk error");
                    lua_pop(L, 1);
                    lua_settop(L, base_top);
                    auto on_error = std::move(task->on_error);
                    task->alive = false;
                    task->cancelled = true;
                    task->awaiting = false;
                    tasks.erase(task->id);
                    unref_ref(L, task->coroutine_ref);
                    task->co = nullptr;
                    if (on_error)
                    {
                        int top = lua_gettop(L);
                        try
                        {
                            on_error(L, message, message);
                        }
                        catch (...)
                        {
                        }
                        lua_settop(L, top);
                    }
                    else
                    {
                        report_callback_error(L, "task", message);
                    }
                    continue;
                }
                lua_settop(L, base_top);
                continue;
            }
            std::string message;
            std::string traceback;
            extract_coroutine_error(co, message, traceback);
            auto on_error = std::move(task->on_error);
            task->alive = false;
            task->cancelled = true;
            task->awaiting = false;
            tasks.erase(task->id);
            unref_ref(L, task->coroutine_ref);
            task->co = nullptr;
            if (on_error && !closed.load())
            {
                int top = lua_gettop(L);
                try
                {
                    on_error(L, message, traceback);
                }
                catch (...)
                {
                }
                lua_settop(L, top);
            }
            else if (!closed.load())
            {
                report_callback_error(L, "task", traceback.empty() ? message : traceback);
            }
        }
    }

    void Runtime::cancel_task(lua_State* L, const std::shared_ptr<TaskState>& task)
    {
        if (!task || !task->alive)
        {
            return;
        }
        task->alive = false;
        task->cancelled = true;
        task->awaiting = false;
        tasks.erase(task->id);
        ready_tasks.erase(std::remove(ready_tasks.begin(), ready_tasks.end(), task), ready_tasks.end());
        if (L != nullptr && task->coroutine_ref != LUA_NOREF)
        {
            unref_ref(L, task->coroutine_ref);
        }
        task->coroutine_ref = LUA_NOREF;
        task->co = nullptr;
        task->on_complete = nullptr;
        task->on_error = nullptr;
    }

    void Runtime::cancel_all_tasks(lua_State* L)
    {
        std::vector<std::shared_ptr<TaskState>> all;
        all.reserve(tasks.size());
        for (auto& entry : tasks)
        {
            all.push_back(entry.second);
        }
        tasks.clear();
        ready_tasks.clear();
        for (auto& task : all)
        {
            if (!task)
            {
                continue;
            }
            task->alive = false;
            task->cancelled = true;
            task->awaiting = false;
            task->queued = false;
            task->on_complete = nullptr;
            task->on_error = nullptr;
            if (L != nullptr && task->coroutine_ref != LUA_NOREF)
            {
                unref_ref(L, task->coroutine_ref);
            }
            task->coroutine_ref = LUA_NOREF;
            task->co = nullptr;
        }
    }

    std::size_t Runtime::task_count()
    {
        return tasks.size();
    }

    void task_cancel(lua_State* L, const std::shared_ptr<TaskState>& task)
    {
        if (!task)
        {
            return;
        }
        if (auto rt = task->runtime.lock())
        {
            rt->cancel_task(L, task);
        }
    }

    void task_mark_ready(const std::shared_ptr<TaskState>& task)
    {
        if (!task)
        {
            return;
        }
        if (auto rt = task->runtime.lock())
        {
            rt->mark_task_ready(task);
        }
    }

    int module_close(lua_State* L)
    {
        destroy_runtime(L);
        return 0;
    }
} // namespace selenite
