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
        void push_rpc_error_table(lua_State* L, const RpcCompletion& completion, std::uint64_t handle)
        {
            lua_createtable(L, 0, 6);
            if (completion.type == RpcCompletion::kind::rpc_error)
            {
                lua_pushinteger(L, static_cast<lua_Integer>(completion.rpc_code));
                lua_setfield(L, -2, "code");
                push_string(L, completion.message);
                lua_setfield(L, -2, "message");
                if (completion.has_data)
                {
                    json_to_lua(L, completion.data);
                    lua_setfield(L, -2, "data");
                }
            }
            else
            {
                lua_pushstring(L, "rpc_error");
                lua_setfield(L, -2, "code");
                push_string(L, completion.message);
                lua_setfield(L, -2, "message");
                push_string(L, completion.cause);
                lua_setfield(L, -2, "cause");
            }
            lua_pushstring(L, "rpc");
            lua_setfield(L, -2, "module");
            push_lua_unsigned(L, static_cast<unsigned long long>(handle));
            lua_setfield(L, -2, "handle");
        }

        void push_rpc_closed_error(lua_State* L, std::uint64_t handle)
        {
            lua_createtable(L, 0, 4);
            lua_pushstring(L, "closed");
            lua_setfield(L, -2, "code");
            lua_pushstring(L, "call is closed");
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "rpc");
            lua_setfield(L, -2, "module");
            push_lua_unsigned(L, static_cast<unsigned long long>(handle));
            lua_setfield(L, -2, "handle");
        }

        bool close_rpc_call(lua_State* L, const std::shared_ptr<RpcCallState>& state)
        {
            if (state->closed.exchange(true))
            {
                return false;
            }
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            return true;
        }

        void dispatch_rpc_completion(lua_State* L, const std::shared_ptr<RpcCallState>& state, const std::shared_ptr<RpcCompletion>& completion)
        {
            if (state->closed.load() || !completion || completion->type == RpcCompletion::kind::none)
            {
                return;
            }

            if (completion->type == RpcCompletion::kind::result)
            {
                if (state->on_response_ref != LUA_NOREF && state->on_response_ref != LUA_REFNIL)
                {
                    call_ref(L, state->on_response_ref, [&](lua_State* L) {
                        json_to_lua(L, completion->result);
                        return 1;
                    });
                }
            }
            else if (state->on_error_ref != LUA_NOREF && state->on_error_ref != LUA_REFNIL)
            {
                call_ref(L, state->on_error_ref, [&](lua_State* L) {
                    push_rpc_error_table(L, *completion, state->id);
                    return 1;
                });
            }
            else
            {
                call_ref(L, state->on_response_ref, [&](lua_State* L) {
                    lua_pushnil(L);
                    push_rpc_error_table(L, *completion, state->id);
                    return 2;
                });
            }

            close_rpc_call(L, state);
        }

        bool RpcCallState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            auto* event = std::get_if<RpcCompletionEvent>(&payload);
            if (!event)
            {
                return false;
            }
            dispatch_rpc_completion(L, std::static_pointer_cast<RpcCallState>(self), event->completion);
            return true;
        }

        void finish_rpc_call(const std::shared_ptr<RpcCallState>& state, RpcCompletion completion)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                return;
            }
            auto completion_ptr = std::make_shared<RpcCompletion>(std::move(completion));
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                state->completion = completion_ptr;
            }
            RpcCompletionEvent event;
            event.target = make_event_target(*state);
            event.completion = std::move(completion_ptr);
            rt->post_completion_event(make_stabilized_event(std::move(event)));
        }

        bool submit_rpc_call(const std::shared_ptr<RpcCallState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }

            auto post_transport_error = [&](const char* cause, const std::string& message) {
                RpcCompletion completion;
                completion.type = RpcCompletion::kind::transport_error;
                completion.cause = cause;
                completion.message = message;
                finish_rpc_call(state, std::move(completion));
                return true;
            };

            if (!state->config)
            {
                return post_transport_error("invalid_argument", "invalid url");
            }
            const RpcClientConfig& config = *state->config;
            const ParsedHttpUrl& parts = *config.parsed_url;
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                return post_transport_error("tls_unavailable", "https requires a build with TLS support");
            }
