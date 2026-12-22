#include "selenite_rpc.hpp"
#include "selenite_http.hpp"

#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"
#include <asio.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "selenite_rpc_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace rpc_detail;

    namespace rpc_detail
    {
        int find_rpc_method(const RpcServerState& state, const std::string& name)
        {
            const auto it = state.methods.find(name);
            return it == state.methods.end() ? LUA_NOREF : it->second;
        }

        bool add_rpc_method(lua_State* L, RpcServerState& state, const std::string& name, int ref)
        {
            auto [it, inserted] = state.methods.emplace(name, ref);
            if (!inserted)
            {
                unref_ref(L, it->second);
                it->second = ref;
            }
            return true;
        }

        bool remove_rpc_method(lua_State* L, RpcServerState& state, const std::string& name)
        {
            const auto it = state.methods.find(name);
            if (it == state.methods.end())
            {
                return false;
            }
            unref_ref(L, it->second);
            state.methods.erase(it);
            return true;
        }

        bool load_rpc_methods(lua_State* L, int index, RpcServerState& state)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            lua_getfield(L, index, "methods");
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return true;
            }
            int table = lua_gettop(L);
            lua_pushnil(L);
            while (lua_next(L, table) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING || !lua_isfunction(L, -1))
                {
                    lua_pop(L, 3);
                    return false;
                }
                std::size_t len = 0;
                const char* name = lua_tolstring(L, -2, &len);
                lua_pushvalue(L, -1);
                int ref = luaL_ref(L, LUA_REGISTRYINDEX);
                add_rpc_method(L, state, std::string(name, len), ref);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            return true;
        }

        void push_rpc_context(lua_State* L, const RpcRequestData& data)
        {
            lua_createtable(L, 0, 4);
            push_string(L, data.method);
            lua_setfield(L, -2, "method");
            if (data.has_id)
            {
                json_to_lua(L, data.id);
            }
            else
            {
                lua_pushnil(L);
            }
            lua_setfield(L, -2, "id");

            lua_createtable(L, 0, data.headers ? static_cast<int>(data.headers->size()) : 0);
            if (data.headers)
            {
                for (const auto& entry : *data.headers)
                {
                    lua_pushlstring(L, entry.first.data(), entry.first.size());
                    push_string(L, entry.second);
                    lua_settable(L, -3);
                }
            }
            lua_setfield(L, -2, "headers");

            lua_createtable(L, 0, 2);
            push_string(L, data.remote_addr);
            lua_setfield(L, -2, "host");
            lua_pushinteger(L, static_cast<lua_Integer>(data.remote_port));
            lua_setfield(L, -2, "port");
            lua_setfield(L, -2, "peer");
        }

        RpcHandlerResponse make_rpc_handler_error_response(const json& id, long code, const std::string& message, const json* data)
        {
            RpcHandlerResponse out;
            out.status = 200;
            out.has_response = true;
            out.response = make_rpc_error(id, code, message, data);
            return out;
        }

        void cleanup_rpc_request(const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req)
            {
                return;
            }
            req->finished = true;
            if (auto server = req->server.lock())
            {
                server->active_requests.erase(req->request_id);
            }
            if (auto rt = req->runtime.lock())
            {
                rt->retire_event_target(req);
            }
            else
            {
                req->closed.store(true);
            }
            req->exchange.reset();
            req->items.clear();
            req->next_item = 0;
            req->in_flight = 0;
        }

        void cancel_rpc_request(lua_State* L, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req || req->finished)
            {
                return;
            }
            req->cancelled = true;
            for (auto& item : req->items)
            {
                if (!item.running)
                {
                    continue;
                }
                if (auto task = item.task.lock())
                {
                    task_cancel(L, task);
                }
                item.task.reset();
                item.running = false;
            }
            cleanup_rpc_request(req);
        }

        void cancel_rpc_requests_for_server(lua_State* L, RpcServerState& state)
        {
            std::vector<std::shared_ptr<RpcRequestState>> active;
            active.reserve(state.active_requests.size());
            for (auto& entry : state.active_requests)
            {
                if (auto req = entry.second.lock())
                {
                    active.push_back(std::move(req));
                }
            }
            state.active_requests.clear();
            for (auto& req : active)
            {
                cancel_rpc_request(L, req);
            }
        }

        void send_rpc_http_response(const std::shared_ptr<RpcRequestState>& req, int status, std::string body)
        {
            if (req->exchange)
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                req->exchange->send(status, std::move(headers), std::move(body));
            }
            cleanup_rpc_request(req);
        }

        RpcHandlerResponse build_rpc_handler_response(lua_State* co, const RpcServerState& state, const RpcRequestData& data)
        {
            RpcHandlerResponse out;
            out.status = 200;
            if (!data.has_id)
            {
                return out;
            }
            int results = lua_gettop(co);
            if (results >= 2 && lua_isnil(co, 1) && !lua_isnil(co, 2))
            {
                long code = -32603;
                std::string message;
                json detail;
                bool has_data = false;
                read_handler_error(co, 2, code, message, detail, has_data);
                out.has_response = true;
                out.response = make_rpc_error(data.id, code, message, has_data ? &detail : nullptr);
                return out;
            }

            json result = nullptr;
            if (results >= 1 && !lua_isnil(co, 1))
            {
                std::string error;
                if (!lua_to_json(co, 1, result, 0, error))
                {
                    out.has_response = true;
                    if (state.expose_errors)
                    {
                        json detail = error;
                        out.response = make_rpc_error(data.id, -32603, "result is not serializable", &detail);
                    }
                    else
                    {
                        out.response = make_rpc_error(data.id, -32603, "internal error", nullptr);
                    }
                    return out;
                }
            }
            out.has_response = true;
            out.response = make_rpc_result(data.id, std::move(result));
            return out;
        }

        void settle_rpc_item(const std::shared_ptr<RpcRequestState>& req, RpcPendingItem& item, RpcHandlerResponse handler_response)
        {
            item.running = false;
            item.task.reset();
            if (req->batch)
            {
                if (item.has_id)
                {
                    if (handler_response.status != 200)
                    {
                        item.has_raw_response = true;
                        item.raw_status = handler_response.status;
                        item.raw_body = std::move(handler_response.body);
                    }
                    else if (handler_response.has_response)
                    {
                        item.has_response = true;
                        item.response = std::move(handler_response.response);
                    }
                }
            }
            else if (item.has_id)
            {
                if (handler_response.status != 200)
                {
                    item.has_raw_response = true;
                    item.raw_status = handler_response.status;
                    item.raw_body = std::move(handler_response.body);
                }
                else if (handler_response.has_response)
                {
                    item.has_response = true;
                    item.response = std::move(handler_response.response);
                }
                else
                {
                    item.has_raw_response = true;
                    item.raw_status = 200;
                    item.raw_body = std::move(handler_response.body);
                }
            }
            item.settled = true;
            item.data.reset();
        }

        void finish_rpc_request(const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req || req->finished || req->cancelled)
            {
                return;
            }
            if (!req->batch)
            {
                if (req->items.empty() || !req->items[0].has_id)
                {
                    send_rpc_http_response(req, 204, std::string());
                    return;
                }
                RpcPendingItem& item = req->items[0];
                if (item.has_raw_response)
                {
                    send_rpc_http_response(req, item.raw_status, std::move(item.raw_body));
                    return;
                }
                if (item.has_response)
                {
                    send_rpc_http_response(req, 200, json_dump_safe(item.response));
                    return;
                }
                send_rpc_http_response(req, 200, std::string());
                return;
            }
            json responses = json::array();
            for (auto& item : req->items)
            {
                if (item.precomputed)
                {
                    responses.push_back(std::move(item.response));
                    continue;
                }
                if (!item.has_id)
                {
                    continue;
                }
                if (item.has_raw_response && item.raw_status != 200)
                {
                    responses.push_back(make_rpc_error(item.id, -32603, "handler unavailable", nullptr));
                }
                else if (!item.has_response)
                {
                    responses.push_back(make_rpc_error(item.id, -32603, "invalid handler response", nullptr));
                }
                else
                {
                    responses.push_back(std::move(item.response));
                }
            }
            if (responses.empty())
            {
                send_rpc_http_response(req, 204, std::string());
                return;
            }
            send_rpc_http_response(req, 200, json_dump_safe(responses));
        }

        void continue_rpc_request(lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req);

        void complete_rpc_handler_success(
            lua_State* L, lua_State* co, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req, std::size_t index)
        {
            if (!state || !req || req->finished || req->cancelled || index >= req->items.size())
            {
                return;
            }
            RpcPendingItem& item = req->items[index];
            if (!item.running || item.settled || !item.data)
            {
                return;
            }
            RpcHandlerResponse handler_response = build_rpc_handler_response(co, *state, *item.data);
            if (req->in_flight > 0)
            {
                --req->in_flight;
            }
            settle_rpc_item(req, item, std::move(handler_response));
            continue_rpc_request(L, state, req);
        }

        void complete_rpc_handler_error(
            lua_State* L, const std::string& message, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req,
            std::size_t index)
        {
            if (!state || !req || req->finished || req->cancelled || index >= req->items.size())
            {
                return;
            }
            RpcPendingItem& item = req->items[index];
            if (!item.running || item.settled || !item.data)
            {
                return;
            }
            std::string message_text = message.empty() ? "handler error" : message;
            report_callback_error(L, "rpc handler", message_text);
            RpcHandlerResponse handler_response;
            handler_response.status = 200;
            if (item.data->has_id)
            {
                handler_response.has_response = true;
                if (state->expose_errors)
                {
                    json detail = message_text;
                    handler_response.response = make_rpc_error(item.data->id, -32603, "internal error", &detail);
                }
                else
                {
                    handler_response.response = make_rpc_error(item.data->id, -32603, "internal error", nullptr);
                }
            }
            if (req->in_flight > 0)
            {
                --req->in_flight;
            }
            settle_rpc_item(req, item, std::move(handler_response));
            continue_rpc_request(L, state, req);
        }

        bool start_rpc_item_task(
            lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req, std::size_t index,
            RpcPendingItem& item, int handler_ref, RpcHandlerResponse& immediate)
        {
            std::shared_ptr<Runtime> rt = req->runtime.lock();
            if (!rt)
            {
                immediate.status = 503;
                immediate.body = "no runtime";
                return false;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, handler_ref);
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, top);
                immediate = make_rpc_handler_error_response(item.data->id, -32603, "internal error", nullptr);
                return false;
            }
            if (item.data->has_params)
            {
                if (!json_to_lua(L, item.data->params))
                {
                    lua_settop(L, top);
                    immediate = make_rpc_handler_error_response(item.data->id, -32603, "internal error", nullptr);
                    return false;
                }
            }
            else
            {
                lua_pushnil(L);
            }
            push_rpc_context(L, *item.data);

            std::shared_ptr<RpcServerState> state_keep = state;
            std::shared_ptr<RpcRequestState> req_keep = req;
            auto on_complete = [state_keep, req_keep, index](lua_State* L, lua_State* co) {
                complete_rpc_handler_success(L, co, state_keep, req_keep, index);
            };
            auto on_error = [state_keep, req_keep, index](lua_State* L, const std::string& message, const std::string&) {
                complete_rpc_handler_error(L, message, state_keep, req_keep, index);
            };
            auto task = rt->start_task(L, 2, on_complete, on_error);
            item.running = true;
            item.task = task;
            return true;
        }

        void continue_rpc_request(lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!state || !req || req->finished || req->cancelled || req->advancing)
            {
                return;
            }
            req->advancing = true;
            const std::size_t limit = req->batch ? state->batch_concurrency : 1;
            while (req->next_item < req->items.size())
            {
                RpcPendingItem& item = req->items[req->next_item];
                if (item.precomputed || item.settled)
                {
                    item.settled = true;
                    ++req->next_item;
                    continue;
                }
                if (!item.data)
                {
                    item.settled = true;
                    ++req->next_item;
                    continue;
                }
                if (req->batch && req->in_flight >= limit)
                {
                    break;
                }
                if (state->closed.load() || state->closing.load())
                {
                    RpcHandlerResponse immediate;
                    immediate.status = 503;
                    immediate.body = "server closed";
                    settle_rpc_item(req, item, std::move(immediate));
                    ++req->next_item;
                    continue;
                }
                int handler_ref = find_rpc_method(*state, item.data->method);
                if (handler_ref == LUA_NOREF || handler_ref == LUA_REFNIL)
                {
                    RpcHandlerResponse immediate = make_rpc_handler_error_response(item.id, -32601, "method not found", nullptr);
                    settle_rpc_item(req, item, std::move(immediate));
                    ++req->next_item;
                    continue;
                }
                const std::size_t index = req->next_item;
                RpcHandlerResponse immediate;
                if (start_rpc_item_task(L, state, req, index, item, handler_ref, immediate))
                {
                    ++req->in_flight;
                    ++req->next_item;
                    continue;
                }
                settle_rpc_item(req, item, std::move(immediate));
                ++req->next_item;
            }
            const bool done = !req->finished && !req->cancelled && req->next_item >= req->items.size() && req->in_flight == 0;
            if (done)
            {
                finish_rpc_request(req);
            }
            req->advancing = false;
        }

        std::shared_ptr<std::vector<std::pair<std::string, std::string>>> collect_rpc_headers(const HttpRequest& request)
        {
            auto request_headers = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
            request_headers->reserve(request.headers.size());
            for (const auto& entry : request.headers)
            {
                std::string name = entry.first;
                lowercase_string(name);
                request_headers->emplace_back(std::move(name), entry.second);
            }
            return request_headers;
        }

        void dispatch_rpc_http_owner(lua_State* L, const std::shared_ptr<RpcServerState>& state, const std::shared_ptr<RpcRequestState>& req)
        {
            if (!req || req->finished || req->cancelled)
            {
                return;
            }
            if (!state || !req->exchange)
            {
                cleanup_rpc_request(req);
                return;
            }
            req->request_id = state->next_request_id++;
            const HttpRequest& request = req->exchange->request();
            if (request.path != state->path)
            {
                send_rpc_http_response(req, 404, "not found");
                return;
            }

            if (state->max_body_bytes > 0 && request.body.size() > static_cast<std::size_t>(state->max_body_bytes))
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "request too large", nullptr)));
                return;
            }
            json parsed = json::parse(request.body, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_array())
            {
                if (parsed.empty())
                {
                    send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "invalid request", nullptr)));
                    return;
                }
                if (parsed.size() > 1024)
                {
                    send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "batch is too large", nullptr)));
                    return;
                }
                auto request_headers = collect_rpc_headers(request);
                req->batch = true;
                req->items.reserve(parsed.size());
                for (const auto& item_json : parsed)
                {
                    RpcPendingItem item;
                    if (!item_json.is_object())
                    {
                        item.precomputed = true;
                        item.response = make_rpc_error(nullptr, -32600, "invalid request", nullptr);
                        req->items.push_back(std::move(item));
                        continue;
                    }
                    const bool has_id = item_json.contains("id");
                    json id = nullptr;
                    if (has_id)
                    {
                        id = item_json["id"];
                        if (!(id.is_null() || id.is_string() || id.is_number()))
                        {
                            item.precomputed = true;
                            item.response = make_rpc_error(nullptr, -32600, "invalid request", nullptr);
                            req->items.push_back(std::move(item));
                            continue;
                        }
                    }
                    const bool valid = item_json.contains("jsonrpc") && item_json["jsonrpc"].is_string()
                        && item_json["jsonrpc"].get<std::string>() == "2.0" && item_json.contains("method") && item_json["method"].is_string()
                        && !item_json["method"].get<std::string>().empty();
                    if (!valid)
                    {
                        item.precomputed = true;
                        item.response = make_rpc_error(has_id ? id : json(nullptr), -32600, "invalid request", nullptr);
                        req->items.push_back(std::move(item));
                        continue;
                    }
                    item.has_id = has_id;
                    item.id = id;
                    auto data = std::make_shared<RpcRequestData>();
                    data->method = item_json["method"].get<std::string>();
                    data->id = id;
                    data->has_id = has_id;
                    if (item_json.contains("params"))
                    {
                        data->params = item_json["params"];
                        data->has_params = true;
                    }
                    data->headers = request_headers;
                    data->remote_addr = request.remote_addr;
                    data->remote_port = request.remote_port;
                    item.data = std::move(data);
                    req->items.push_back(std::move(item));
                }
                state->active_requests[req->request_id] = req;
                continue_rpc_request(L, state, req);
                return;
            }
            if (parsed.is_discarded() || !parsed.is_object())
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32700, "parse error", nullptr)));
                return;
            }

            json id = nullptr;
            bool has_id = parsed.contains("id");
            if (has_id)
            {
                id = parsed["id"];
                if (!(id.is_null() || id.is_string() || id.is_number()))
                {
                    send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(nullptr, -32600, "invalid request", nullptr)));
                    return;
                }
            }

            bool valid = parsed.contains("jsonrpc") && parsed["jsonrpc"].is_string() && parsed["jsonrpc"].get<std::string>() == "2.0"
                && parsed.contains("method") && parsed["method"].is_string() && !parsed["method"].get<std::string>().empty();
            if (!valid)
            {
                send_rpc_http_response(req, 200, json_dump_safe(make_rpc_error(has_id ? id : json(nullptr), -32600, "invalid request", nullptr)));
                return;
            }

            req->batch = false;
            RpcPendingItem item;
            item.has_id = has_id;
            item.id = id;
            auto data = std::make_shared<RpcRequestData>();
            data->method = parsed["method"].get<std::string>();
            data->id = id;
            data->has_id = has_id;
            if (parsed.contains("params"))
            {
                data->params = parsed["params"];
                data->has_params = true;
            }
            data->headers = collect_rpc_headers(request);
            data->remote_addr = request.remote_addr;
            data->remote_port = request.remote_port;
            item.data = std::move(data);
            req->items.push_back(std::move(item));
            state->active_requests[req->request_id] = req;
            continue_rpc_request(L, state, req);
        }

        bool RpcRequestState::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            std::shared_ptr<RpcRequestState> request = std::static_pointer_cast<RpcRequestState>(self);
            if (request->finished || request->cancelled || request->closed.load())
            {
                return true;
            }
            if (std::holds_alternative<RpcRequestDispatchEvent>(payload))
            {
                std::shared_ptr<RpcServerState> server = request->server.lock();
                if (!server)
                {
                    cleanup_rpc_request(request);
                    return true;
                }
                dispatch_rpc_http_owner(L, server, request);
                return true;
            }
            if (std::holds_alternative<RpcRequestCancelEvent>(payload))
            {
                cancel_rpc_request(L, request);
                return true;
            }
            return false;
        }

        int rpc_server_method(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t len = 0;
            const char* name = luaL_checklstring(L, 2, &len);
            std::string method(name != nullptr ? name : "", len);
            if (lua_is_removal_sentinel(L, 3))
            {
                remove_rpc_method(L, *state, method);
                lua_pushvalue(L, 1);
                return 1;
            }
            luaL_checktype(L, 3, LUA_TFUNCTION);
            lua_pushvalue(L, 3);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            add_rpc_method(L, *state, method, ref);
            lua_pushvalue(L, 1);
            return 1;
        }

        int rpc_server_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int rpc_server_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "method") == 0)
                {
                    fn = &rpc_server_method;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &rpc_server_close;
                }
                else if (std::strcmp(key, "port") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->bound_port));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "io_workers") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        const std::size_t count = state->server ? state->server->io_workers() : state->io_workers;
                        push_lua_unsigned(L, static_cast<unsigned long long>(count));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "host") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        push_string(L, state->host);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_running") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcServerState>*>(luaL_checkudata(L, 1, "selenite.rpc.server"))->state;
                        lua_pushboolean(L, state->server && state->server->is_running() ? 1 : 0);
                        return 1;
                    };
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
    } // namespace rpc_detail

    namespace rpc_detail
    {
        int rpc_server_gc(lua_State* L)
        {
            return state_gc<RpcServerState>(L);
        }
    } // namespace rpc_detail

} // namespace selenite
