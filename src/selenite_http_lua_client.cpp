#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        // ------------------------------------------------------------------
        // HTTP client
        // ------------------------------------------------------------------

        struct HttpCompletion
        {
            enum class kind
            {
                none,
                response,
                error
            };

            kind type = kind::none;
            bool resumed = false;
            int status = 0;
            std::string reason;
            std::string body;
            std::string url;
            std::vector<std::pair<std::string, std::string>> headers;
            std::string http_version;
            std::string error_code;
            std::string error_message;
        };

        struct HttpRequestState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;

            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::string method;
            std::string url;
            std::string body;
            std::vector<std::pair<std::string, std::string>> headers;
            long timeout_ms = k_default_timeout_ms;
            bool follow_redirects = false;
            bool safe_redirects = true;
            long max_redirects = 10;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;

            std::mutex completion_mutex;
            HttpCompletion completion;

            void stop_transport() override
            {
                if (http_client)
                {
                    http_client->cancel(id);
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, on_response_ref);
                unref_ref(L, on_error_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        void push_completion_response(lua_State* L, const HttpResponseEvent& completion)
        {
            lua_createtable(L, 0, 5);
            lua_pushinteger(L, static_cast<lua_Integer>(completion.status));
            lua_setfield(L, -2, "status");
            push_string(L, completion.reason);
            lua_setfield(L, -2, "reason");
            push_string(L, completion.url);
            lua_setfield(L, -2, "url");
            push_string(L, completion.body);
            lua_setfield(L, -2, "body");
            push_string(L, completion.http_version);
            lua_setfield(L, -2, "http_version");
            push_headers(L, completion.headers);
            lua_setfield(L, -2, "headers");
        }

        void push_completion_response(lua_State* L, const HttpCompletion& completion)
        {
            lua_createtable(L, 0, 5);
            lua_pushinteger(L, static_cast<lua_Integer>(completion.status));
            lua_setfield(L, -2, "status");
            push_string(L, completion.reason);
            lua_setfield(L, -2, "reason");
            push_string(L, completion.url);
            lua_setfield(L, -2, "url");
            push_string(L, completion.body);
            lua_setfield(L, -2, "body");
            push_string(L, completion.http_version);
            lua_setfield(L, -2, "http_version");
            push_headers(L, completion.headers);
            lua_setfield(L, -2, "headers");
        }

        void push_completion_error(lua_State* L, const HttpResponseEvent& completion)
        {
            push_error_table(L, completion.error_code.c_str(), completion.error_message);
        }

        void push_completion_error(lua_State* L, const HttpCompletion& completion)
        {
            push_error_table(L, completion.error_code.c_str(), completion.error_message);
        }

        bool finish_http_request(lua_State* L, const std::shared_ptr<HttpRequestState>& state)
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

        void dispatch_http_completion(lua_State* L, const std::shared_ptr<HttpRequestState>& state, const HttpResponseEvent& completion)
        {
            if (state->closed.load())
            {
                return;
            }

            if (completion.ok)
            {
                if (state->on_response_ref != LUA_NOREF && state->on_response_ref != LUA_REFNIL)
                {
                    call_ref(L, state->on_response_ref, [&](lua_State* L) {
                        push_completion_response(L, completion);
                        return 1;
                    });
                }
            }
            else if (state->on_error_ref != LUA_NOREF && state->on_error_ref != LUA_REFNIL)
            {
                call_ref(L, state->on_error_ref, [&](lua_State* L) {
                    push_completion_error(L, completion);
                    return 1;
                });
            }
            else
            {
                call_ref(L, state->on_response_ref, [&](lua_State* L) {
                    lua_pushnil(L);
                    push_completion_error(L, completion);
                    return 2;
                });
            }

            finish_http_request(L, state);
        }

        bool HttpRequestState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            if (auto completion = std::get_if<HttpResponseEvent>(&payload))
            {
                dispatch_http_completion(L, std::static_pointer_cast<HttpRequestState>(self), *completion);
                return true;
            }
            return false;
        }

        bool submit_http_request(const std::shared_ptr<HttpRequestState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }

            auto post_error = [&](const char* code, const char* message) {
                {
                    std::lock_guard<std::mutex> lock(state->completion_mutex);
                    state->completion.type = HttpCompletion::kind::error;
                    state->completion.error_code = code;
                    state->completion.error_message = message;
                }
                HttpResponseEvent event;
                event.target = make_event_target(*state);
                event.ok = false;
                event.error_code = code;
                event.error_message = message;
                rt->post_completion_event(make_stabilized_event(std::move(event)));
                return true;
            };

            UrlParts parts;
            if (!parse_url_parts(state->url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                return post_error("invalid_argument", "invalid url");
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                return post_error("tls_unavailable", "https requires a build with TLS support");
            }
#endif

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = state->method;
            transfer->options.url = state->url;
            transfer->options.body = state->body;
            transfer->options.headers = state->headers;
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = state->follow_redirects;
            transfer->options.safe_redirects = state->safe_redirects;
            transfer->options.max_redirects = state->max_redirects;
            transfer->options.verify_tls = state->verify_tls;
            transfer->options.max_response_bytes = state->max_response_bytes;
            transfer->options.http_version = state->http_version;
            transfer->options.proxy = state->proxy;
            transfer->options.ca_pem = state->ca_pem;
            transfer->on_complete = [state, rt](HttpResult result) {
                HttpCompletion completion;
                if (result.ok)
                {
                    completion.type = HttpCompletion::kind::response;
                    completion.status = result.status;
                    completion.reason = std::move(result.reason);
                    completion.body = std::move(result.body);
                    completion.url = state->url;
                    completion.headers = std::move(result.headers);
                    completion.http_version = std::move(result.http_version);
                }
                else
                {
                    completion.type = HttpCompletion::kind::error;
                    completion.error_code = std::move(result.error_code);
                    completion.error_message = std::move(result.error_message);
                }
                {
                    std::lock_guard<std::mutex> lock(state->completion_mutex);
                    state->completion = std::move(completion);
                }
                HttpResponseEvent event;
                event.target = make_event_target(*state);
                {
                    const HttpCompletion& stored = state->completion;
                    event.ok = stored.type == HttpCompletion::kind::response;
                    event.status = stored.status;
                    event.reason = stored.reason;
                    event.body = stored.body;
                    event.url = stored.url;
                    event.http_version = stored.http_version;
                    event.headers = stored.headers;
                    event.error_code = stored.error_code;
                    event.error_message = stored.error_message;
                }
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            };
            return state->http_client->submit(transfer);
        }

        int http_request_set_handler(lua_State* L, int HttpRequestState::* slot)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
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

        int http_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.http.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.resumed)
                {
                    return 0;
                }
                state->completion.resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            lua_call(L, 1, 0);
            return 0;
        }

        int http_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.http.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.resumed)
                {
                    return 0;
                }
                state->completion.resumed = true;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushnil(L);
            lua_pushvalue(L, 1);
            lua_call(L, 2, 0);
            return 0;
        }

        int http_request_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.http.request"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &http_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &http_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            HttpCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.type != HttpCompletion::kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.type == HttpCompletion::kind::response;
                    completion = state->completion;
                }
            }

            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    push_completion_response(L, completion);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_completion_error(L, completion);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int http_request_await(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
            bool completed = false;
            bool is_response = false;
            bool closed = false;
            HttpCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->completion_mutex);
                if (state->completion.type != HttpCompletion::kind::none)
                {
                    state->completion.resumed = true;
                    completed = true;
                    is_response = state->completion.type == HttpCompletion::kind::response;
                    completion = state->completion;
                }
                else if (state->closed.load())
                {
                    closed = true;
                }
            }

            if (closed)
            {
                lua_pushnil(L);
                push_error_table(L, "closed", "request is closed");
                return 2;
            }
            if (completed)
            {
                finish_http_request(L, state);
                if (is_response)
                {
                    push_completion_response(L, completion);
                    return 1;
                }
                lua_pushnil(L);
                push_completion_error(L, completion);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &http_request_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int http_request_close(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
            bool closed = finish_http_request(L, state);
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int http_request_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return http_request_set_handler(L, &HttpRequestState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return http_request_set_handler(L, &HttpRequestState::on_error_ref); };
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "cancel") == 0)
                {
                    fn = &http_request_close;
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &http_request_await;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpRequestState>*>(luaL_checkudata(L, 1, "selenite.http.request"))->state;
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

        struct HttpStreamState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;

            int callback_ref = LUA_NOREF;

            std::string method;
            std::string url;
            std::string body;
            std::vector<std::pair<std::string, std::string>> headers;
            long timeout_ms = k_default_timeout_ms;
            bool follow_redirects = false;
            bool safe_redirects = true;
            long max_redirects = 10;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;

            void stop_transport() override
            {
                if (http_client)
                {
                    http_client->cancel(id);
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, callback_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        bool finish_http_stream(lua_State* L, const std::shared_ptr<HttpStreamState>& state)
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

        void push_stream_update(
            lua_State* L, int status, const std::string& reason, const std::string& body, bool done,
            const std::vector<std::pair<std::string, std::string>>* headers, const std::string& url, const std::string& http_version)
        {
            lua_createtable(L, 0, 7);
            lua_pushinteger(L, static_cast<lua_Integer>(status));
            lua_setfield(L, -2, "status");
            push_string(L, reason);
            lua_setfield(L, -2, "reason");
            push_string(L, body);
            lua_setfield(L, -2, "body");
            lua_pushboolean(L, done ? 1 : 0);
            lua_setfield(L, -2, "done");
            push_string(L, url);
            lua_setfield(L, -2, "url");
            push_string(L, http_version);
            lua_setfield(L, -2, "http_version");
            if (headers != nullptr)
            {
                push_headers(L, *headers);
            }
            else
            {
                lua_createtable(L, 0, 0);
            }
            lua_setfield(L, -2, "headers");
        }

        bool invoke_stream_chunk(lua_State* L, const std::shared_ptr<HttpStreamState>& state, const std::string& chunk)
        {
            if (state->closed.load() || state->callback_ref == LUA_NOREF || state->callback_ref == LUA_REFNIL)
            {
                return false;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, state->callback_ref);
            push_stream_update(L, 100, std::string(), chunk, false, nullptr, state->url, std::string());
            bool cancel = false;
            if (lua_pcall(L, 1, 1, 0) != 0)
            {
                std::string message = lua_error_message(L, -1);
                lua_pop(L, 1);
                report_callback_error(L, "stream", message);
            }
            else if (lua_isboolean(L, -1) && lua_toboolean(L, -1) == 0)
            {
                cancel = true;
            }
            lua_settop(L, top);
            return cancel;
        }

        void invoke_stream_final(
            lua_State* L, const std::shared_ptr<HttpStreamState>& state, int status, const std::string& reason,
            const std::vector<std::pair<std::string, std::string>>& headers, const std::string& http_version)
        {
            if (!state->closed.load() && state->callback_ref != LUA_NOREF && state->callback_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, state->callback_ref);
                push_stream_update(L, status, reason, std::string(), true, &headers, state->url, http_version);
                pcall_callback(L, 1, 0, "stream");
                lua_settop(L, top);
            }
            finish_http_stream(L, state);
        }

        bool HttpStreamState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            auto* event = std::get_if<StreamChunkEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<HttpStreamState> stream = std::static_pointer_cast<HttpStreamState>(self);
            if (!event->done)
            {
                bool cancel = invoke_stream_chunk(L, stream, event->chunk);
                if (stream->closed.load())
                {
                    return true;
                }
                if (cancel)
                {
                    finish_http_stream(L, stream);
                }
                else if (stream->http_client)
                {
                    stream->http_client->resume(stream->id);
                }
                return true;
            }
            invoke_stream_final(L, stream, event->status, event->reason, event->headers, event->http_version);
            return true;
        }

        bool submit_http_stream(const std::shared_ptr<HttpStreamState>& state)
        {
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt || !state->http_client)
            {
                return false;
            }

            auto transfer = std::make_shared<HttpTransfer>();
            transfer->id = state->id;
            transfer->options.method = state->method;
            transfer->options.url = state->url;
            transfer->options.body = state->body;
            transfer->options.headers = state->headers;
            transfer->options.timeout_ms = state->timeout_ms;
            transfer->options.follow_redirects = state->follow_redirects;
            transfer->options.safe_redirects = state->safe_redirects;
            transfer->options.max_redirects = state->max_redirects;
            transfer->options.verify_tls = state->verify_tls;
            transfer->options.max_response_bytes = state->max_response_bytes;
            transfer->options.http_version = state->http_version;
            transfer->options.proxy = state->proxy;
            transfer->options.ca_pem = state->ca_pem;
            transfer->on_body = [state, rt](const char* data, std::size_t length) -> HttpBodyAction {
                if (state->closed.load())
                {
                    return HttpBodyAction::abort;
                }
                if (length == 0)
                {
                    return HttpBodyAction::proceed;
                }
                StreamChunkEvent event;
                event.target = make_event_target(*state);
                event.chunk.assign(data, length);
                bool posted = rt->post_event(make_stabilized_event(std::move(event)));
                if (!posted)
                {
                    return HttpBodyAction::abort;
                }
                return HttpBodyAction::pause;
            };
            transfer->on_complete = [state, rt](HttpResult result) {
                if (state->closed.load())
                {
                    return;
                }
                StreamChunkEvent event;
                event.target = make_event_target(*state);
                event.done = true;
                if (result.ok)
                {
                    event.status = result.status;
                    event.reason = std::move(result.reason);
                    event.headers = std::move(result.headers);
                    event.http_version = std::move(result.http_version);
                }
                else
                {
                    event.status = 0;
                    event.reason = result.error_message.empty() ? result.error_code : result.error_message;
                    event.http_version = std::move(result.http_version);
                }
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            return state->http_client->submit(transfer);
        }

        int http_stream_close(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpStreamState>*>(luaL_checkudata(L, 1, "selenite.http.stream"))->state;
            bool closed = finish_http_stream(L, state);
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int http_stream_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "close") == 0 || std::strcmp(key, "cancel") == 0)
                {
                    fn = &http_stream_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpStreamState>*>(luaL_checkudata(L, 1, "selenite.http.stream"))->state;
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
    } // namespace net_detail

    namespace net_detail
    {
        int http_request_gc(lua_State* L)
        {
            return state_gc<HttpRequestState>(L);
        }

        int http_stream_gc(lua_State* L)
        {
            return state_gc<HttpStreamState>(L);
        }

    } // namespace net_detail

    namespace net_detail
    {
        int make_http_request(
            lua_State* L, const std::string& method, const std::string& url, int callback_index, int options_index, const std::string* body_override)
        {
            UrlParts parts;
            if (!parse_url_parts(url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_unavailable");
                return 2;
            }
#endif

            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto state = std::make_shared<HttpRequestState>();
            state->gc_cleanup = false;
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->method = ascii_upper(method);
            state->url = url;
            if (body_override != nullptr)
            {
                state->body = *body_override;
            }

            if (callback_index > 0 && lua_isfunction(L, callback_index))
            {
                lua_pushvalue(L, callback_index);
                state->on_response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }

            if (options_index > 0 && lua_istable(L, options_index))
            {
                state->on_error_ref = take_handler(L, options_index, "on_error");
                read_nested_headers(L, options_index, state->headers);
                if (!has_header_named(state->headers, "cookie"))
                {
                    std::string cookie_header;
                    if (!read_cookie_table(L, options_index, cookie_header))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    if (!cookie_header.empty())
                    {
                        state->headers.emplace_back("Cookie", cookie_header);
                    }
                }
                if (body_override == nullptr)
                {
                    std::string body;
                    if (table_string(L, options_index, "body", body))
                    {
                        state->body = body;
                    }
                }
                state->timeout_ms = table_integer(L, options_index, "timeout_ms", k_default_timeout_ms);
                if (!read_redirect_options(L, options_index, state->follow_redirects, state->safe_redirects, state->max_redirects))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->verify_tls = table_bool(L, options_index, "verify_tls", true);
                state->max_response_bytes = table_integer(L, options_index, "max_response_bytes", k_default_response_bytes);
                if (state->max_response_bytes < 0)
                {
                    state->max_response_bytes = k_default_response_bytes;
                }
                std::string http_version;
                if (table_string(L, options_index, "http_version", http_version))
                {
                    if (!valid_http_version(http_version))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    state->http_version = http_version;
                }
                table_string(L, options_index, "proxy", state->proxy);
                table_string(L, options_index, "ca_pem", state->ca_pem);
            }

            if (!valid_http_method(state->method))
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            for (const auto& entry : state->headers)
            {
                if (!valid_http_header_name(entry.first) || !valid_http_header_value(entry.second))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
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
            if (!submit_http_request(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.http.request");
            return 1;
        }

        int make_http_stream(
            lua_State* L, const std::string& method, const std::string& url, int callback_index, int options_index, const std::string* body_override)
        {
            UrlParts parts;
            if (!parse_url_parts(url, parts) || (parts.scheme != "http" && parts.scheme != "https"))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
#if !SELENITE_ENABLE_TLS
            if (parts.scheme == "https")
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_unavailable");
                return 2;
            }
#endif

            std::shared_ptr<Runtime> rt = get_runtime(L);
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto state = std::make_shared<HttpStreamState>();
            state->gc_cleanup = false;
            state->id = rt->next_id.fetch_add(1);
            state->runtime = rt;
            state->method = ascii_upper(method);
            state->url = url;
            if (body_override != nullptr)
            {
                state->body = *body_override;
            }

            if (callback_index > 0 && lua_isfunction(L, callback_index))
            {
                lua_pushvalue(L, callback_index);
                state->callback_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            }

            if (options_index > 0 && lua_istable(L, options_index))
            {
                read_nested_headers(L, options_index, state->headers);
                if (!has_header_named(state->headers, "cookie"))
                {
                    std::string cookie_header;
                    if (!read_cookie_table(L, options_index, cookie_header))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    if (!cookie_header.empty())
                    {
                        state->headers.emplace_back("Cookie", cookie_header);
                    }
                }
                if (body_override == nullptr)
                {
                    std::string body;
                    if (table_string(L, options_index, "body", body))
                    {
                        state->body = body;
                    }
                }
                state->timeout_ms = table_integer(L, options_index, "timeout_ms", k_default_timeout_ms);
                if (!read_redirect_options(L, options_index, state->follow_redirects, state->safe_redirects, state->max_redirects))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                state->verify_tls = table_bool(L, options_index, "verify_tls", true);
                state->max_response_bytes = table_integer(L, options_index, "max_response_bytes", k_default_response_bytes);
                if (state->max_response_bytes < 0)
                {
                    state->max_response_bytes = k_default_response_bytes;
                }
                std::string http_version;
                if (table_string(L, options_index, "http_version", http_version))
                {
                    if (!valid_http_version(http_version))
                    {
                        state->release_refs(L);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    state->http_version = http_version;
                }
                table_string(L, options_index, "proxy", state->proxy);
                table_string(L, options_index, "ca_pem", state->ca_pem);
            }

            if (!valid_http_method(state->method))
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            for (const auto& entry : state->headers)
            {
                if (!valid_http_header_name(entry.first) || !valid_http_header_value(entry.second))
                {
                    state->release_refs(L);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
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
            if (!submit_http_stream(state))
            {
                rt->remove_aux_handle(state->id, L);
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }

            push_state_userdata(L, state, "selenite.http.stream");
            return 1;
        }
    } // namespace net_detail

    namespace net_detail
    {
        struct HttpCallArgs
        {
            int callback_index = 0;
            int options_index = 0;
            std::string method;
            std::string url;
            std::string body;
            bool has_body = false;
        };

        bool parse_http_args(lua_State* L, const char* forced_method, int first_arg, HttpCallArgs& out)
        {
            std::size_t url_len = 0;
            const char* url = luaL_checklstring(L, first_arg, &url_len);

            int next = first_arg + 1;
            if (lua_isfunction(L, next))
            {
                out.callback_index = next;
                if (lua_istable(L, next + 1))
                {
                    out.options_index = next + 1;
                }
            }
            else if (lua_istable(L, next))
            {
                out.options_index = next;
            }
            else if (!lua_isnoneornil(L, next))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return false;
            }

            out.method = forced_method != nullptr ? std::string(forced_method) : std::string("GET");
            if (out.options_index > 0)
            {
                if (forced_method == nullptr)
                {
                    table_string(L, out.options_index, "method", out.method);
                }
                out.has_body = table_string(L, out.options_index, "body", out.body);
            }

            std::string final_url(url, url_len);
            if (out.options_index > 0)
            {
                std::vector<std::pair<std::string, std::string>> parameters;
                read_parameters(L, out.options_index, parameters);
                final_url = apply_parameters(std::move(final_url), parameters);
            }
            out.url = std::move(final_url);
            return true;
        }
    } // namespace net_detail

    int http_submit(lua_State* L, const char* forced_method, int first_arg)
    {
        HttpCallArgs args;
        if (!parse_http_args(L, forced_method, first_arg, args))
        {
            return 2;
        }
        return make_http_request(L, args.method, args.url, args.callback_index, args.options_index, args.has_body ? &args.body : nullptr);
    }

    int http_stream(lua_State* L)
    {
        HttpCallArgs args;
        if (!parse_http_args(L, nullptr, 1, args))
        {
            return 2;
        }
        return make_http_stream(L, args.method, args.url, args.callback_index, args.options_index, args.has_body ? &args.body : nullptr);
    }

    int http_call(lua_State* L)
    {
        return http_submit(L, nullptr, 2);
    }

    int http_get(lua_State* L)
    {
        return http_submit(L, "GET", 1);
    }

    int http_post(lua_State* L)
    {
        return http_submit(L, "POST", 1);
    }

    int http_put(lua_State* L)
    {
        return http_submit(L, "PUT", 1);
    }

    int http_delete(lua_State* L)
    {
        return http_submit(L, "DELETE", 1);
    }

    int http_head(lua_State* L)
    {
        return http_submit(L, "HEAD", 1);
    }

    int http_options(lua_State* L)
    {
        return http_submit(L, "OPTIONS", 1);
    }

    int http_patch(lua_State* L)
    {
        return http_submit(L, "PATCH", 1);
    }

} // namespace selenite
