#pragma once

#include "selenite_lua_util.hpp"
#include "selenite_net.hpp"
#include "selenite_codecs.hpp"
#include "selenite_http.hpp"
#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"
#include "selenite_ws.hpp"
#include <asio.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace selenite
{
    namespace net_detail
    {
        constexpr long k_default_timeout_ms = 30000;
        constexpr long k_handler_wait_ms = 30000;
        constexpr long k_default_ws_handshake_ms = 5000;
        constexpr long k_default_ws_heartbeat_timeout_ms = 10000;
        constexpr long k_default_ws_reconnect_delay_ms = 250;
        constexpr long k_default_body_bytes = 8 * 1024 * 1024;
        constexpr long k_default_compression_min_bytes = 256;
        constexpr long k_default_response_bytes = 8 * 1024 * 1024;
        constexpr std::size_t k_default_ws_send_queue = 256;
        constexpr const char* k_loopback_host = "127.0.0.1";

        struct HttpDrainWaiter;
        struct HttpResponse;
        struct HttpChainState;
        struct HttpServerState;

        struct HttpResponse
        {
            bool finished = false;
            bool started = false;
            bool defer_send = false;
            bool deferred = false;
            bool expose_errors = false;
            std::size_t max_response_bytes = 0;
            int status = 200;
            std::string body;
            std::string request_method;
            std::vector<std::pair<std::string, std::string>> headers;
            std::shared_ptr<HttpExchange> exchange;
            std::weak_ptr<HttpServerState> server_state;
            std::weak_ptr<HttpChainState> chain;
            std::shared_ptr<HttpDrainWaiter> drain_waiter;
        };

        struct RouterEntry
        {
            std::string method;
            std::string path;
            std::vector<int> specificity;
            std::vector<int> middleware_refs;
            std::vector<int> error_middleware_refs;
            int ref = LUA_NOREF;
        };

        struct MiddlewareEntry
        {
            std::string prefix;
            int ref = LUA_NOREF;
        };

        struct HttpRouterRouteEntry
        {
            std::string method;
            std::string path;
            std::vector<int> middleware_refs;
            int ref = LUA_NOREF;
        };

        struct HttpRouterState
        {
            std::vector<HttpRouterRouteEntry> routes;
            std::vector<MiddlewareEntry> middlewares;
            std::vector<MiddlewareEntry> error_middlewares;
        };

        struct HttpRouterBox
        {
            HttpRouterState state;
            std::weak_ptr<Runtime> runtime;
        };

        struct WsRouteEntry
        {
            std::string path;
            std::vector<int> specificity;
            int on_handshake_ref = LUA_NOREF;
            long handshake_timeout_ms = k_default_ws_handshake_ms;
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            bool compression = false;
            long compression_min_bytes = k_default_compression_min_bytes;
            std::string subprotocols;
        };

        struct WsHandlerRefs
        {
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
        };

        struct WsSocketState;

        struct WsChildList
        {
            std::mutex mutex;
            std::vector<std::weak_ptr<WsSocketState>> items;

            void add(const std::shared_ptr<WsSocketState>& socket);
            std::vector<std::shared_ptr<WsSocketState>> connections();
            void close_transports();
            void close_all(lua_State* L, const std::shared_ptr<Runtime>& rt);
        };

        void push_ws_connections_table(lua_State* L, const std::shared_ptr<WsChildList>& children);

        struct HttpServerState : AuxHandle
        {
            std::shared_ptr<HttpServer> server;
            std::atomic<bool> closing{ false };
            std::vector<RouterEntry> routes;
            std::vector<MiddlewareEntry> middlewares;
            std::vector<MiddlewareEntry> error_middlewares;
            std::mutex ws_routes_mutex;
            std::vector<WsRouteEntry> ws_routes;
            int on_request_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int bound_port = 0;
            std::size_t io_workers = 1;
            std::string host;
            HttpServerTunables tunables;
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
                unref_ref(L, on_request_ref);
                unref_ref(L, on_error_ref);
                for (auto& entry : routes)
                {
                    for (auto& middleware_ref : entry.middleware_refs)
                    {
                        unref_ref(L, middleware_ref);
                    }
                    for (auto& middleware_ref : entry.error_middleware_refs)
                    {
                        unref_ref(L, middleware_ref);
                    }
                    unref_ref(L, entry.ref);
                }
                routes.clear();
                for (auto& entry : middlewares)
                {
                    unref_ref(L, entry.ref);
                }
                middlewares.clear();
                for (auto& entry : error_middlewares)
                {
                    unref_ref(L, entry.ref);
                }
                error_middlewares.clear();
                {
                    std::lock_guard<std::mutex> lock(ws_routes_mutex);
                    for (auto& entry : ws_routes)
                    {
                        unref_ref(L, entry.on_handshake_ref);
                        unref_ref(L, entry.on_open_ref);
                        unref_ref(L, entry.on_message_ref);
                        unref_ref(L, entry.on_close_ref);
                        unref_ref(L, entry.on_error_ref);
                    }
                    ws_routes.clear();
                }
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct WsSocketState : AuxHandle
        {
            std::mutex mutex;
            std::shared_ptr<WsConnection> connection;
            std::shared_ptr<WsClient> connector;
            bool is_server = false;
            std::string protocol;
            std::string compression_extension;
            WsCompressionConfig compression_config;
            std::size_t compression_min_bytes = k_default_compression_min_bytes;
            std::size_t outbound_capacity = k_default_ws_send_queue;
            std::size_t max_message = 0;
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            std::atomic<bool> refs_released{ false };

            void stop_transport() override
            {
                std::shared_ptr<WsConnection> conn;
                std::shared_ptr<WsClient> client;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    conn = connection;
                    connection.reset();
                    client = connector;
                    connector.reset();
                }
                if (client)
                {
                    client->cancel();
                }
                if (conn)
                {
                    conn->close();
                }
            }

            void release_refs(lua_State* L) override
            {
                if (refs_released.exchange(true))
                {
                    return;
                }
                unref_self_reference(L, self_ref);
                unref_ref(L, on_open_ref);
                unref_ref(L, on_message_ref);
                unref_ref(L, on_close_ref);
                unref_ref(L, on_error_ref);
                unref_ref(L, on_disconnect_ref);
                unref_ref(L, on_reconnect_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        enum class HttpOptionMode
        {
            InitialServe,
            Configure,
            RepeatedServe
        };

        struct PathParamMatch
        {
            bool matched = false;
            std::vector<std::pair<std::string, std::string>> params;
        };

        bool ws_accept_and_upgrade(
            lua_State* L, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<HttpExchange>& exchange, const WsHandlerRefs& refs,
            std::size_t send_queue_capacity, std::size_t max_message, bool compression, long compression_min_bytes,
            const std::string& supported_subprotocols, const std::shared_ptr<WsChildList>& children);

        struct HandshakeFlow : std::enable_shared_from_this<HandshakeFlow>, EventTargetBase
        {
            std::weak_ptr<Runtime> rt;
            std::shared_ptr<HttpExchange> exchange;
            HttpRequestData request;
            WsHandlerRefs handlers;
            std::size_t send_queue_capacity = k_default_ws_send_queue;
            std::size_t max_message = 0;
            bool compression = false;
            long compression_min_bytes = k_default_compression_min_bytes;
            std::string supported_subprotocols;
            std::shared_ptr<WsChildList> children;
            std::mutex mutex;
            bool done = false;
            bool accepted = false;
            int status = 401;
            std::string body;
            std::shared_ptr<asio::steady_timer> timer;

            void cancel_timer_async()
            {
                std::shared_ptr<Runtime> locked_rt = rt.lock();
                auto self = weak_from_this().lock();
                if (!locked_rt || !self)
                {
                    if (timer)
                    {
                        timer->cancel();
                        timer.reset();
                    }
                    return;
                }
                asio::post(locked_rt->io, [self]() {
                    if (self->timer)
                    {
                        self->timer->cancel();
                        self->timer.reset();
                    }
                });
            }

            void cancel_from_transport()
            {
                closed.store(true);
                if (auto locked_rt = rt.lock())
                {
                    if (auto self = weak_from_this().lock())
                    {
                        locked_rt->retire_event_target(self);
                    }
                }
                cancel_timer_async();
            }

            bool settle(bool allow, int code, std::string text)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (done)
                    {
                        return false;
                    }
                    done = true;
                    accepted = allow;
                    status = code;
                    body = std::move(text);
                }
                if (auto locked_rt = rt.lock())
                {
                    if (auto self = weak_from_this().lock())
                    {
                        locked_rt->retire_event_target(self);
                    }
                }
                cancel_timer_async();
                return true;
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override
            {
                if (closed.load())
                {
                    return true;
                }
                if (std::holds_alternative<WsHandshakeTimeoutEvent>(payload))
                {
                    timeout();
                    return true;
                }
                return false;
            }

            bool is_settled()
            {
                std::lock_guard<std::mutex> lock(mutex);
                return done;
            }

            void accept(lua_State* L)
            {
                if (!settle(true, 101, std::string()))
                {
                    return;
                }
                if (auto locked = rt.lock())
                {
                    ws_accept_and_upgrade(
                        L, locked, exchange, handlers, send_queue_capacity, max_message, compression, compression_min_bytes, supported_subprotocols,
                        children);
                }
            }

            void reject(int code, std::string text)
            {
                if (!settle(false, code, std::move(text)))
                {
                    return;
                }
                exchange->send(status, {}, body);
            }

            void timeout()
            {
                reject(408, "handshake timeout");
            }
        };

        enum class HttpStageKind
        {
            ServerMiddleware,
            RouteMiddleware,
            Handler,
            ErrorMiddleware
        };

        struct HttpChainState;

        struct HttpChainState : EventTargetBase
        {
            std::shared_ptr<HttpServerState> server;
            std::shared_ptr<Runtime> rt;
            std::shared_ptr<HttpExchange> exchange;
            std::shared_ptr<HttpRequestData> data;
            std::shared_ptr<HttpResponse> response;
            int req_ref = LUA_NOREF;
            int res_ref = LUA_NOREF;
            int error_ref = LUA_NOREF;
            std::string error_text;
            std::string error_source = "http middleware";
            bool error_reported = false;
            bool error_stages_ready = false;
            bool cancelled = false;
            bool refs_released = false;
            std::vector<int> server_stages;
            std::size_t server_stage_index = 0;
            std::vector<int> route_stages;
            int single_route_handler = LUA_NOREF;
            bool single_route_handler_owned = true;
            std::size_t route_stage_index = 0;
            std::vector<int> route_error_stages;
            std::vector<int> error_stages;
            std::size_t error_stage_index = 0;
            std::vector<int> completion_hooks;
            std::size_t completion_hook_index = 0;
            bool completion_started = false;
            std::weak_ptr<TaskState> active_task;
            std::uint64_t active_stage_id = 0;
            std::uint64_t next_stage_id = 1;
            bool active_stage_valid = false;
            bool active_next_active = false;
            bool active_next_called = false;
            bool active_next_has_error = false;
            int active_next_error_ref = LUA_NOREF;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        bool parse_http_tunables(
            lua_State* L, int index, HttpOptionMode mode, const HttpServerTunables& base, HttpServerTunablesPatch& patch, std::string& error);
        bool read_io_workers_option(lua_State* L, int index, std::string& out);
        bool read_redirect_options(lua_State* L, int index, bool& follow, bool& safe, long& max_redirects);
        void read_string_list(lua_State* L, int index, const char* name, std::string& out);

        std::string ascii_upper(std::string value);
        std::string ascii_lower(std::string value);
        bool valid_host_name(const std::string& name);
        bool valid_field_value(const std::string& value);
        bool valid_cookie_value(const std::string& value);
        std::string trim_ows(const std::string& value);
        bool has_header_named(const std::vector<std::pair<std::string, std::string>>& headers, const char* name);
        void set_or_replace_header(std::vector<std::pair<std::string, std::string>>& headers, const std::string& name, const std::string& value);
        void parse_cookie_header(const std::string& header, std::vector<std::pair<std::string, std::string>>& out);
        bool read_cookie_table(lua_State* L, int index, std::string& out);
        std::string http_date_string(long long epoch_seconds);
        std::string url_encode(const std::string& value);
        std::string url_decode(const std::string& value);
        void read_parameters(lua_State* L, int index, std::vector<std::pair<std::string, std::string>>& out);
        std::string apply_parameters(std::string url, const std::vector<std::pair<std::string, std::string>>& parameters);
        using UrlParts = ParsedHttpUrl;
        bool parse_url_parts(const std::string& url, UrlParts& out);
        void timeout_parts(long ms, time_t& sec, time_t& usec);
        std::vector<std::string> split_header_list(const std::string& value);
        std::string select_subprotocol(const std::string& supported, const std::string& offered_header);
        PathParamMatch match_route_path(const std::string& pattern, const std::string& path);
        bool route_method_match(const std::string& route, const std::string& method);
        std::vector<int> route_specificity(const std::string& pattern);
        bool route_more_specific(const std::vector<int>& candidate, const std::vector<int>& current);
        std::string normalize_http_path_prefix(const std::string& prefix);
        std::string join_http_path(const std::string& prefix, const std::string& path);
        bool path_matches_prefix(const std::string& path, const std::string& prefix);
        int copy_lua_handler(lua_State* L, int source);

        void push_http_request_table(lua_State* L, const HttpRequestData& data, long max_body_bytes);
        void push_http_request_table_lazy(lua_State* L, const std::shared_ptr<HttpRequestData>& data, long max_body_bytes);
        int http_request_table_index(lua_State* L);
        int http_request_lazy_box_gc(lua_State* L);
        void fill_http_request_data(const HttpRequest& request, HttpRequestData& data);

        void finish_http_drain_waiter(lua_State* L, const std::shared_ptr<HttpDrainWaiter>& waiter, bool invoke);
        std::size_t http_response_max_response_bytes(const std::shared_ptr<HttpResponse>& response);
        bool http_response_expose_errors(const std::shared_ptr<HttpResponse>& response);
        void push_http_response_userdata(lua_State* L, const std::shared_ptr<HttpResponse>& response);
        bool finalize_http_response(lua_State* L, const std::shared_ptr<HttpResponse>& response);
        int http_response_gc(lua_State* L);
        int http_response_status(lua_State* L);
        int http_response_header(lua_State* L);
        int http_response_headers(lua_State* L);
        int http_response_send(lua_State* L);
        int http_response_json(lua_State* L);
        int http_response_redirect(lua_State* L);
        int http_response_cookie(lua_State* L);
        int http_response_write(lua_State* L);
        int http_response_finish(lua_State* L);
        int http_response_drain(lua_State* L);

        int http_request_index(lua_State* L);
        int http_request_gc(lua_State* L);
        int http_stream_index(lua_State* L);
        int http_stream_gc(lua_State* L);

        int http_chain_link_gc(lua_State* L);
        int http_next_gc(lua_State* L);
        int http_stage_next(lua_State* L);
        void push_http_chain_link(lua_State* L, const std::shared_ptr<HttpChainState>& chain);
        std::shared_ptr<HttpChainState> read_http_chain_link(lua_State* L, int index);
        void http_chain_dispatch_route(lua_State* L, const std::shared_ptr<HttpChainState>& chain);
        void cancel_http_chain(lua_State* L, const std::shared_ptr<HttpChainState>& chain);
        void http_chain_run_normal_stage(lua_State* L, const std::shared_ptr<HttpChainState>& chain, std::size_t index, bool route_phase);

        int http_server_use(lua_State* L);
        int http_server_add_route(lua_State* L, const char* method);
        int http_server_route(lua_State* L);
        int http_server_group(lua_State* L);
        int http_group_index(lua_State* L);
        int http_group_gc(lua_State* L);
        int http_router_new(lua_State* L);
        int http_router_index(lua_State* L);
        int http_router_gc(lua_State* L);

        bool apply_http_server_config(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, int options_index, HttpOptionMode mode, std::string& error);
        void push_http_server_config_table(lua_State* L, const HttpServerTunables& tunables);
        void release_ws_route_entry(lua_State* L, WsRouteEntry& entry);
        int http_server_index(lua_State* L);
        int http_server_gc(lua_State* L);

        void push_ws_handshake_userdata(lua_State* L, const std::shared_ptr<HandshakeFlow>& flow);
        int ws_handshake_index(lua_State* L);
        int ws_handshake_gc(lua_State* L);
        int ws_socket_index(lua_State* L);
        int ws_socket_gc(lua_State* L);
        int ws_server_index(lua_State* L);
        int ws_server_gc(lua_State* L);
    } // namespace net_detail
} // namespace selenite
