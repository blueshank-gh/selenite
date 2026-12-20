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

#include "selenite_lua_util.hpp"
#include "selenite_runtime_internal.hpp"

namespace selenite
{
    using namespace runtime_detail;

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

        void* memory = lua_util::new_userdata_box<RuntimeSentinel>(L, &runtime_sentinel_luau_dtor);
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
        if (ref != LUA_NOREF && ref != LUA_REFNIL && L != nullptr)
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
        if (L == nullptr)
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

    void dispatch_runtime_errors(lua_State* L, Runtime& rt, std::vector<CallbackError>& errors, bool requeue_remaining)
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
                    long long value = 0;
                    if (lua_util::lua_to_int64(L, -1, value) && value > 0)
                    {
                        options.max_events = static_cast<std::size_t>(value);
                    }
                }
                lua_pop(L, 1);
                lua_getfield(L, options_index, "max_tasks");
                if (lua_type(L, -1) == LUA_TNUMBER)
                {
                    long long value = 0;
                    if (lua_util::lua_to_int64(L, -1, value) && value > 0)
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
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(drained));
            lua_setfield(L, -2, "drained");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(handles));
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
        rt->drain_gc_cleanups(L);
        std::size_t drained = rt->drain(options.max_events);
        rt->resume_ready_tasks(L, options.max_tasks);
        rt->drain_gc_cleanups(L);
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
        rt->drain_gc_cleanups(L);
        std::size_t drained = rt->drain(options.max_events);
        rt->resume_ready_tasks(L, options.max_tasks);
        rt->drain_gc_cleanups(L);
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
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.queued));
            lua_setfield(L, -2, "queued");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.completions));
            lua_setfield(L, -2, "completions");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.capacity));
            lua_setfield(L, -2, "capacity");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.max_events));
            lua_setfield(L, -2, "max_events");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.max_tasks));
            lua_setfield(L, -2, "max_tasks");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.errors_pending));
            lua_setfield(L, -2, "errors_pending");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.errors_dropped));
            lua_setfield(L, -2, "errors_dropped");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.errors_total));
            lua_setfield(L, -2, "errors_total");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.dropped));
            lua_setfield(L, -2, "dropped");
            lua_pushstring(L, stats.overflow == queue_overflow_mode::error ? "error" : "drop");
            lua_setfield(L, -2, "overflow");
            if (stats.last_error_queue_full)
            {
                lua_pushstring(L, "queue_full");
                lua_setfield(L, -2, "last_error");
            }
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.io_workers));
            lua_setfield(L, -2, "io_workers");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_budget));
            lua_setfield(L, -2, "cpu_budget");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_workers));
            lua_setfield(L, -2, "cpu_workers");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_workers_requested));
            lua_setfield(L, -2, "cpu_workers_requested");
            lua_pushboolean(L, stats.cpu_force ? 1 : 0);
            lua_setfield(L, -2, "cpu_force");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_pool_submissions));
            lua_setfield(L, -2, "cpu_pool_submissions");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_inline_fallbacks));
            lua_setfield(L, -2, "cpu_inline_fallbacks");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_queue_waits));
            lua_setfield(L, -2, "cpu_queue_waits");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_cancellations));
            lua_setfield(L, -2, "cpu_cancellations");
            lua_util::push_lua_unsigned(L, static_cast<unsigned long long>(stats.cpu_rejected_jobs));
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
            long long value = 0;
            if (!lua_util::lua_to_int64(L, -1, value) || value < 1 || static_cast<unsigned long long>(value) > k_max_queue_capacity)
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
} // namespace selenite
