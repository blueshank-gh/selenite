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
            void* memory = lua_util::new_userdata_box<AwaitContextBox>(L, &lua_util::simple_box_luau_dtor<AwaitContextBox>);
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
#if defined(DYN_SOL_USE_LUAU)
            return lua_resume(co, nullptr, nargs);
#elif defined(DYN_SOL_USE_LUA54)
            int nresults = 0;
            return lua_resume(co, nullptr, nargs, &nresults);
#elif defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53)
            return lua_resume(co, nullptr, nargs);
#else
            return lua_resume(co, nargs);
#endif
        }

        lua_State* acquire_immediate_coroutine(Runtime& rt, lua_State* L, int& coroutine_ref)
        {
            while (!rt.immediate_coroutine_pool.empty())
            {
                int ref = rt.immediate_coroutine_pool.back();
                rt.immediate_coroutine_pool.pop_back();
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                lua_State* co = lua_tothread(L, -1);
                lua_pop(L, 1);
                if (co != nullptr)
                {
                    coroutine_ref = ref;
                    return co;
                }
                luaL_unref(L, LUA_REGISTRYINDEX, ref);
            }
            lua_State* co = lua_newthread(L);
            coroutine_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            return co;
        }

        void recycle_immediate_coroutine(Runtime& rt, lua_State* L, lua_State* co, int& coroutine_ref)
        {
            if (co == nullptr || coroutine_ref == LUA_NOREF || coroutine_ref == LUA_REFNIL)
            {
                unref_ref(L, coroutine_ref);
                return;
            }
            lua_settop(co, 0);
#if defined(DYN_SOL_USE_LUAU)
            lua_resetthread(co);
#endif
            if (rt.immediate_coroutine_pool.size() < 16)
            {
                rt.immediate_coroutine_pool.push_back(coroutine_ref);
                coroutine_ref = LUA_NOREF;
                return;
            }
            unref_ref(L, coroutine_ref);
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
            void* memory = lua_util::new_userdata_box<TaskResumeBox>(L, &lua_util::simple_box_luau_dtor<TaskResumeBox>);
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
            rt->drain_gc_cleanups(L);
            rt->drain(rt->pump_max_events());
            rt->resume_ready_tasks(L, rt->pump_max_tasks());
            if (rt->on_error_ref != LUA_NOREF)
            {
                std::vector<CallbackError> errors = rt->take_errors();
                dispatch_runtime_errors(L, *rt, errors, true);
            }
            rt->drain_gc_cleanups(L);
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
                release_refs(nullptr);
            }

            void release_refs(lua_State* L)
            {
                if (L == nullptr)
                {
                    value_ref = LUA_NOREF;
                    error_ref = LUA_NOREF;
                    waiters.clear();
                    on_result_refs.clear();
                    on_error_refs.clear();
                    on_settle_refs.clear();
                    lua_owner = nullptr;
                    return;
                }
                if (value_ref != LUA_NOREF)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, value_ref);
                    value_ref = LUA_NOREF;
                }
                if (error_ref != LUA_NOREF)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, error_ref);
                    error_ref = LUA_NOREF;
                }
                for (auto& waiter : waiters)
                {
                    if (waiter.resume_ref != LUA_NOREF)
                    {
                        luaL_unref(L, LUA_REGISTRYINDEX, waiter.resume_ref);
                        waiter.resume_ref = LUA_NOREF;
                    }
                }
                waiters.clear();
                for (int& ref : on_result_refs)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                    ref = LUA_NOREF;
                }
                on_result_refs.clear();
                for (int& ref : on_error_refs)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                    ref = LUA_NOREF;
                }
                on_error_refs.clear();
                for (int& ref : on_settle_refs)
                {
                    luaL_unref(L, LUA_REGISTRYINDEX, ref);
                    ref = LUA_NOREF;
                }
                on_settle_refs.clear();
                lua_owner = nullptr;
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

        void promise_box_luau_dtor(lua_State*, void* memory)
        {
            PromiseBox* box = static_cast<PromiseBox*>(memory);
            std::shared_ptr<PromiseState> state = std::move(box->state);
            box->~PromiseBox();
            if (!state)
            {
                return;
            }
            state->closed.store(true);
            auto cleanup = [state](lua_State* L) { state->release_refs(L); };
            if (auto rt = state->runtime.lock())
            {
                rt->remove_event_target(state->id);
                rt->defer_gc_cleanup(std::move(cleanup));
            }
            else
            {
                cleanup(nullptr);
            }
        }

        void push_promise_userdata(lua_State* L, const std::shared_ptr<PromiseState>& state)
        {
            ensure_promise_metatable(L);
            void* memory = lua_util::new_userdata_box<PromiseBox>(L, &promise_box_luau_dtor);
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
            void* memory = lua_util::new_userdata_box<PromiseWeakBox>(L, &lua_util::simple_box_luau_dtor<PromiseWeakBox>);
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
                    state->release_refs(L);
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

    ImmediateTaskStart Runtime::begin_immediate_task(lua_State* L, int nargs)
    {
        ImmediateTaskStart start;
        const int base_top = lua_gettop(L);
        start.restored_top = nargs >= 0 ? base_top - nargs - 1 : base_top;
        start.co = acquire_immediate_coroutine(*this, L, start.coroutine_ref);
        if (nargs >= 0)
        {
            const int first = base_top - nargs;
            for (int i = 0; i <= nargs; ++i)
            {
                lua_pushvalue(L, first + i);
                lua_xmove(L, start.co, 1);
            }
        }
        start.status = resume_coroutine(start.co, nargs);
        return start;
    }

    void Runtime::extract_immediate_task_error(lua_State* co, std::string& message, std::string& traceback) const
    {
        extract_coroutine_error(co, message, traceback);
    }

    void Runtime::finish_immediate_task(lua_State* L, ImmediateTaskStart& start)
    {
        recycle_immediate_coroutine(*this, L, start.co, start.coroutine_ref);
    }

    void Runtime::discard_immediate_task(lua_State* L, ImmediateTaskStart& start)
    {
        unref_ref(L, start.coroutine_ref);
    }

    std::shared_ptr<TaskState> Runtime::adopt_immediate_task(
        lua_State* L, ImmediateTaskStart& start, std::function<void(lua_State*, lua_State*)> on_complete,
        std::function<void(lua_State*, const std::string&, const std::string&)> on_error)
    {
        auto task = std::make_shared<TaskState>();
        task->id = next_task_id++;
        task->runtime = shared_from_this();
        task->co = start.co;
        task->coroutine_ref = start.coroutine_ref;
        task->resume_nargs = 0;
        task->first_resume = false;
        task->on_complete = std::move(on_complete);
        task->on_error = std::move(on_error);
        tasks[task->id] = task;
        handle_task_resume(L, task, start.status);
        return task;
    }

    std::shared_ptr<TaskState> Runtime::start_task_immediate(
        lua_State* L, int nargs, std::function<void(lua_State*, lua_State*)> on_complete,
        std::function<void(lua_State*, const std::string&, const std::string&)> on_error)
    {
        ImmediateTaskStart start = begin_immediate_task(L, nargs);
        if (start.status == 0)
        {
            if (on_complete && !closed.load())
            {
                int top = lua_gettop(L);
                try
                {
                    on_complete(L, start.co);
                }
                catch (...)
                {
                    lua_settop(L, top);
                    report_callback_error(L, "task", "task completion error");
                }
                lua_settop(L, top);
            }
            lua_settop(L, start.restored_top);
            finish_immediate_task(L, start);
            return nullptr;
        }
        if (start.status != LUA_YIELD)
        {
            std::string message;
            std::string traceback;
            extract_immediate_task_error(start.co, message, traceback);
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
            lua_settop(L, start.restored_top);
            discard_immediate_task(L, start);
            return nullptr;
        }
        lua_settop(L, start.restored_top);
        return adopt_immediate_task(L, start, std::move(on_complete), std::move(on_error));
    }

    void Runtime::mark_task_ready(const std::shared_ptr<TaskState>& task)
    {
        if (!task || !task->alive || task->cancelled || task->queued)
        {
            return;
        }
        task->queued = true;
        ready_tasks.push_back(task);
        if (queue_waiters.load(std::memory_order_relaxed) != 0)
        {
            queue_cv.notify_one();
        }
    }

    void Runtime::handle_task_resume(lua_State* L, const std::shared_ptr<TaskState>& task, int status)
    {
        lua_State* co = task->co;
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
            return;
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
                return;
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
                return;
            }
            lua_settop(L, base_top);
            return;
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
            handle_task_resume(L, task, status);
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
} // namespace selenite