#endif

            std::string body;
            try
            {
                if (state->batch)
                {
                    body = state->batch_requests.dump();
                }
                else
                {
                    json envelope = json::object();
                    envelope["jsonrpc"] = "2.0";
                    envelope["id"] = state->rpc_id;
                    envelope["method"] = state->method;
                    if (state->has_params)
                    {
                        envelope["params"] = state->params;
                    }
                    body = envelope.dump();
                }
            }
            catch (const std::exception& e)
            {
                return post_transport_error("http_error", e.what());
            }
            catch (...)
            {
                return post_transport_error("http_error", "unknown rpc error");
            }

            std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> headers;
            if (state->has_header_overrides)
            {
                auto prepared = std::make_shared<std::vector<std::pair<std::string, std::string>>>(state->headers);
                bool has_content_type = false;
                for (const auto& entry : *prepared)
                {
                    if (header_name_equal(entry.first, "content-type"))
                    {
                        has_content_type = true;
                        break;
                    }
                }
                if (!has_content_type)
                {
                    prepared->emplace_back("Content-Type", "application/json");
                }
                headers = std::move(prepared);
            }
            else
            {
                headers = config.default_headers;
            }

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = "POST";
            transfer->options.url = config.url;
            transfer->options.parsed_url = config.parsed_url;
            transfer->options.canonical_url = config.canonical_url;
            transfer->options.body = std::move(body);
            transfer->options.shared_headers = std::move(headers);
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = false;
            transfer->options.verify_tls = config.verify_tls;
            transfer->options.max_response_bytes = state->max_response_bytes;
            transfer->options.http_version = config.http_version;
            transfer->options.proxy = config.proxy;
            transfer->options.ca_pem = config.ca_pem;
            transfer->on_complete = [state](HttpResult result) {
                if (state->closed.load())
                {
                    return;
                }
                if (!result.ok)
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::transport_error;
                    completion.cause = std::move(result.error_code);
                    completion.message = std::move(result.error_message);
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                if (state->batch)
                {
                    if (result.status < 200 || result.status >= 300)
                    {
                        RpcCompletion completion;
                        completion.type = RpcCompletion::kind::transport_error;
                        completion.cause = "http_error";
                        completion.message = "http status " + std::to_string(result.status);
                        finish_rpc_call(state, std::move(completion));
                        return;
                    }
                    json parsed_batch = json::parse(result.body, nullptr, false);
                    if (parsed_batch.is_discarded() || !parsed_batch.is_array())
                    {
                        RpcCompletion completion;
                        completion.type = RpcCompletion::kind::transport_error;
                        completion.cause = "protocol_error";
                        completion.message = "invalid JSON-RPC batch response";
                        finish_rpc_call(state, std::move(completion));
                        return;
                    }
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::result;
                    completion.result = std::move(parsed_batch);
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                json parsed = json::parse(result.body, nullptr, false);
                if (parsed.is_discarded() || !parsed.is_object() || (!parsed.contains("error") && !parsed.contains("result")))
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::transport_error;
                    if (result.status < 200 || result.status >= 300)
                    {
                        completion.cause = "http_error";
                        completion.message = "http status " + std::to_string(result.status);
                    }
                    else
                    {
                        completion.cause = "protocol_error";
                        completion.message = "invalid JSON-RPC response";
                    }
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                if (parsed.contains("error") && parsed["error"].is_object())
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::rpc_error;
                    json& error = parsed["error"];
                    if (error.contains("code") && error["code"].is_number_integer())
                    {
                        completion.rpc_code = static_cast<long>(error["code"].get<long long>());
                    }
                    else if (error.contains("code") && error["code"].is_number_unsigned())
                    {
                        completion.rpc_code = static_cast<long>(error["code"].get<unsigned long long>());
                    }
                    else
                    {
                        completion.rpc_code = -32603;
                    }
                    if (error.contains("message") && error["message"].is_string())
                    {
                        completion.message = error["message"].get<std::string>();
                    }
                    else
                    {
                        completion.message = "rpc error";
                    }
                    if (error.contains("data"))
                    {
                        completion.has_data = true;
                        completion.data = std::move(error["data"]);
                    }
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                if (!parsed.contains("result"))
                {
                    RpcCompletion completion;
                    completion.type = RpcCompletion::kind::transport_error;
                    completion.cause = "protocol_error";
                    completion.message = "invalid JSON-RPC response";
                    finish_rpc_call(state, std::move(completion));
                    return;
                }

                RpcCompletion completion;
                completion.type = RpcCompletion::kind::result;
                completion.result = std::move(parsed["result"]);
                finish_rpc_call(state, std::move(completion));
            };
            return state->http_client->submit(transfer);
        }

        bool submit_rpc_notify(const std::shared_ptr<RpcNotifyState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }
            auto finish = [rt, state]() {
                if (!rt || rt->closed.load() || state->closed.load())
                {
                    return;
                }
                RpcNotifyCleanupEvent event;
                event.target = make_event_target(*state);
                rt->post_event(make_stabilized_event(std::move(event)));
            };

            if (!state->config)
            {
                finish();
                return true;
            }
            const RpcClientConfig& config = *state->config;
            const ParsedHttpUrl& parts = *config.parsed_url;
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                finish();
                return true;
            }
