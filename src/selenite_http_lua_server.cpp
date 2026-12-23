#include "selenite_net_internal.hpp"
#include "selenite_pool_allocator.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        bool apply_http_server_config(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, int options_index, HttpOptionMode mode, std::string& error)
        {
            if (!state || !state->server || state->closed.load() || state->closing.load())
            {
                error = "closed";
                return false;
            }
            HttpServerTunablesPatch patch;
            const HttpServerTunables current = state->server->config();
            if (!parse_http_tunables(L, options_index, mode, current, patch, error))
            {
                return false;
            }
            if (!state->server->configure(patch, error))
            {
                if (error.empty())
                {
                    error = "closed";
                }
                return false;
            }
            state->tunables = state->server->config();
            state->compression_enabled.store(state->tunables.compression, std::memory_order_relaxed);
            return true;
        }

        void push_http_server_config_table(lua_State* L, const HttpServerTunables& tunables)
        {
            lua_createtable(L, 0, 24);
            auto set_integer = [](lua_State* state, const char* name, std::size_t value) {
                push_lua_unsigned(state, static_cast<unsigned long long>(value));
                lua_setfield(state, -2, name);
            };
            auto set_long = [](lua_State* state, const char* name, long value) {
                push_lua_integer(state, static_cast<long long>(value));
                lua_setfield(state, -2, name);
            };
            auto set_bool = [](lua_State* state, const char* name, bool value) {
                lua_pushboolean(state, value ? 1 : 0);
                lua_setfield(state, -2, name);
            };
            set_integer(L, "max_body_bytes", tunables.max_body_bytes);
            set_integer(L, "max_response_bytes", tunables.max_response_bytes);
            set_integer(L, "max_header_bytes", tunables.max_header_bytes);
            set_integer(L, "max_headers", tunables.max_headers);
            set_integer(L, "max_header_name_bytes", tunables.max_header_name_bytes);
            set_integer(L, "max_header_value_bytes", tunables.max_header_value_bytes);
            set_integer(L, "max_url_bytes", tunables.max_url_bytes);
            set_integer(L, "max_header_list_size", tunables.max_header_list_size);
            set_integer(L, "max_concurrent_streams", tunables.max_concurrent_streams);
            set_integer(L, "stream_buffer_bytes", tunables.stream_buffer_bytes);
            set_integer(L, "max_connections", tunables.max_connections);
            set_long(L, "header_timeout_ms", tunables.header_timeout_ms);
            set_long(L, "body_timeout_ms", tunables.body_timeout_ms);
            set_long(L, "idle_timeout_ms", tunables.idle_timeout_ms);
            set_long(L, "keep_alive_timeout_ms", tunables.keep_alive_timeout_ms);
            set_long(L, "handler_timeout_ms", tunables.handler_timeout_ms);
            set_long(L, "write_timeout_ms", tunables.write_timeout_ms);
            set_long(L, "shutdown_timeout_ms", tunables.shutdown_timeout_ms);
            set_bool(L, "compression", tunables.compression);
            set_integer(L, "compression_min_bytes", tunables.compression_min_bytes);
            set_bool(L, "expose_errors", tunables.expose_errors);
            set_integer(L, "send_queue_capacity", tunables.send_queue_capacity);
        }

    } // namespace net_detail

    namespace net_detail
    {
        void release_ws_route_entry(lua_State* L, WsRouteEntry& entry)
        {
            unref_ref(L, entry.on_handshake_ref);
            unref_ref(L, entry.on_open_ref);
            unref_ref(L, entry.on_message_ref);
            unref_ref(L, entry.on_close_ref);
            unref_ref(L, entry.on_error_ref);
            entry = WsRouteEntry{};
        }

        int http_server_configure(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            if (state->closed.load() || state->closing.load() || !state->server)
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
            std::string error;
            if (!apply_http_server_config(L, state, 2, HttpOptionMode::Configure, error))
            {
                lua_pushnil(L);
                push_string(L, error);
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_server_config(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            push_http_server_config_table(L, state->tunables);
            return 1;
        }

        int http_server_close(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->stop_transport();
            if (auto rt = state->runtime.lock())
            {
                if (state->children)
                {
                    state->children->close_all(L, rt);
                }
                rt->remove_aux_handle(state->id, L);
            }
            state->release_refs(L);
            lua_pushboolean(L, 1);
            return 1;
        }

        int http_server_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "use") == 0)
                {
                    fn = &http_server_use;
                }
                else if (std::strcmp(key, "route") == 0)
                {
                    fn = &http_server_route;
                }
                else if (std::strcmp(key, "group") == 0)
                {
                    fn = &http_server_group;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "GET"); };
                }
                else if (std::strcmp(key, "post") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "POST"); };
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "PUT"); };
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "DELETE"); };
                }
                else if (std::strcmp(key, "patch") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "PATCH"); };
                }
                else if (std::strcmp(key, "head") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "HEAD"); };
                }
                else if (std::strcmp(key, "options") == 0)
                {
                    fn = [](lua_State* L) { return http_server_add_route(L, "OPTIONS"); };
                }
                else if (std::strcmp(key, "ws") == 0)
                {
                    fn = [](lua_State* L) -> int {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        std::size_t path_len = 0;
                        const char* path = luaL_checklstring(L, 2, &path_len);
                        std::string route_path(path != nullptr ? path : "", path_len);
                        if (lua_is_removal_sentinel(L, 3))
                        {
                            std::vector<WsRouteEntry> removed;
                            {
                                std::lock_guard<std::mutex> lock(state->ws_routes_mutex);
                                for (auto it = state->ws_routes.begin(); it != state->ws_routes.end();)
                                {
                                    if (it->path == route_path)
                                    {
                                        removed.push_back(std::move(*it));
                                        it = state->ws_routes.erase(it);
                                    }
                                    else
                                    {
                                        ++it;
                                    }
                                }
                            }
                            for (auto& old : removed)
                            {
                                release_ws_route_entry(L, old);
                            }
                            lua_pushvalue(L, 1);
                            return 1;
                        }
                        WsRouteEntry entry;
                        entry.path = route_path;
                        entry.specificity = route_specificity(entry.path);
                        if (lua_istable(L, 3))
                        {
                            entry.on_handshake_ref = take_handler(L, 3, "on_handshake");
                            entry.on_open_ref = take_handler(L, 3, "on_open");
                            entry.on_message_ref = take_handler(L, 3, "on_message");
                            entry.on_close_ref = take_handler(L, 3, "on_close");
                            entry.on_error_ref = take_handler(L, 3, "on_error");
                            long handshake_ms = table_integer(L, 3, "handshake_timeout_ms", k_default_ws_handshake_ms);
                            if (handshake_ms > 0)
                            {
                                entry.handshake_timeout_ms = handshake_ms;
                            }
                            entry.compression = table_bool(L, 3, "compression", false);
                            long compression_min = table_integer(L, 3, "compression_min_bytes", k_default_compression_min_bytes);
                            if (compression_min < 0)
                            {
                                compression_min = k_default_compression_min_bytes;
                            }
                            entry.compression_min_bytes = compression_min;
                            read_string_list(L, 3, "subprotocols", entry.subprotocols);
                        }
                        std::vector<WsRouteEntry> replaced;
                        {
                            std::lock_guard<std::mutex> lock(state->ws_routes_mutex);
                            for (auto it = state->ws_routes.begin(); it != state->ws_routes.end();)
                            {
                                if (it->path == entry.path)
                                {
                                    replaced.push_back(std::move(*it));
                                    it = state->ws_routes.erase(it);
                                }
                                else
                                {
                                    ++it;
                                }
                            }
                            state->ws_routes.push_back(std::move(entry));
                        }
                        for (auto& old : replaced)
                        {
                            release_ws_route_entry(L, old);
                        }
                        lua_pushvalue(L, 1);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "connections") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        push_ws_connections_table(L, state->children);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "configure") == 0)
                {
                    fn = &http_server_configure;
                }
                else if (std::strcmp(key, "config") == 0)
                {
                    fn = &http_server_config;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &http_server_close;
                }
                else if (std::strcmp(key, "port") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->bound_port));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "io_workers") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        const std::size_t count = state->server ? state->server->io_workers() : state->io_workers;
                        push_lua_unsigned(L, static_cast<unsigned long long>(count));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "host") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
                        push_string(L, state->host);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_running") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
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

        void dispatch_http_request_owner(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::shared_ptr<HttpExchange>& exchange,
            const std::shared_ptr<HttpRequestData>& data);

        void enqueue_http_request(const std::weak_ptr<HttpServerState>& weak_state, const std::shared_ptr<HttpExchange>& exchange)
        {
            auto state = weak_state.lock();
            if (!state || state->closed.load() || state->closing.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }
            auto rt = state->runtime.lock();
            if (!rt)
            {
                exchange->send(503, {}, "no runtime");
                return;
            }
            HttpRequestEvent event;
            event.target = make_event_target(*state);
            event.exchange = exchange;
            event.data = std::allocate_shared<HttpRequestData>(PoolAllocator<HttpRequestData>());
            HttpRequest* movable = exchange->mutable_request_for_handler();
            if (movable != nullptr && !state->compression_enabled.load(std::memory_order_relaxed) && !movable->upgrade && !movable->extended_connect)
            {
                fill_http_request_data_move(*movable, *event.data);
            }
            else
            {
                fill_http_request_data(exchange->request(), *event.data);
            }
            if (!rt->post_event(make_stabilized_event(std::move(event))))
            {
                exchange->send(503, {}, "runtime queue full");
            }
        }

        bool HttpServerState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<HttpRequestEvent>(&payload);
            if (!event || !event->exchange)
            {
                return false;
            }
            std::shared_ptr<HttpRequestData> data = event->data;
            if (!data)
            {
                data = std::allocate_shared<HttpRequestData>(PoolAllocator<HttpRequestData>());
                fill_http_request_data(event->exchange->request(), *data);
            }
            dispatch_http_request_owner(L, std::static_pointer_cast<HttpServerState>(self), event->exchange, data);
            return true;
        }

        void dispatch_http_request_owner(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::shared_ptr<HttpExchange>& exchange,
            const std::shared_ptr<HttpRequestData>& data)
        {
            if (state->closed.load() || state->closing.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                exchange->send(503, {}, "no runtime");
                return;
            }
            if (exchange->is_closed())
            {
                return;
            }
            const HttpRequest& request = exchange->request();
            bool is_ws_upgrade = request.extended_connect || (request.upgrade && ws_header_has_token(request.header("connection"), "upgrade"));
            if (is_ws_upgrade)
            {
                WsRouteEntry matched_route;
                bool matched = false;
                {
                    std::lock_guard<std::mutex> lock(state->ws_routes_mutex);
                    for (const auto& entry : state->ws_routes)
                    {
                        PathParamMatch match = match_route_path(entry.path, data->path);
                        if (match.matched && (!matched || route_more_specific(entry.specificity, matched_route.specificity)))
                        {
                            matched_route = entry;
                            data->path_params = std::move(match.params);
                            matched = true;
                        }
                    }
                }
                if (matched)
                {
                    WsHandlerRefs refs;
                    refs.on_open_ref = matched_route.on_open_ref;
                    refs.on_message_ref = matched_route.on_message_ref;
                    refs.on_close_ref = matched_route.on_close_ref;
                    refs.on_error_ref = matched_route.on_error_ref;
                    if (matched_route.on_handshake_ref != LUA_NOREF && matched_route.on_handshake_ref != LUA_REFNIL)
                    {
                        auto flow = std::make_shared<HandshakeFlow>();
                        flow->rt = rt;
                        flow->exchange = exchange;
                        flow->request = *data;
                        flow->handlers = refs;
                        flow->children = state->children;
                        flow->send_queue_capacity = state->tunables.send_queue_capacity;
                        flow->max_message = state->tunables.max_body_bytes;
                        flow->compression = matched_route.compression;
                        flow->compression_min_bytes = matched_route.compression_min_bytes;
                        flow->supported_subprotocols = matched_route.subprotocols;
                        if (!rt->add_event_target(flow))
                        {
                            exchange->send(503, {}, "server closed");
                            return;
                        }
                        std::weak_ptr<HandshakeFlow> weak_flow = flow;
                        exchange->set_close_callback([weak_flow]() {
                            if (auto locked = weak_flow.lock())
                            {
                                locked->cancel_from_transport();
                            }
                        });
                        exchange->set_timeout_callback([weak_flow]() {
                            if (auto locked = weak_flow.lock())
                            {
                                locked->cancel_from_transport();
                            }
                        });
                        long timeout_ms = matched_route.handshake_timeout_ms > 0 ? matched_route.handshake_timeout_ms : k_default_ws_handshake_ms;
                        if (timeout_ms > 0)
                        {
                            auto timer = std::make_shared<asio::steady_timer>(rt->io);
                            timer->expires_after(std::chrono::milliseconds(timeout_ms));
                            std::weak_ptr<Runtime> weak_rt = rt;
                            std::weak_ptr<HandshakeFlow> weak_timer_flow = flow;
                            timer->async_wait([weak_timer_flow, weak_rt](const asio::error_code& ec) {
                                auto active_flow = weak_timer_flow.lock();
                                if (ec || !active_flow || active_flow->closed.load())
                                {
                                    return;
                                }
                                auto locked_rt = weak_rt.lock();
                                if (locked_rt && !locked_rt->closed.load())
                                {
                                    WsHandshakeTimeoutEvent event;
                                    event.target = make_event_target(*active_flow);
                                    locked_rt->post_event(make_stabilized_event(std::move(event)));
                                }
                            });
                            flow->timer = timer;
                        }
                        int top = lua_gettop(L);
                        lua_rawgeti(L, LUA_REGISTRYINDEX, matched_route.on_handshake_ref);
                        if (!lua_isfunction(L, -1))
                        {
                            lua_settop(L, top);
                            flow->reject(500, "handshake handler missing");
                            return;
                        }
                        push_ws_handshake_userdata(L, flow);
                        if (lua_pcall(L, 1, 1, 0) != 0)
                        {
                            std::string message = lua_error_message(L, -1);
                            lua_pop(L, 1);
                            report_callback_error(L, "ws handshake", message);
                            lua_settop(L, top);
                            if (!flow->is_settled())
                            {
                                flow->reject(500, "handshake error");
                            }
                            return;
                        }
                        if (!flow->is_settled() && lua_isboolean(L, -1))
                        {
                            if (lua_toboolean(L, -1) != 0)
                            {
                                flow->accept(L);
                            }
                            else
                            {
                                flow->reject(401, "unauthorized");
                            }
                        }
                        lua_settop(L, top);
                        return;
                    }
                    ws_accept_and_upgrade(
                        L, rt, exchange, refs, state->tunables.send_queue_capacity, state->tunables.max_body_bytes, matched_route.compression,
                        matched_route.compression_min_bytes, matched_route.subprotocols, state->children);
                    return;
                }
            }

            auto response = std::allocate_shared<HttpResponse>(PoolAllocator<HttpResponse>());
            response->exchange = exchange;
            response->expose_errors = state->tunables.expose_errors;
            response->max_response_bytes = state->tunables.max_response_bytes;
            response->server_state = state;
            response->request_method = data->method;

            auto chain = std::allocate_shared<HttpChainState>(PoolAllocator<HttpChainState>());
            chain->server = state;
            chain->rt = rt;
            chain->exchange = exchange;
            chain->data = data;
            chain->response = response;
            response->chain = chain;
            if (rt->closed.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }

            int top = lua_gettop(L);
            push_http_request_table_lazy(L, data, static_cast<long>(state->tunables.max_body_bytes));
            chain->req_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            push_http_response_userdata(L, response);
            chain->res_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_settop(L, top);

            for (const auto& entry : state->middlewares)
            {
                if (path_matches_prefix(data->path, entry.prefix))
                {
                    int copied = copy_lua_handler(L, entry.ref);
                    if (copied != LUA_NOREF)
                    {
                        chain->server_stages.push_back(copied);
                    }
                }
            }

            std::weak_ptr<HttpChainState> weak_chain = chain;
            auto cancel_chain_callback = [weak_chain]() {
                auto active_chain = weak_chain.lock();
                if (!active_chain || active_chain->closed.load())
                {
                    return;
                }
                auto locked_rt = active_chain->rt;
                if (locked_rt && !locked_rt->closed.load())
                {
                    locked_rt->post_completion([weak_chain](lua_State* L) {
                        if (auto locked_chain = weak_chain.lock())
                        {
                            if (!locked_chain->closed.load())
                            {
                                cancel_http_chain(L, locked_chain);
                            }
                        }
                    });
                }
            };
            exchange->set_close_and_timeout_callback(cancel_chain_callback);
            if (exchange->is_closed())
            {
                cancel_http_chain(L, chain);
                return;
            }
            if (chain->server_stages.empty())
            {
                http_chain_dispatch_route(L, chain);
            }
            else
            {
                http_chain_run_normal_stage(L, chain, 0, false);
            }
        }

    } // namespace net_detail

    namespace net_detail
    {
        int http_server_gc(lua_State* L)
        {
            return state_gc<HttpServerState>(L);
        }

    } // namespace net_detail

    int http_serve(lua_State* L)
    {
        std::string host;
        int port = 0;
        int options_index = 0;
        if (lua_type(L, 1) == LUA_TSTRING)
        {
            std::size_t len = 0;
            const char* value = lua_tolstring(L, 1, &len);
            host.assign(value, len);
            port = check_lua_int32(L, 2);
            options_index = 3;
        }
        else if (lua_type(L, 1) == LUA_TNUMBER)
        {
            port = check_lua_int32(L, 1);
            options_index = 2;
        }
        else if (lua_istable(L, 1))
        {
            options_index = 1;
            table_string(L, 1, "host", host);
            port = static_cast<int>(table_integer(L, 1, "port", 0));
        }
        else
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

        if (host.empty())
        {
            host = k_loopback_host;
        }

        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("http", host, static_cast<uint16_t>(port));
            std::shared_ptr<AuxHandle> existing;
            if (rt->push_existing_aux_endpoint(L, endpoint, &existing))
            {
                if (auto http_state = std::dynamic_pointer_cast<HttpServerState>(existing))
                {
                    if (lua_istable(L, options_index))
                    {
                        std::string error;
                        if (!apply_http_server_config(L, http_state, options_index, HttpOptionMode::RepeatedServe, error))
                        {
                            lua_pop(L, 1);
                            lua_pushnil(L);
                            push_string(L, error);
                            return 2;
                        }
                    }
                }
                return 1;
            }
        }

        HttpServerTunablesPatch server_tunables_patch;
        if (lua_istable(L, options_index))
        {
            std::string error;
            if (!parse_http_tunables(L, options_index, HttpOptionMode::InitialServe, HttpServerTunables(), server_tunables_patch, error))
            {
                lua_pushnil(L);
                push_string(L, error);
                return 2;
            }
        }

        auto state = std::make_shared<HttpServerState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = host;
        std::string io_workers;
        if (!read_io_workers_option(L, options_index, io_workers))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (options_index > 0)
        {
            state->on_request_ref = take_handler(L, options_index, "on_request");
            state->on_error_ref = take_handler(L, options_index, "on_error");
        }

        bool tls = table_bool(L, options_index, "tls", false);
        std::string cert_pem;
        std::string key_pem;
        table_string(L, options_index, "cert_pem", cert_pem);
        table_string(L, options_index, "key_pem", key_pem);
        if (!cert_pem.empty() || !key_pem.empty())
        {
            tls = true;
        }
