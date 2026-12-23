#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        struct HttpChainLinkBox
        {
            std::weak_ptr<HttpChainState> chain;
        };

        int http_chain_link_gc(lua_State* L)
        {
            HttpChainLinkBox* box = static_cast<HttpChainLinkBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HttpChainLinkBox();
            }
            return 0;
        }

        void push_http_chain_link(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            void* memory = new_userdata_box<HttpChainLinkBox>(L, &simple_box_luau_dtor<HttpChainLinkBox>);
            new (memory) HttpChainLinkBox{ chain };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlink");
            lua_setmetatable(L, -2);
        }

        std::shared_ptr<HttpChainState> read_http_chain_link(lua_State* L, int index)
        {
            if (!lua_istable(L, index))
            {
                return nullptr;
            }
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlinks");
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return nullptr;
            }
            lua_pushvalue(L, index);
            lua_rawget(L, -2);
            HttpChainLinkBox* box = static_cast<HttpChainLinkBox*>(lua_touserdata(L, -1));
            if (box == nullptr)
            {
                lua_pop(L, 2);
                return nullptr;
            }
            std::shared_ptr<HttpChainState> chain = box->chain.lock();
            lua_pop(L, 2);
            return chain;
        }

        struct HttpNextBox
        {
            std::weak_ptr<HttpChainState> chain;
            std::weak_ptr<Runtime> runtime;
            std::uint64_t stage_id = 0;
        };

        int http_next_gc(lua_State* L)
        {
            HttpNextBox* box = static_cast<HttpNextBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (std::shared_ptr<HttpChainState> chain = box->chain.lock())
                {
                    if (chain->active_stage_valid && chain->active_stage_id == box->stage_id && !chain->cancelled && !chain->refs_released)
                    {
                        chain->active_next_active = false;
                        unref_ref(L, chain->active_next_error_ref);
                    }
                }
                box->~HttpNextBox();
            }
            return 0;
        }

        void http_next_luau_dtor(lua_State*, void* memory)
        {
            HttpNextBox* box = static_cast<HttpNextBox*>(memory);
            std::weak_ptr<HttpChainState> chain = box->chain;
            std::weak_ptr<Runtime> runtime = box->runtime;
            std::uint64_t stage_id = box->stage_id;
            box->~HttpNextBox();
            auto cleanup = [chain, stage_id](lua_State* L) {
                if (L == nullptr)
                {
                    return;
                }
                if (std::shared_ptr<HttpChainState> active_chain = chain.lock())
                {
                    if (active_chain->active_stage_valid && active_chain->active_stage_id == stage_id && !active_chain->cancelled
                        && !active_chain->refs_released)
                    {
                        active_chain->active_next_active = false;
                        unref_ref(L, active_chain->active_next_error_ref);
                    }
                }
            };
            if (auto rt = runtime.lock())
            {
                rt->defer_gc_cleanup(std::move(cleanup));
            }
            else
            {
                cleanup(nullptr);
            }
        }

        void push_http_next(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::uint64_t stage_id)
        {
            void* memory = new_userdata_box<HttpNextBox>(L, &http_next_luau_dtor);
            HttpNextBox* box = new (memory) HttpNextBox{};
            box->chain = chain;
            box->runtime = get_runtime(L);
            box->stage_id = stage_id;
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.next");
            lua_setmetatable(L, -2);
            lua_pushcclosure(L, &http_stage_next, 1);
        }

        int http_stage_next(lua_State* L)
        {
            HttpNextBox* box = static_cast<HttpNextBox*>(lua_touserdata(L, lua_upvalueindex(1)));
            if (box == nullptr)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            std::shared_ptr<HttpChainState> chain = box->chain.lock();
            if (!chain || !chain->active_stage_valid || chain->active_stage_id != box->stage_id || !chain->active_next_active
                || chain->active_next_called || chain->cancelled || chain->refs_released)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            chain->active_next_called = true;
            if (lua_gettop(L) >= 1 && !lua_isnil(L, 1))
            {
                chain->active_next_has_error = true;
                lua_pushvalue(L, 1);
                chain->active_next_error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        const char* http_stage_source(HttpStageKind kind)
        {
            return kind == HttpStageKind::Handler ? "http handler" : "http middleware";
        }

        void release_http_chain_refs(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->refs_released)
            {
                return;
            }
            chain->refs_released = true;
            chain->closed.store(true);
            if (chain->response)
            {
                finish_http_drain_waiter(L, chain->response->drain_waiter, false);
            }
            unref_ref(L, chain->req_ref);
            unref_ref(L, chain->res_ref);
            unref_ref(L, chain->error_ref);
            for (auto& ref : chain->server_stages)
            {
                unref_ref(L, ref);
            }
            chain->server_stages.clear();
            for (auto& ref : chain->route_stages)
            {
                unref_ref(L, ref);
            }
            chain->route_stages.clear();
            if (chain->single_route_handler_owned)
            {
                unref_ref(L, chain->single_route_handler);
            }
            chain->single_route_handler = LUA_NOREF;
            chain->single_route_handler_owned = true;
            for (auto& ref : chain->route_error_stages)
            {
                unref_ref(L, ref);
            }
            chain->route_error_stages.clear();
            for (auto& ref : chain->error_stages)
            {
                unref_ref(L, ref);
            }
            chain->error_stages.clear();
            for (auto& ref : chain->completion_hooks)
            {
                unref_ref(L, ref);
            }
            chain->completion_hooks.clear();
            unref_ref(L, chain->active_next_error_ref);
            chain->active_stage_valid = false;
            chain->active_next_active = false;
            chain->active_next_called = false;
            chain->active_next_has_error = false;
            chain->active_task.reset();
            chain->exchange.reset();
            chain->data.reset();
        }

        void cancel_http_chain(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain)
            {
                return;
            }
            chain->cancelled = true;
            if (chain->refs_released)
            {
                return;
            }
            if (auto task = chain->active_task.lock())
            {
                task_cancel(L, task);
            }
            chain->active_task.reset();
            if (chain->active_stage_valid)
            {
                chain->active_stage_valid = false;
                chain->active_next_active = false;
                unref_ref(L, chain->active_next_error_ref);
                chain->active_next_called = false;
                chain->active_next_has_error = false;
            }
            release_http_chain_refs(L, chain);
        }

        bool HttpChainState::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load() || refs_released)
            {
                return true;
            }
            if (std::holds_alternative<HttpChainCancelEvent>(payload))
            {
                cancel_http_chain(L, std::static_pointer_cast<HttpChainState>(self));
                return true;
            }
            return false;
        }

        void flush_deferred_http_response(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            (void)L;
            if (!chain || !chain->response)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (!response.deferred)
            {
                return;
            }
            response.deferred = false;
            if (!response.exchange || response.exchange->is_closed() || response.exchange->is_finished())
            {
                return;
            }
            int status = response.status;
            if (status < 100 || status > 599)
            {
                status = 200;
            }
            response.started = true;
            response.finished = true;
            response.exchange->send_direct(status, response.headers.data(), response.headers.size(), response.body);
            response.exchange.reset();
        }

        void http_chain_run_next_hook(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            while (chain->completion_hook_index < chain->completion_hooks.size())
            {
                int ref = chain->completion_hooks[chain->completion_hook_index];
                ++chain->completion_hook_index;
                if (ref == LUA_NOREF || ref == LUA_REFNIL)
                {
                    continue;
                }
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
                if (!lua_isfunction(L, -1))
                {
                    lua_settop(L, top);
                    continue;
                }
                auto on_complete = [chain](lua_State* L, lua_State*) {
                    chain->active_task.reset();
                    if (chain->cancelled || chain->refs_released)
                    {
                        return;
                    }
                    http_chain_run_next_hook(L, chain);
                };
                auto on_error = [chain](lua_State* L, const std::string& message, const std::string& traceback) {
                    chain->active_task.reset();
                    if (chain->cancelled || chain->refs_released)
                    {
                        return;
                    }
                    report_callback_error(L, "http session", traceback.empty() ? message : traceback);
                    http_chain_run_next_hook(L, chain);
                };
                auto task = chain->rt->start_task(L, 0, on_complete, on_error);
                chain->active_task = task;
                lua_settop(L, top);
                return;
            }
            flush_deferred_http_response(L, chain);
            release_http_chain_refs(L, chain);
        }

        void http_chain_finish(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            if (chain->completion_started)
            {
                return;
            }
            if (chain->completion_hooks.empty())
            {
                flush_deferred_http_response(L, chain);
                release_http_chain_refs(L, chain);
                return;
            }
            chain->completion_started = true;
            http_chain_run_next_hook(L, chain);
        }

        std::string lua_value_text(lua_State* L, int index)
        {
            int type = lua_type(L, index);
            if (type == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, index, &len);
                return std::string(value != nullptr ? value : "", value != nullptr ? len : 0);
            }
            if (type == LUA_TNUMBER)
            {
                char buffer[64];
                int written = std::snprintf(buffer, sizeof(buffer), "%.14g", static_cast<double>(lua_tonumber(L, index)));
                return std::string(buffer, written > 0 ? static_cast<std::size_t>(written) : 0);
            }
            if (type == LUA_TBOOLEAN)
            {
                return lua_toboolean(L, index) ? std::string("true") : std::string("false");
            }
            if (type == LUA_TNIL)
            {
                return std::string("nil");
            }
            if (type == LUA_TTABLE)
            {
                lua_getfield(L, index, "message");
                std::string text;
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t len = 0;
                    const char* value = lua_tolstring(L, -1, &len);
                    text.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                }
                lua_pop(L, 1);
                if (!text.empty())
                {
                    return text;
                }
                return std::string("error");
            }
            return std::string("error");
        }

        std::string lua_value_text_from_ref(lua_State* L, int ref)
        {
            if (ref == LUA_NOREF || ref == LUA_REFNIL)
            {
                return std::string();
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            std::string text = lua_value_text(L, lua_gettop(L));
            lua_settop(L, top);
            return text;
        }

        void set_http_chain_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain, int& error_ref, const char* source, bool reported)
        {
            unref_ref(L, chain->error_ref);
            chain->error_ref = error_ref;
            error_ref = LUA_NOREF;
            chain->error_text = lua_value_text_from_ref(L, chain->error_ref);
            chain->error_source = source != nullptr ? source : "http middleware";
            chain->error_reported = reported;
        }

        void set_http_chain_text_error(
            lua_State* L, const std::shared_ptr<HttpChainState>& chain, const std::string& message, const char* source, bool reported)
        {
            lua_pushlstring(L, message.data(), message.size());
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            set_http_chain_error(L, chain, ref, source, reported);
        }

        void report_unhandled_chain_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (chain->error_reported)
            {
                return;
            }
            std::string message = chain->error_text.empty() ? std::string("error") : chain->error_text;
            report_callback_error(L, chain->error_source.c_str(), message);
            chain->error_reported = true;
        }

        void http_chain_no_response(lua_State* L, const std::shared_ptr<HttpChainState>& chain, HttpStageKind kind)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                http_chain_finish(L, chain);
                return;
            }
            if (response.started)
            {
                response.finished = true;
                chain->exchange->finish_stream(std::string());
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                http_chain_finish(L, chain);
                return;
            }
            report_callback_error(L, http_stage_source(kind), "handler returned without sending a response");
            response.finished = true;
            chain->exchange->send(500, {}, "internal server error");
            http_chain_finish(L, chain);
        }

        void http_chain_fallback_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            report_unhandled_chain_error(L, chain);
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                http_chain_finish(L, chain);
                return;
            }
            if (response.started || (chain->exchange && chain->exchange->is_started()))
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->abort();
                }
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                http_chain_finish(L, chain);
                return;
            }
            response.finished = true;
            chain->exchange->send(500, {}, http_response_expose_errors(chain->response) ? chain->error_text : std::string("internal server error"));
            http_chain_finish(L, chain);
        }

        void http_chain_run_normal_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index, bool route_phase);
        void http_chain_run_error_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index);
        void http_chain_dispatch_route(lua_State* L, const std::shared_ptr<HttpChainState>& chain);
        void http_chain_enter_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t start_index);

        void http_chain_enter_error(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t start_index)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                report_unhandled_chain_error(L, chain);
                http_chain_finish(L, chain);
                return;
            }
            if (response.started || (chain->exchange && chain->exchange->is_started()))
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->abort();
                }
                report_unhandled_chain_error(L, chain);
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                report_unhandled_chain_error(L, chain);
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->error_stages_ready)
            {
                chain->error_stages_ready = true;
                for (int ref : chain->route_error_stages)
                {
                    chain->error_stages.push_back(ref);
                }
                chain->route_error_stages.clear();
                if (chain->server)
                {
                    for (const auto& entry : chain->server->error_middlewares)
                    {
                        if (path_matches_prefix(chain->data->path, entry.prefix))
                        {
                            int copied = copy_lua_handler(L, entry.ref);
                            if (copied != LUA_NOREF)
                            {
                                chain->error_stages.push_back(copied);
                            }
                        }
                    }
                }
            }
            if (start_index >= chain->error_stages.size())
            {
                http_chain_fallback_error(L, chain);
                return;
            }
            chain->error_stage_index = start_index;
            http_chain_run_error_stage(L, chain, start_index);
        }

        void http_chain_launch_stage(
            lua_State* L, const std::shared_ptr<HttpChainState>& chain, int stage_ref, HttpStageKind kind, bool error_stage, bool route_phase,
            std::size_t index, int handler_arity = -1, bool handler_vararg = true)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            const std::uint64_t stage_id = chain->next_stage_id++;
            chain->active_stage_id = stage_id;
            chain->active_stage_valid = true;
            chain->active_next_active = true;
            chain->active_next_called = false;
            chain->active_next_has_error = false;
            unref_ref(L, chain->active_next_error_ref);
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, stage_ref);
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, top);
                chain->active_stage_valid = false;
                chain->active_next_active = false;
                chain->response->finished = true;
                if (chain->exchange)
                {
                    chain->exchange->send(500, {}, "internal server error");
                }
                http_chain_finish(L, chain);
                return;
            }
            if (error_stage)
            {
                if (chain->error_ref != LUA_NOREF && chain->error_ref != LUA_REFNIL)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, chain->error_ref);
                }
                else
                {
                    lua_pushnil(L);
                }
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->res_ref);
                push_http_next(L, chain, stage_id);
            }
            else if (handler_arity >= 0 && !handler_vararg && handler_arity < 3)
            {
                if (handler_arity >= 1)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                }
                if (handler_arity >= 2)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, chain->res_ref);
                }
            }
            else
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->res_ref);
                push_http_next(L, chain, stage_id);
            }
            int nargs = error_stage ? 4 : ((handler_arity >= 0 && !handler_vararg && handler_arity < 3) ? handler_arity : 3);
            auto on_complete = [chain, kind, error_stage, route_phase, index, stage_id](lua_State* L, lua_State*) {
                if (!chain->active_stage_valid || chain->active_stage_id != stage_id)
                {
                    return;
                }
                chain->active_stage_valid = false;
                chain->active_next_active = false;
                chain->active_task.reset();
                if (chain->cancelled || chain->refs_released)
                {
                    unref_ref(L, chain->active_next_error_ref);
                    chain->active_next_called = false;
                    chain->active_next_has_error = false;
                    return;
                }
                bool next_called = chain->active_next_called;
                bool next_has_error = chain->active_next_has_error;
                int next_error_ref = chain->active_next_error_ref;
                chain->active_next_called = false;
                chain->active_next_has_error = false;
                chain->active_next_error_ref = LUA_NOREF;
                HttpResponse& response = *chain->response;
                if (error_stage)
                {
                    if (response.finished)
                    {
                        unref_ref(L, next_error_ref);
                        http_chain_finish(L, chain);
                        return;
                    }
                    if (response.started)
                    {
                        unref_ref(L, next_error_ref);
                        response.finished = true;
                        if (chain->exchange)
                        {
                            chain->exchange->finish_stream(std::string());
                        }
                        http_chain_finish(L, chain);
                        return;
                    }
                    if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
                    {
                        unref_ref(L, next_error_ref);
                        response.finished = true;
                        http_chain_finish(L, chain);
                        return;
                    }
                    if (next_called)
                    {
                        if (next_has_error)
                        {
                            set_http_chain_error(L, chain, next_error_ref, "http middleware", false);
                        }
                        else
                        {
                            unref_ref(L, next_error_ref);
                        }
                        std::size_t next_index = index + 1;
                        if (next_index < chain->error_stages.size())
                        {
                            http_chain_run_error_stage(L, chain, next_index);
                        }
                        else
                        {
                            http_chain_fallback_error(L, chain);
                        }
                        return;
                    }
                    unref_ref(L, next_error_ref);
                    http_chain_fallback_error(L, chain);
                    return;
                }
                if (response.finished)
                {
                    unref_ref(L, next_error_ref);
                    http_chain_finish(L, chain);
                    return;
                }
                if (response.started || (chain->exchange && chain->exchange->is_started()))
                {
                    response.finished = true;
                    if (next_has_error)
                    {
                        set_http_chain_error(L, chain, next_error_ref, http_stage_source(kind), false);
                        report_unhandled_chain_error(L, chain);
                        if (chain->exchange)
                        {
                            chain->exchange->abort();
                        }
                    }
                    else
                    {
                        unref_ref(L, next_error_ref);
                        if (chain->exchange)
                        {
                            chain->exchange->finish_stream(std::string());
                        }
                    }
                    http_chain_finish(L, chain);
                    return;
                }
                if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
                {
                    unref_ref(L, next_error_ref);
                    response.finished = true;
                    http_chain_finish(L, chain);
                    return;
                }
                if (next_has_error)
                {
                    set_http_chain_error(L, chain, next_error_ref, http_stage_source(kind), false);
                    http_chain_enter_error(L, chain, 0);
                    return;
                }
                unref_ref(L, next_error_ref);
                if (next_called)
                {
                    std::size_t next_index = index + 1;
                    if (route_phase)
                    {
                        if (next_index < chain->route_stages.size())
                        {
                            http_chain_run_normal_stage(L, chain, next_index, true);
                        }
                        else
                        {
                            http_chain_no_response(L, chain, kind);
                        }
                    }
                    else
                    {
                        if (next_index < chain->server_stages.size())
                        {
                            http_chain_run_normal_stage(L, chain, next_index, false);
                        }
                        else
                        {
                            http_chain_dispatch_route(L, chain);
                        }
                    }
                    return;
                }
                http_chain_no_response(L, chain, kind);
            };
            auto on_error = [chain, kind, error_stage, index, stage_id](lua_State* L, const std::string& message, const std::string& traceback) {
                if (!chain->active_stage_valid || chain->active_stage_id != stage_id)
                {
                    return;
                }
                chain->active_stage_valid = false;
                chain->active_next_active = false;
                unref_ref(L, chain->active_next_error_ref);
                chain->active_next_called = false;
                chain->active_next_has_error = false;
                chain->active_task.reset();
                if (chain->cancelled || chain->refs_released)
                {
                    return;
                }
                const char* source = http_stage_source(kind);
                report_callback_error(L, source, traceback.empty() ? message : traceback);
                set_http_chain_text_error(L, chain, message, source, true);
                if (error_stage)
                {
                    http_chain_enter_error(L, chain, index + 1);
                }
                else
                {
                    http_chain_enter_error(L, chain, 0);
                }
            };
            auto task = chain->rt->start_task_immediate_noalloc(L, nargs, std::move(on_complete), std::move(on_error));
            if (task)
            {
                chain->active_task = task;
            }
            lua_settop(L, top);
            if (chain->exchange && chain->exchange->is_closed() && !chain->cancelled && !chain->refs_released)
            {
                cancel_http_chain(L, chain);
            }
        }

        void http_chain_run_normal_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index, bool route_phase)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            if (route_phase && chain->route_stages.empty() && chain->single_route_handler != LUA_NOREF)
            {
                if (index >= 1)
                {
                    http_chain_no_response(L, chain, HttpStageKind::Handler);
                    return;
                }
                http_chain_launch_stage(
                    L, chain, chain->single_route_handler, HttpStageKind::Handler, false, true, 0, chain->single_route_handler_arity,
                    chain->single_route_handler_vararg);
                return;
            }
            const std::vector<int>& refs = route_phase ? chain->route_stages : chain->server_stages;
            if (index >= refs.size())
            {
                if (route_phase)
                {
                    http_chain_no_response(L, chain, HttpStageKind::Handler);
                }
                else
                {
                    http_chain_dispatch_route(L, chain);
                }
                return;
            }
            HttpStageKind kind = route_phase ? (index + 1 == refs.size() ? HttpStageKind::Handler : HttpStageKind::RouteMiddleware)
                                             : HttpStageKind::ServerMiddleware;
            http_chain_launch_stage(L, chain, refs[index], kind, false, route_phase, index);
        }

        void http_chain_run_error_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            if (index >= chain->error_stages.size())
            {
                http_chain_fallback_error(L, chain);
                return;
            }
            chain->error_stage_index = index;
            http_chain_launch_stage(L, chain, chain->error_stages[index], HttpStageKind::ErrorMiddleware, true, false, index);
        }

        void http_chain_dispatch_route(lua_State* L, const std::shared_ptr<HttpChainState>& chain)
        {
            if (!chain || chain->cancelled || chain->refs_released)
            {
                return;
            }
            HttpResponse& response = *chain->response;
            if (response.finished)
            {
                http_chain_finish(L, chain);
                return;
            }
            if (response.started)
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->finish_stream(std::string());
                }
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->exchange || chain->exchange->is_closed() || chain->exchange->is_finished())
            {
                response.finished = true;
                http_chain_finish(L, chain);
                return;
            }
            if (!chain->server)
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->send(404, {}, "not found");
                }
                http_chain_finish(L, chain);
                return;
            }
            const RouterEntry* matched = nullptr;
            PathParamMatch match;
            for (const auto& entry : chain->server->routes)
            {
                if (!entry.any_method && entry.method != chain->data->method)
                {
                    continue;
                }
                if (entry.literal_path)
                {
                    if (entry.path != chain->data->path)
                    {
                        continue;
                    }
                    if (matched == nullptr || route_more_specific(entry.specificity, matched->specificity))
                    {
                        matched = &entry;
                        match.matched = true;
                        match.params.clear();
                    }
                    continue;
                }
                PathParamMatch candidate = match_route_path(entry.path, chain->data->path);
                if (candidate.matched && (matched == nullptr || route_more_specific(entry.specificity, matched->specificity)))
                {
                    matched = &entry;
                    match = std::move(candidate);
                }
            }
            chain->data->path_params = matched != nullptr ? std::move(match.params) : std::vector<std::pair<std::string, std::string>>();
            if (!chain->data->path_params.empty())
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, chain->req_ref);
                if (lua_istable(L, -1))
                {
                    lua_createtable(L, 0, static_cast<int>(chain->data->path_params.size()));
                    for (const auto& entry : chain->data->path_params)
                    {
                        push_string(L, entry.second);
                        lua_setfield(L, -2, entry.first.c_str());
                    }
                    lua_setfield(L, -2, "params");
                }
                lua_settop(L, top);
            }
            if (matched != nullptr)
            {
                for (int middleware_ref : matched->middleware_refs)
                {
                    int copied = copy_lua_handler(L, middleware_ref);
                    if (copied != LUA_NOREF)
                    {
                        chain->route_stages.push_back(copied);
                    }
                }
                for (int middleware_ref : matched->error_middleware_refs)
                {
                    int copied = copy_lua_handler(L, middleware_ref);
                    if (copied != LUA_NOREF)
                    {
                        chain->route_error_stages.push_back(copied);
                    }
                }
                if (chain->route_stages.empty())
                {
                    if (matched->ref == LUA_NOREF || matched->ref == LUA_REFNIL)
                    {
                        response.finished = true;
                        if (chain->exchange)
                        {
                            chain->exchange->send(500, {}, "internal server error");
                        }
                        http_chain_finish(L, chain);
                        return;
                    }
                    chain->single_route_handler = matched->ref;
                    chain->single_route_handler_owned = false;
                    chain->single_route_handler_arity = matched->handler_arity;
                    chain->single_route_handler_vararg = matched->handler_vararg;
                }
                else
                {
                    int handler = copy_lua_handler(L, matched->ref);
                    if (handler == LUA_NOREF)
                    {
                        response.finished = true;
                        if (chain->exchange)
                        {
                            chain->exchange->send(500, {}, "internal server error");
                        }
                        http_chain_finish(L, chain);
                        return;
                    }
                    chain->route_stages.push_back(handler);
                }
            }
            else if (chain->server->on_request_ref != LUA_NOREF && chain->server->on_request_ref != LUA_REFNIL)
            {
                chain->single_route_handler = chain->server->on_request_ref;
                chain->single_route_handler_owned = false;
                chain->single_route_handler_arity = -1;
                chain->single_route_handler_vararg = true;
            }
            if (chain->route_stages.empty() && chain->single_route_handler == LUA_NOREF)
            {
                response.finished = true;
                if (chain->exchange)
                {
                    chain->exchange->send(404, {}, "not found");
                }
                http_chain_finish(L, chain);
                return;
            }
            chain->route_stage_index = 0;
            http_chain_run_normal_stage(L, chain, 0, true);
        }
    } // namespace net_detail

} // namespace selenite
