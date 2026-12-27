#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        struct WsServerState : AuxHandle
        {
            std::shared_ptr<HttpServer> server;
            std::atomic<bool> closing{ false };
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int bound_port = 0;
            std::size_t io_workers = 1;
            std::string host;
            std::string subprotocols;
            long max_body_bytes = k_default_body_bytes;
            std::size_t send_queue_capacity = k_default_ws_send_queue;
            bool compression = false;
            long compression_min_bytes = k_default_compression_min_bytes;
            std::shared_ptr<WsChildList> children;

            void stop_transport() override
            {
                closing.store(true);
                if (children)
                {
                    children->close_transports();
                }
                if (server)
                {
                    server->stop();
                    server.reset();
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, on_open_ref);
                unref_ref(L, on_message_ref);
                unref_ref(L, on_close_ref);
                unref_ref(L, on_error_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

    } // namespace net_detail

    namespace net_detail
    {
        void WsChildList::add(const std::shared_ptr<WsSocketState>& socket)
        {
            std::lock_guard<std::mutex> lock(mutex);
            items.erase(
                std::remove_if(items.begin(), items.end(), [](const std::weak_ptr<WsSocketState>& item) { return item.expired(); }), items.end());
            items.push_back(socket);
        }

        std::vector<std::shared_ptr<WsSocketState>> WsChildList::connections()
        {
            std::vector<std::shared_ptr<WsSocketState>> live;
            std::lock_guard<std::mutex> lock(mutex);
            items.erase(
                std::remove_if(items.begin(), items.end(), [](const std::weak_ptr<WsSocketState>& item) { return item.expired(); }), items.end());
            for (const auto& item : items)
            {
                if (auto socket = item.lock())
                {
                    if (!socket->closed.load() && socket->self_ref != LUA_NOREF)
                    {
                        live.push_back(std::move(socket));
                    }
                }
            }
            return live;
        }

        void push_ws_connections_table(lua_State* L, const std::shared_ptr<WsChildList>& children)
        {
            std::vector<std::shared_ptr<WsSocketState>> live;
            if (children)
            {
                live = children->connections();
            }
            lua_createtable(L, static_cast<int>(live.size()), 0);
            int index = 1;
            for (const auto& socket : live)
            {
                if (!socket || socket->closed.load() || socket->self_ref == LUA_NOREF)
                {
                    continue;
                }
                int top = lua_gettop(L);
                if (push_self_reference(L, socket->self_ref))
                {
                    lua_rawseti(L, -2, index);
                    ++index;
                }
                else
                {
                    lua_settop(L, top);
                }
            }
        }

        void WsChildList::close_transports()
        {
            std::vector<std::shared_ptr<WsSocketState>> live;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& item : items)
                {
                    if (auto socket = item.lock())
                    {
                        live.push_back(std::move(socket));
                    }
                }
            }
            for (auto& socket : live)
            {
                socket->closed.store(true);
                socket->stop_transport();
                if (auto rt = socket->runtime.lock())
                {
                    rt->remove_aux_handle(socket->id);
                }
            }
        }

        void WsChildList::close_all(lua_State* L, const std::shared_ptr<Runtime>& rt)
        {
            std::vector<std::shared_ptr<WsSocketState>> live;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (auto& item : items)
                {
                    if (auto socket = item.lock())
                    {
                        live.push_back(std::move(socket));
                    }
                }
                items.clear();
            }
            for (auto& socket : live)
            {
                socket->closed.store(true);
                socket->stop_transport();
                socket->release_refs(L);
                if (rt)
                {
                    rt->remove_aux_handle(socket->id, L);
                }
            }
        }

    } // namespace net_detail

    namespace net_detail
    {
        bool WsSocketState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<WsSocketState> socket = std::static_pointer_cast<WsSocketState>(self);
            if (std::holds_alternative<WebSocketOpenEvent>(payload))
            {
                socket->link_status.store(k_ws_link_connected);
                if (socket->is_server && socket->self_ref == LUA_NOREF)
                {
                    push_state_userdata(L, socket, "selenite.ws.socket", false);
                }
                invoke_aux_self(L, socket, socket->on_open_ref, nullptr);
                return true;
            }
            if (auto* message = std::get_if<WebSocketMessageEvent>(&payload))
            {
                invoke_aux_self(L, socket, socket->on_message_ref, [&](lua_State* L) {
                    push_string(L, message->payload);
                    lua_pushboolean(L, message->binary ? 1 : 0);
                    return 2;
                });
                return true;
            }
            if (auto* error = std::get_if<WebSocketErrorEvent>(&payload))
            {
                invoke_aux_self(L, socket, socket->on_error_ref, [&](lua_State* L) {
                    push_error_table(L, error->code.c_str(), error->message);
                    return 1;
                });
                return true;
            }
            if (std::holds_alternative<WebSocketDisconnectEvent>(payload))
            {
                if (!socket->is_server)
                {
                    socket->link_status.store(k_ws_link_connecting);
                }
                {
                    std::lock_guard<std::mutex> lock(socket->mutex);
                    if (socket->connection && !socket->connection->is_open())
                    {
                        socket->connection.reset();
                    }
                }
                invoke_aux_self(L, socket, socket->on_disconnect_ref, nullptr);
                return true;
            }
            if (std::holds_alternative<WebSocketReconnectEvent>(payload))
            {
                if (!socket->is_server)
                {
                    socket->link_status.store(k_ws_link_connected);
                }
                invoke_aux_self(L, socket, socket->on_reconnect_ref, nullptr);
                return true;
            }
            if (std::holds_alternative<WebSocketCloseEvent>(payload))
            {
                {
                    std::lock_guard<std::mutex> lock(socket->mutex);
                    socket->connection.reset();
                    if (!socket->is_server)
                    {
                        socket->connector.reset();
                    }
                }
                invoke_aux_self(L, socket, socket->on_close_ref, nullptr);
                if (socket->is_server)
                {
                    socket->link_status.store(k_ws_link_closed);
                    socket->closed.store(true);
                    socket->release_refs(L);
                    if (auto locked = socket->runtime.lock())
                    {
                        locked->remove_aux_handle(socket->id, L);
                    }
                }
                else
                {
                    socket->link_status.store(k_ws_link_disconnected);
                }
                return true;
            }
            return false;
        }

        bool ws_socket_generation_current(const std::shared_ptr<WsSocketState>& socket, std::uint64_t generation)
        {
            return socket->is_server || socket->connect_generation.load(std::memory_order_relaxed) == generation;
        }

        WsCallbacks make_ws_callbacks(const std::shared_ptr<WsSocketState>& socket, std::uint64_t generation = 0)
        {
            WsCallbacks callbacks;
            std::weak_ptr<WsSocketState> weak_socket = socket;
            callbacks.on_open = [weak_socket, generation]() {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load() || !ws_socket_generation_current(socket, generation))
                {
                    return;
                }
                WebSocketOpenEvent event;
                event.target = make_event_target(*socket);
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_message = [weak_socket, generation](std::string payload, bool binary) {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load() || !ws_socket_generation_current(socket, generation))
                {
                    return;
                }
                WebSocketMessageEvent event;
                event.target = make_event_target(*socket);
                event.payload = std::move(payload);
                event.binary = binary;
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_error = [weak_socket, generation](const std::string& code, const std::string& message) {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load() || !ws_socket_generation_current(socket, generation))
                {
                    return;
                }
                WebSocketErrorEvent event;
                event.target = make_event_target(*socket);
                event.code = code;
                event.message = message;
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_close = [weak_socket, generation]() {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load() || !ws_socket_generation_current(socket, generation))
                {
                    return;
                }
                WebSocketCloseEvent event;
                event.target = make_event_target(*socket);
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_disconnect = [weak_socket, generation]() {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load() || !ws_socket_generation_current(socket, generation))
                {
                    return;
                }
                WebSocketDisconnectEvent event;
                event.target = make_event_target(*socket);
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            callbacks.on_reconnect = [weak_socket, generation]() {
                auto socket = weak_socket.lock();
                if (!socket)
                {
                    return;
                }
                auto rt = socket->runtime.lock();
                if (!rt || socket->closed.load() || !ws_socket_generation_current(socket, generation))
                {
                    return;
                }
                WebSocketReconnectEvent event;
                event.target = make_event_target(*socket);
                rt->post_event(make_stabilized_event(std::move(event)));
            };
            return callbacks;
        }

        bool ws_start_client_connect(const std::shared_ptr<WsSocketState>& state, const std::shared_ptr<Runtime>& rt)
        {
            const std::uint64_t generation = state->connect_generation.load(std::memory_order_relaxed);
            WsClientOptions options = state->client_options;
            options.callbacks = make_ws_callbacks(state, generation);
            RuntimeIoBinding ws_binding = rt->io_pool.choose_binding();
            auto client = std::make_shared<WsClient>(
                std::move(ws_binding), std::move(options)
#if SELENITE_ENABLE_TLS
                                           ,
                rt->tls_context_cache
#endif
            );
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->connector = client;
            }
            std::weak_ptr<WsSocketState> weak_state = state;
            std::weak_ptr<Runtime> weak_rt = rt;
            try
            {
                client->connect(
                    [weak_state, generation](std::shared_ptr<WsConnection> connection) {
                        if (auto locked = weak_state.lock())
                        {
                            if (locked->closed.load() || locked->connect_generation.load(std::memory_order_relaxed) != generation)
                            {
                                connection->close();
                                return;
                            }
                            std::lock_guard<std::mutex> lock(locked->mutex);
                            locked->connection = std::move(connection);
                        }
                    },
                    [weak_state, weak_rt, generation](const std::string& code, const std::string& message) {
                        if (auto locked = weak_state.lock())
                        {
                            if (locked->closed.load() || locked->connect_generation.load(std::memory_order_relaxed) != generation)
                            {
                                return;
                            }
                            if (!locked->is_server)
                            {
                                locked->link_status.store(k_ws_link_disconnected);
                            }
                            if (auto runtime = weak_rt.lock())
                            {
                                if (!runtime->closed.load())
                                {
                                    WebSocketErrorEvent event;
                                    event.target = make_event_target(*locked);
                                    event.code = code;
                                    event.message = message;
                                    runtime->post_event(make_stabilized_event(std::move(event)));
                                }
                            }
                        }
                    });
            }
            catch (const std::exception&)
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->connector == client)
                {
                    state->connector.reset();
                }
                return false;
            }
            return true;
        }

        std::shared_ptr<WsSocketState> make_server_ws_socket(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const WsHandlerRefs& refs, std::size_t send_queue_capacity, std::size_t max_message,
            const std::string& protocol, const WsCompressionConfig& compression_config, long compression_min_bytes,
            const std::shared_ptr<WsChildList>& children)
        {
            auto socket = std::make_shared<WsSocketState>();
            socket->id = rt->next_id.fetch_add(1);
            socket->runtime = rt;
            socket->is_server = true;
            socket->outbound_capacity = send_queue_capacity;
            socket->max_message = max_message;
            socket->protocol = protocol;
            socket->compression_config = compression_config;
            socket->compression_min_bytes = compression_min_bytes > 0 ? static_cast<std::size_t>(compression_min_bytes) : 0;
            socket->compression_extension = compression_config.active ? "permessage-deflate" : std::string();
            socket->on_open_ref = copy_lua_handler(L, refs.on_open_ref);
            socket->on_message_ref = copy_lua_handler(L, refs.on_message_ref);
            socket->on_close_ref = copy_lua_handler(L, refs.on_close_ref);
            socket->on_error_ref = copy_lua_handler(L, refs.on_error_ref);
            rt->add_aux_handle(socket);
            if (children)
            {
                children->add(socket);
            }
            return socket;
        }

        void start_server_ws_connection(
            const std::shared_ptr<Runtime>& rt, const std::shared_ptr<WsSocketState>& socket, const std::shared_ptr<WsTransport>& stream,
            const std::string& protocol, std::string initial_data)
        {
            WsCallbacks callbacks = make_ws_callbacks(socket);
            WsConnectionOptions options;
            options.max_message = socket->max_message;
            options.send_queue_capacity = socket->outbound_capacity;
            options.compression = socket->compression_config;
            options.compression_min_bytes = socket->compression_min_bytes;
            auto connection = std::make_shared<WsConnection>(stream, false, std::move(options), std::move(callbacks));
            {
                std::lock_guard<std::mutex> lock(socket->mutex);
                socket->protocol = protocol;
                socket->connection = connection;
            }
            connection->start(protocol, std::move(initial_data));
        }

        bool validate_ws_upgrade_request(const HttpRequest& request, int& reject_status, std::string& reject_body)
        {
            if (request.method != "GET")
            {
                reject_status = 405;
                reject_body = "method not allowed";
                return false;
            }
            if (request.http_version != "1.1")
            {
                reject_status = 400;
                reject_body = "websocket requires http/1.1";
                return false;
            }
            if (!ws_header_has_token(request.header("connection"), "upgrade"))
            {
                reject_status = 400;
                reject_body = "missing connection upgrade";
                return false;
            }
            auto upgrade_tokens = split_header_list(request.header("upgrade"));
            bool valid_upgrade = false;
            for (const auto& token : upgrade_tokens)
            {
                if (ascii_lower(trim_ows(token)) == "websocket")
                {
                    valid_upgrade = true;
                    break;
                }
            }
            if (!valid_upgrade || upgrade_tokens.size() != 1)
            {
                reject_status = 400;
                reject_body = "invalid upgrade header";
                return false;
            }
            std::size_t version_count = 0;
            std::size_t key_count = 0;
            for (const auto& entry : request.headers)
            {
                if (ascii_lower(entry.first) == "sec-websocket-version")
                {
                    ++version_count;
                }
                else if (ascii_lower(entry.first) == "sec-websocket-key")
                {
                    ++key_count;
                }
            }
            if (version_count != 1)
            {
                reject_status = 426;
                reject_body = "invalid websocket version header count";
                return false;
            }
            if (key_count != 1)
            {
                reject_status = 400;
                reject_body = "invalid websocket key header count";
                return false;
            }
            std::string version = trim_ows(request.header("sec-websocket-version"));
            if (version != "13")
            {
                reject_status = 426;
                reject_body = "unsupported websocket version";
                return false;
            }
            std::string key = trim_ows(request.header("sec-websocket-key"));
            if (key.empty() || key.size() != 24 || key.back() != '=')
            {
                reject_status = 400;
                reject_body = "invalid websocket key";
                return false;
            }
            return true;
        }

        bool validate_ws_extended_connect_request(const HttpRequest& request, int& reject_status, std::string& reject_body)
        {
            if (request.method != "CONNECT" || request.protocol != "websocket" || request.http_version != "2")
            {
                reject_status = 400;
                reject_body = "invalid websocket extended connect";
                return false;
            }
            if (!request.secure)
            {
                reject_status = 400;
                reject_body = "websocket extended connect requires tls";
                return false;
            }
            return true;
        }

        bool upgrade_exchange_to_ws(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<HttpExchange>& exchange,
            const std::shared_ptr<WsSocketState>& socket, const std::string& protocol, const std::string& extension_response)
        {
            HttpHeaderList headers;
            if (!exchange->request().extended_connect)
            {
                std::string accept = ws_accept_key(trim_ows(exchange->request().header("sec-websocket-key")));
                headers.emplace_back("Sec-WebSocket-Accept", accept);
            }
            if (!extension_response.empty())
            {
                headers.emplace_back("Sec-WebSocket-Extensions", extension_response);
            }
            bool started = exchange->upgrade_websocket(
                protocol, headers, [rt, socket, protocol](std::shared_ptr<WsTransport> stream, std::string initial_data) {
                    start_server_ws_connection(rt, socket, stream, protocol, std::move(initial_data));
                });
            if (!started)
            {
                socket->closed.store(true);
                socket->release_refs(L);
                rt->remove_aux_handle(socket->id, L);
                return false;
            }
            return true;
        }

        bool ws_accept_and_upgrade(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<HttpExchange>& exchange, const WsHandlerRefs& refs,
            std::size_t send_queue_capacity, std::size_t max_message, bool compression, long compression_min_bytes,
            const std::string& supported_subprotocols, const std::shared_ptr<WsChildList>& children)
        {
            int reject_status = 400;
            std::string reject_body;
            bool valid = exchange->request().extended_connect ? validate_ws_extended_connect_request(exchange->request(), reject_status, reject_body)
                                                              : validate_ws_upgrade_request(exchange->request(), reject_status, reject_body);
            if (!valid)
            {
                exchange->send(reject_status, {}, reject_body);
                return true;
            }
            std::string selected = select_subprotocol(supported_subprotocols, exchange->request().header("sec-websocket-protocol"));
            WsCompressionConfig compression_config;
            std::string extension_response;
            if (compression && ws_compression_available())
            {
                if (!ws_select_compression(exchange->request().header("sec-websocket-extensions"), compression_config, extension_response))
                {
                    compression_config = WsCompressionConfig{};
                    extension_response.clear();
                }
            }
            auto socket = make_server_ws_socket(
                L, rt, refs, send_queue_capacity, max_message, selected, compression_config, compression_min_bytes, children);
            return upgrade_exchange_to_ws(L, rt, exchange, socket, selected, extension_response);
        }

    } // namespace net_detail

    namespace net_detail
    {
        struct HandshakeBox
        {
            std::shared_ptr<HandshakeFlow> flow;
        };

        int ws_handshake_accept(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(luaL_checkudata(L, 1, "selenite.ws.handshake"));
            if (box->flow)
            {
                box->flow->accept(L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_handshake_reject(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(luaL_checkudata(L, 1, "selenite.ws.handshake"));
            int status = 401;
            if (lua_type(L, 2) == LUA_TNUMBER)
            {
                long long parsed = 0;
                if (lua_to_int64(L, 2, parsed))
                {
                    status = static_cast<int>(parsed);
                }
                if (status < 100 || status > 599)
                {
                    status = 401;
                }
            }
            std::string body;
            if (lua_type(L, 3) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* text = lua_tolstring(L, 3, &len);
                body.assign(text, len);
            }
            if (box->flow)
            {
                box->flow->reject(status, std::move(body));
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_handshake_index(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(luaL_checkudata(L, 1, "selenite.ws.handshake"));
            const char* key = lua_tolstring(L, 2, nullptr);
            if (key != nullptr && box->flow)
            {
                if (std::strcmp(key, "request") == 0)
                {
                    push_http_request_table(L, box->flow->request, k_default_body_bytes);
                    return 1;
                }
                if (std::strcmp(key, "accept") == 0)
                {
                    lua_pushcclosure(L, &ws_handshake_accept, 0);
                    return 1;
                }
                if (std::strcmp(key, "reject") == 0)
                {
                    lua_pushcclosure(L, &ws_handshake_reject, 0);
                    return 1;
                }
                if (std::strcmp(key, "settled") == 0)
                {
                    lua_pushboolean(L, box->flow->is_settled() ? 1 : 0);
                    return 1;
                }
            }
            lua_pushnil(L);
            return 1;
        }

        int ws_handshake_gc(lua_State* L)
        {
            HandshakeBox* box = static_cast<HandshakeBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HandshakeBox();
            }
            return 0;
        }

        void push_ws_handshake_userdata(lua_State* L, const std::shared_ptr<HandshakeFlow>& flow)
        {
            void* memory = new_userdata_box<HandshakeBox>(L, &simple_box_luau_dtor<HandshakeBox>);
            new (memory) HandshakeBox{ flow };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.ws.handshake");
            lua_setmetatable(L, -2);
        }
    } // namespace net_detail

    namespace net_detail
    {
        bool WsServerState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<HttpRequestEvent>(&payload);
            if (!event || !event->exchange)
            {
                return false;
            }
            std::shared_ptr<WsServerState> state = std::static_pointer_cast<WsServerState>(self);
            if (state->closed.load() || state->closing.load())
            {
                event->exchange->send(503, {}, "server closed");
                return true;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                event->exchange->send(503, {}, "no runtime");
                return true;
            }
            WsHandlerRefs refs;
            refs.on_open_ref = state->on_open_ref;
            refs.on_message_ref = state->on_message_ref;
            refs.on_close_ref = state->on_close_ref;
            refs.on_error_ref = state->on_error_ref;
            ws_accept_and_upgrade(
                L, rt, event->exchange, refs, state->send_queue_capacity,
                state->max_body_bytes > 0 ? static_cast<std::size_t>(state->max_body_bytes) : 0, state->compression, state->compression_min_bytes,
                state->subprotocols, state->children);
            return true;
        }

        int ws_socket_send(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            bool binary = false;
            if (lua_istable(L, 3))
            {
                lua_getfield(L, 3, "binary");
                binary = lua_toboolean(L, -1) != 0;
                lua_pop(L, 1);
            }
            std::shared_ptr<WsConnection> connection;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                connection = state->connection;
            }
            if (!connection)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            WsSendResult result = connection->send(std::string(data, len), binary);
            if (result != WsSendResult::ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, result == WsSendResult::queue_full ? "queue_full" : "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_send_binary(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            std::shared_ptr<WsConnection> connection;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                connection = state->connection;
            }
            if (!connection)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            WsSendResult result = connection->send(std::string(data, len), true);
            if (result != WsSendResult::ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, result == WsSendResult::queue_full ? "queue_full" : "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_connect(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (state->is_server)
            {
                lua_pushnil(L);
                lua_pushstring(L, "unsupported");
                return 2;
            }
            int expected = k_ws_link_disconnected;
            if (!state->link_status.compare_exchange_strong(expected, k_ws_link_connecting))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                state->link_status.store(k_ws_link_disconnected);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            state->connect_generation.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->connection.reset();
                state->protocol.clear();
                state->compression_extension.clear();
            }
            if (!ws_start_client_connect(state, rt))
            {
                state->link_status.store(k_ws_link_disconnected);
                lua_pushnil(L);
                lua_pushstring(L, "thread_error");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_disconnect(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.load())
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            if (state->is_server)
            {
                lua_pushnil(L);
                lua_pushstring(L, "unsupported");
                return 2;
            }
            int status = state->link_status.load();
            while (status == k_ws_link_connecting || status == k_ws_link_connected)
            {
                if (state->link_status.compare_exchange_weak(status, k_ws_link_disconnected))
                {
                    state->connect_generation.fetch_add(1, std::memory_order_relaxed);
                    state->stop_transport();
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        state->connection.reset();
                        state->connector.reset();
                        state->protocol.clear();
                        state->compression_extension.clear();
                    }
                    lua_pushboolean(L, 1);
                    return 1;
                }
            }
            lua_pushboolean(L, 0);
            return 1;
        }

        int ws_socket_close(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->link_status.store(k_ws_link_closed);
            state->connect_generation.fetch_add(1, std::memory_order_relaxed);
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int ws_socket_status(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            const int status = state->link_status.load();
            if (state->closed.load() || status == k_ws_link_closed)
            {
                lua_pushstring(L, "closed");
            }
            else if (status == k_ws_link_disconnected)
            {
                lua_pushstring(L, "disconnected");
            }
            else if (status == k_ws_link_connected)
            {
                lua_pushstring(L, "connected");
            }
            else
            {
                lua_pushstring(L, "connecting");
            }
            return 1;
        }

        int ws_socket_is_open(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            bool open = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                open = !state->closed.load() && state->connection && state->connection->is_open();
            }
            lua_pushboolean(L, open ? 1 : 0);
            return 1;
        }

        int ws_socket_is_closed(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            bool open = false;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                open = !state->closed.load() && state->connection && state->connection->is_open();
            }
            lua_pushboolean(L, open ? 0 : 1);
            return 1;
        }

        int ws_socket_protocol(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            std::string protocol;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->connection)
                {
                    protocol = state->connection->protocol();
                }
                else
                {
                    protocol = state->protocol;
                }
            }
            push_string(L, protocol);
            return 1;
        }

        int ws_socket_compression(lua_State* L)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
            std::string compression;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->connection)
                {
                    compression = state->connection->compression();
                }
                else
                {
                    compression = state->compression_extension;
                }
            }
            push_string(L, compression);
            return 1;
        }

        int ws_socket_set_handler(lua_State* L, int WsSocketState::* slot)
        {
            auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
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

        int ws_socket_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_open") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_open_ref); };
                }
                else if (std::strcmp(key, "on_message") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_message_ref); };
                }
                else if (std::strcmp(key, "on_close") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_close_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_error_ref); };
                }
                else if (std::strcmp(key, "on_disconnect") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_disconnect_ref); };
                }
                else if (std::strcmp(key, "on_reconnect") == 0)
                {
                    fn = [](lua_State* L) { return ws_socket_set_handler(L, &WsSocketState::on_reconnect_ref); };
                }
                else if (std::strcmp(key, "send") == 0)
                {
                    fn = &ws_socket_send;
                }
                else if (std::strcmp(key, "send_binary") == 0)
                {
                    fn = &ws_socket_send_binary;
                }
                else if (std::strcmp(key, "connect") == 0)
                {
                    fn = &ws_socket_connect;
                }
                else if (std::strcmp(key, "disconnect") == 0)
                {
                    fn = &ws_socket_disconnect;
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = &ws_socket_status;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &ws_socket_close;
                }
                else if (std::strcmp(key, "is_open") == 0)
                {
                    fn = &ws_socket_is_open;
                }
                else if (std::strcmp(key, "is_closed") == 0)
                {
                    fn = &ws_socket_is_closed;
                }
                else if (std::strcmp(key, "protocol") == 0)
                {
                    fn = &ws_socket_protocol;
                }
                else if (std::strcmp(key, "compression") == 0)
                {
                    fn = &ws_socket_compression;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsSocketState>*>(luaL_checkudata(L, 1, "selenite.ws.socket"))->state;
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

        int ws_server_close(lua_State* L)
        {
            auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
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

        int ws_server_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "close") == 0 || std::strcmp(key, "stop") == 0)
                {
                    fn = &ws_server_close;
                }
                else if (std::strcmp(key, "connections") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        push_ws_connections_table(L, state->children);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "port") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->bound_port));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "io_workers") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        const std::size_t count = state->server ? state->server->io_workers() : state->io_workers;
                        push_lua_unsigned(L, static_cast<unsigned long long>(count));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "host") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
                        push_string(L, state->host);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_running") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<WsServerState>*>(luaL_checkudata(L, 1, "selenite.ws.server"))->state;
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
    } // namespace net_detail

    namespace net_detail
    {
        int ws_socket_gc(lua_State* L)
        {
            return state_gc<WsSocketState>(L);
        }

        int ws_server_gc(lua_State* L)
        {
            return state_gc<WsServerState>(L);
        }

    } // namespace net_detail

    namespace net_detail
    {
        std::vector<std::string> read_subprotocol_list(lua_State* L, int index, const char* name)
        {
            std::vector<std::string> out;
            if (!lua_istable(L, index))
            {
                return out;
            }
            lua_getfield(L, index, name);
            if (lua_istable(L, -1))
            {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
                lua_Integer count = static_cast<lua_Integer>(lua_rawlen(L, -1));
#else
                lua_Integer count = static_cast<lua_Integer>(lua_objlen(L, -1));
#endif
                for (lua_Integer i = 1; i <= count; ++i)
                {
                    lua_rawgeti(L, -1, static_cast<int>(i));
                    if (lua_type(L, -1) == LUA_TSTRING)
                    {
                        std::size_t len = 0;
                        const char* value = lua_tolstring(L, -1, &len);
                        out.emplace_back(value, len);
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
            return out;
        }
    } // namespace net_detail

    int ws_connect(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url = luaL_checklstring(L, 1, &url_len);
        int options_index = 2;

        std::string url_string(url, url_len);
        UrlParts parts;
        if (!parse_url_parts(url_string, parts) || (parts.scheme != "ws" && parts.scheme != "wss"))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
#if !SELENITE_ENABLE_TLS
        if (parts.scheme == "wss")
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

        auto state = std::make_shared<WsSocketState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;

        WsClientOptions client_options;
        client_options.url = url_string;
        if (options_index > 0 && lua_istable(L, options_index))
        {
            state->on_open_ref = take_handler(L, options_index, "on_open");
            state->on_message_ref = take_handler(L, options_index, "on_message");
            state->on_close_ref = take_handler(L, options_index, "on_close");
            state->on_error_ref = take_handler(L, options_index, "on_error");
            state->on_disconnect_ref = take_handler(L, options_index, "on_disconnect");
            state->on_reconnect_ref = take_handler(L, options_index, "on_reconnect");
            read_nested_headers(L, options_index, client_options.headers);
            client_options.subprotocols = read_subprotocol_list(L, options_index, "subprotocols");
            client_options.timeout_ms = table_integer(L, options_index, "timeout_ms", k_default_timeout_ms);
            long max_message = table_integer(L, options_index, "max_message", 0);
            client_options.max_message = max_message > 0 ? static_cast<std::size_t>(max_message) : 0;
            client_options.verify_tls = table_bool(L, options_index, "verify_tls", true);
            long send_queue = table_integer(L, options_index, "send_queue_capacity", static_cast<long>(k_default_ws_send_queue));
            if (send_queue < 1 || send_queue > 65536)
            {
                send_queue = static_cast<long>(k_default_ws_send_queue);
            }
            client_options.send_queue_capacity = static_cast<std::size_t>(send_queue);
            state->outbound_capacity = client_options.send_queue_capacity;
            client_options.compression = table_bool(L, options_index, "compression", false);
            long compression_min = table_integer(L, options_index, "compression_min_bytes", k_default_compression_min_bytes);
            if (compression_min < 0)
            {
                compression_min = k_default_compression_min_bytes;
            }
            client_options.compression_min_bytes = static_cast<std::size_t>(compression_min);
            long heartbeat_interval = table_integer(L, options_index, "heartbeat_interval_ms", 0);
            client_options.heartbeat_interval_ms = heartbeat_interval > 0 ? heartbeat_interval : 0;
            long heartbeat_timeout = table_integer(L, options_index, "heartbeat_timeout_ms", k_default_ws_heartbeat_timeout_ms);
            client_options.heartbeat_timeout_ms = heartbeat_timeout > 0 ? heartbeat_timeout : k_default_ws_heartbeat_timeout_ms;
            client_options.reconnect = table_bool(L, options_index, "reconnect", false);
            long reconnect_delay = table_integer(L, options_index, "reconnect_delay_ms", k_default_ws_reconnect_delay_ms);
            client_options.reconnect_delay_ms = reconnect_delay > 0 ? reconnect_delay : 1;
            long max_reconnect = table_integer(L, options_index, "max_reconnect_attempts", 0);
            client_options.max_reconnect_attempts = max_reconnect > 0 ? max_reconnect : 0;
            long reconnect_jitter = table_integer(L, options_index, "reconnect_jitter_ms", 0);
            client_options.reconnect_jitter_ms = reconnect_jitter > 0 ? reconnect_jitter : 0;
            table_string(L, options_index, "server_name", client_options.server_name);
            table_string(L, options_index, "ca_pem", client_options.ca_pem);
            table_string(L, options_index, "cert_pem", client_options.cert_pem);
            table_string(L, options_index, "key_pem", client_options.key_pem);
        }
        state->client_options = std::move(client_options);
        state->client_options.callbacks = WsCallbacks{};

        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.ws.socket");

        if (!ws_start_client_connect(state, rt))
        {
            rt->remove_aux_handle(state->id, L);
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "thread_error");
            return 2;
        }
        return 1;
    }

    int ws_listen(lua_State* L)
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
            endpoint = make_endpoint_key("ws", host, static_cast<uint16_t>(port));
            if (rt->push_existing_aux_endpoint(L, endpoint))
            {
                return 1;
            }
        }

        auto state = std::make_shared<WsServerState>();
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
            state->on_open_ref = take_handler(L, options_index, "on_open");
            state->on_message_ref = take_handler(L, options_index, "on_message");
            state->on_close_ref = take_handler(L, options_index, "on_close");
            state->on_error_ref = take_handler(L, options_index, "on_error");
        }
        state->max_body_bytes = table_integer(L, options_index, "max_body_bytes", k_default_body_bytes);
        if (state->max_body_bytes < 0)
        {
            state->max_body_bytes = k_default_body_bytes;
        }
        long send_queue = table_integer(L, options_index, "send_queue_capacity", static_cast<long>(k_default_ws_send_queue));
        if (send_queue < 1 || send_queue > 65536)
        {
            send_queue = static_cast<long>(k_default_ws_send_queue);
        }
        state->send_queue_capacity = static_cast<std::size_t>(send_queue);
        state->compression = table_bool(L, options_index, "compression", false);
        long compression_min = table_integer(L, options_index, "compression_min_bytes", k_default_compression_min_bytes);
        if (compression_min < 0)
        {
            compression_min = k_default_compression_min_bytes;
        }
        state->compression_min_bytes = compression_min;
        read_string_list(L, options_index, "subprotocols", state->subprotocols);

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
        server_options.max_body_bytes = state->max_body_bytes > 0 ? static_cast<std::size_t>(state->max_body_bytes) : 0;
        server_options.has_tls = tls;
        server_options.cert_pem = cert_pem;
        server_options.key_pem = key_pem;
        server_options.io_workers = io_workers;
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

        std::weak_ptr<WsServerState> weak_state = state;
        auto server = std::make_shared<HttpServer>(rt->io_pool, server_options, [weak_state](std::shared_ptr<HttpExchange> exchange) {
            auto locked = weak_state.lock();
            if (!locked || locked->closed.load() || locked->closing.load())
            {
                exchange->send(503, {}, "server closed");
                return;
            }
            auto runtime = locked->runtime.lock();
            if (!runtime)
            {
                exchange->send(503, {}, "no runtime");
                return;
            }
            HttpRequestEvent event;
            event.target = make_event_target(*locked);
            event.exchange = exchange;
            if (!runtime->post_event(make_stabilized_event(std::move(event))))
            {
                exchange->send(503, {}, "runtime queue full");
            }
        });
        state->server = server;
        std::string error_code;
        if (!server->start(state->host, static_cast<uint16_t>(port), error_code))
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
        push_state_userdata(L, state, "selenite.ws.server");
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_aux_endpoint(endpoint, state, luaL_ref(L, LUA_REGISTRYINDEX));
        }
        return 1;
    }
} // namespace selenite