#if !SELENITE_ENABLE_TLS
        if (tls)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "tls_unavailable");
            return 2;
        }
#else
        if (tls && (cert_pem.empty() || key_pem.empty()))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
#endif

        state->children = std::make_shared<WsChildList>();
        HttpServerOptions server_options;
        server_tunables_patch.apply(server_options);
        long backlog = table_integer(L, options_index, "backlog", 1024);
        if (backlog > 0)
        {
            server_options.backlog = static_cast<int>(backlog);
        }
        server_options.has_tls = tls;
        server_options.cert_pem = cert_pem;
        server_options.key_pem = key_pem;
#if SELENITE_ENABLE_HTTP2
        constexpr bool default_http2 = true;
#else
        constexpr bool default_http2 = false;
#endif
        bool http2_value = default_http2;
        bool http2_present = false;
        if (lua_istable(L, options_index))
        {
            lua_getfield(L, options_index, "http2");
            if (!lua_isnil(L, -1))
            {
                http2_present = true;
                if (lua_type(L, -1) == LUA_TBOOLEAN)
                {
                    http2_value = lua_toboolean(L, -1) != 0;
                }
            }
            lua_pop(L, 1);
        }
#if !SELENITE_ENABLE_HTTP2
        if (http2_present && http2_value)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "http2_unavailable");
            return 2;
        }