#endif

            std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> headers;
            if (state->has_header_overrides)
            {
                auto prepared = std::make_shared<std::vector<std::pair<std::string, std::string>>>(state->headers);
                bool has_content_type = false;
                for (const auto& entry : *prepared)
                {
                    if (header_name_equal(entry.first, "content-type"))
                    {
                        has_content_type = true;
                        break;
                    }
                }
                if (!has_content_type)
                {
                    prepared->emplace_back("Content-Type", "application/json");
                }
                headers = std::move(prepared);
            }
            else
            {
                headers = config.default_headers;
            }

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = "POST";
            transfer->options.url = config.url;
            transfer->options.parsed_url = config.parsed_url;
            transfer->options.canonical_url = config.canonical_url;
            transfer->options.body = std::move(state->body);
            transfer->options.shared_headers = std::move(headers);
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = false;
            transfer->options.verify_tls = config.verify_tls;
            transfer->options.http_version = config.http_version;
            transfer->options.proxy = config.proxy;
            transfer->options.ca_pem = config.ca_pem;
            transfer->on_body = [](const char*, std::size_t) { return HttpBodyAction::proceed; };
            transfer->on_complete = [finish = std::move(finish)](HttpResult) { finish(); };
            return state->http_client->submit(transfer);
        }

        bool RpcNotifyState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<RpcNotifyCleanupEvent>(payload))
            {
                return false;
            }
            std::shared_ptr<RpcNotifyState> state = std::static_pointer_cast<RpcNotifyState>(self);
            if (state->closed.exchange(true))
            {
                return true;
            }
            state->stop_transport();
            if (auto owner = state->runtime.lock())
            {
                owner->remove_aux_handle(state->id, L);
            }
            state->release_refs(L);
            return true;
        }

        int rpc_call_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.rpc.call"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion_resumed)
                {
                    return 0;
                }
                state->completion_resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            lua_call(L, 1, 0);
            return 0;
        }

        int rpc_call_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.rpc.call"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion_resumed)
                {
                    return 0;
                }
                state->completion_resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushnil(L);
            lua_pushvalue(L, 1);
            lua_call(L, 2, 0);
            return 0;
        }

        int rpc_call_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.rpc.call"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &rpc_call_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &rpc_call_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            std::shared_ptr<RpcCompletion> completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion && state->completion->type != RpcCompletion::kind::none && !state->completion_resumed)
                {
                    state->completion_resumed = true;
                    ready = true;
                    completion = state->completion;
                }
            }

            if (ready)
            {
                lua_pushvalue(L, 1);
                if (completion->type == RpcCompletion::kind::result)
                {
                    json_to_lua(L, completion->result);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_rpc_error_table(L, *completion, state->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int rpc_call_await(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;

            bool completed = false;
            std::shared_ptr<RpcCompletion> completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion && state->completion->type != RpcCompletion::kind::none)
                {
                    state->completion_resumed = true;
                    completed = true;
                    completion = state->completion;
                }
            }

            if (completed)
            {
                close_rpc_call(L, state);
                if (completion->type == RpcCompletion::kind::result)
                {
                    json_to_lua(L, completion->result);
                    return 1;
                }
                lua_pushnil(L);
                push_rpc_error_table(L, *completion, state->id);
                return 2;
            }

            if (state->closed.load())
            {
                lua_pushnil(L);
                push_rpc_closed_error(L, state->id);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &rpc_call_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int rpc_call_set_handler(lua_State* L, int RpcCallState::* slot)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int ref = lua_capture_optional_handler(L, 2);
            unref_ref(L, state.get()->*slot);
            state.get()->*slot = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rpc_call_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;
            bool closed = close_rpc_call(L, state);
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int rpc_call_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return rpc_call_set_handler(L, &RpcCallState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return rpc_call_set_handler(L, &RpcCallState::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &rpc_call_await;
                }
                else if (std::strcmp(key, "cancel") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &rpc_call_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcCallState>*>(luaL_checkudata(L, 1, "selenite.rpc.call"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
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

        int rpc_client_call(lua_State* L)
        {
            auto client = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
            if (client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }

            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            if (method_len == 0 || !valid_utf8(std::string_view(method, method_len)))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!lua_isnoneornil(L, 3) && !lua_istable(L, 3))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            if (!client->config)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            auto state = std::make_shared<RpcCallState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->config = client->config;
            state->method.assign(method, method_len);
            state->timeout_ms = client->config->timeout_ms;
            state->max_response_bytes = client->config->max_response_bytes;
            state->rpc_id = state->id;

            if (lua_istable(L, 3))
            {
                std::string error;
                if (!lua_to_json(L, 3, state->params, 0, error))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->has_params = true;
            }

            if (lua_istable(L, 4))
            {
                state->timeout_ms = table_integer(L, 4, "timeout_ms", state->timeout_ms);
                state->max_response_bytes = table_integer(L, 4, "max_response_bytes", state->max_response_bytes);
                if (state->max_response_bytes < 0)
                {
                    state->max_response_bytes = k_default_response_bytes;
                }
                std::vector<std::pair<std::string, std::string>> extra;
                read_nested_headers(L, 4, extra);
                if (!extra.empty())
                {
                    state->headers = state->config->headers;
                    apply_headers_override(state->headers, extra);
                    state->has_header_overrides = true;
                }
            }

            std::shared_ptr<HttpClient> http_client = ensure_http_client(rt);
            if (!http_client)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }
            state->http_client = http_client;
            rt->add_aux_handle(state);
            if (!submit_rpc_call(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.rpc.call");
            return 1;
        }

        int rpc_client_batch(lua_State* L)
        {
            auto client = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
            if (client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            const std::size_t count = table_length(L, 2);
            if (count == 0 || count > 1024)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            if (!client->config)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            auto state = std::make_shared<RpcCallState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->config = client->config;
            state->timeout_ms = client->config->timeout_ms;
            state->max_response_bytes = client->config->max_response_bytes;
            state->batch = true;

            json requests = json::array();
            for (std::size_t i = 1; i <= count; ++i)
            {
                lua_rawgeti(L, 2, static_cast<int>(i));
                if (!lua_istable(L, -1))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }

                lua_getfield(L, -1, "method");
                std::size_t method_length = 0;
                const char* method_data = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &method_length) : nullptr;
                const std::string_view method_view(method_data != nullptr ? method_data : "", method_length);
                std::string method(method_view);
                lua_pop(L, 1);
                if (method_view.empty() || !valid_utf8(method_view))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }

                json params;
                bool has_params = false;
                lua_getfield(L, -1, "params");
                if (!lua_isnil(L, -1))
                {
                    std::string error;
                    if (!lua_to_json(L, -1, params, 0, error))
                    {
                        lua_pop(L, 2);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    has_params = true;
                }
                lua_pop(L, 1);
                lua_pop(L, 1);

                json envelope = json::object();
                envelope["jsonrpc"] = "2.0";
                envelope["id"] = std::to_string(state->id) + "-" + std::to_string(i);
                envelope["method"] = std::move(method);
                if (has_params)
                {
                    envelope["params"] = std::move(params);
                }
                requests.push_back(std::move(envelope));
            }
            state->batch_requests = std::move(requests);

            if (lua_istable(L, 3))
            {
                state->timeout_ms = table_integer(L, 3, "timeout_ms", state->timeout_ms);
                std::vector<std::pair<std::string, std::string>> extra;
                read_nested_headers(L, 3, extra);
                if (!extra.empty())
                {
                    state->headers = state->config->headers;
                    apply_headers_override(state->headers, extra);
                    state->has_header_overrides = true;
                }
            }

            std::shared_ptr<HttpClient> http_client = ensure_http_client(rt);
            if (!http_client)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }
            state->http_client = http_client;
            rt->add_aux_handle(state);
            if (!submit_rpc_call(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.rpc.call");
            return 1;
        }

        int rpc_client_notify(lua_State* L)
        {
            auto client = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
            if (client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }

            std::size_t method_length = 0;
            const char* method = luaL_checklstring(L, 2, &method_length);
            if (method_length == 0 || !valid_utf8(std::string_view(method, method_length)))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            json params;
            bool has_params = false;
            if (!lua_isnoneornil(L, 3))
            {
                std::string error;
                if (!lua_to_json(L, 3, params, 0, error))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                has_params = true;
            }

            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            if (!client->config)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            auto state = std::make_shared<RpcNotifyState>();
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->config = client->config;
            state->timeout_ms = client->config->timeout_ms;

            if (lua_istable(L, 4))
            {
                state->timeout_ms = table_integer(L, 4, "timeout_ms", state->timeout_ms);
                std::vector<std::pair<std::string, std::string>> extra;
                read_nested_headers(L, 4, extra);
                if (!extra.empty())
                {
                    state->headers = state->config->headers;
                    apply_headers_override(state->headers, extra);
                    state->has_header_overrides = true;
                }
            }

            try
            {
                json envelope = json::object();
                envelope["jsonrpc"] = "2.0";
                envelope["method"] = std::string(method, method_length);
                if (has_params)
                {
                    envelope["params"] = std::move(params);
                }
                state->body = envelope.dump();
            }
            catch (const std::exception&)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            catch (...)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::shared_ptr<HttpClient> http_client = ensure_http_client(rt);
            if (!http_client)
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }
            state->http_client = http_client;
            rt->add_aux_handle(state);
            if (!submit_rpc_notify(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            lua_pushboolean(L, 1);
            return 1;
        }

        int rpc_client_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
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

        int rpc_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "call") == 0)
                {
                    fn = &rpc_client_call;
                }
                else if (std::strcmp(key, "batch") == 0)
                {
                    fn = &rpc_client_batch;
                }
                else if (std::strcmp(key, "notify") == 0)
                {
                    fn = &rpc_client_notify;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &rpc_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_open") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RpcClientState>*>(luaL_checkudata(L, 1, "selenite.rpc.client"))->state;
                        lua_pushboolean(L, state->closed.load() ? 0 : 1);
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
        int rpc_call_gc(lua_State* L)
        {
            return state_gc<RpcCallState>(L);
        }

        int rpc_client_gc(lua_State* L)
        {
            return state_gc<RpcClientState>(L);
        }
    } // namespace rpc_detail

} // namespace selenite