#endif
        server_options.http2 = http2_value;
        bool http3_value = table_bool(L, options_index, "http3", false);
        if (http3_value)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "http3_unavailable");
            return 2;
        }
        server_options.http3 = http3_value;
        server_options.alt_svc = table_bool(L, options_index, "alt_svc", true);
        server_options.io_workers = io_workers;
        state->tunables = static_cast<const HttpServerTunables&>(server_options);
        state->compression_enabled.store(state->tunables.compression, std::memory_order_relaxed);
        if ((io_workers == "0" || (io_workers == "auto" && resolve_auto_io_workers(rt->io_pool.cpu_budget()) == 0)) && !rt->io_pool.inline_mode())
        {
            std::string inline_error;
            if (!rt->configure_io_threads(0, &inline_error))
            {
                state->release_refs(L);
                lua_pushnil(L);
                lua_pushstring(L, "io_workers_unavailable");
                return 2;
            }
        }

        std::weak_ptr<HttpServerState> weak_state = state;
        auto server = std::make_shared<HttpServer>(
            rt->io_pool, server_options, [weak_state](std::shared_ptr<HttpExchange> exchange) { enqueue_http_request(weak_state, exchange); });
        state->server = server;
        std::string error_code;
        if (!server->start(host, static_cast<uint16_t>(port), error_code))
        {
            state->server.reset();
            state->release_refs(L);
            lua_pushnil(L);
            push_string(L, error_code.empty() ? "bind_error" : error_code);
            return 2;
        }
        state->bound_port = static_cast<int>(server->port());
        state->io_workers = server->io_workers();
        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.http.server");
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_aux_endpoint(endpoint, state, luaL_ref(L, LUA_REGISTRYINDEX));
        }
        return 1;
    }

} // namespace selenite
