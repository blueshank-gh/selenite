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

    void rpc_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.rpc.call") != 0)
        {
            lua_pushcclosure(L, &rpc_call_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rpc_call_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.rpc.client") != 0)
        {
            lua_pushcclosure(L, &rpc_client_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rpc_client_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.rpc.server") != 0)
        {
            lua_pushcclosure(L, &rpc_server_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rpc_server_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int rpc_client(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url = luaL_checklstring(L, 1, &url_len);
        std::string url_string(url, url_len);

        UrlParts parts;
        if (!parse_url_parts(url_string, parts) || (parts.scheme != "http" && parts.scheme != "https"))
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

        auto config = std::make_shared<RpcClientConfig>();
        config->url = url_string;
        config->parsed_url = std::make_shared<ParsedHttpUrl>(parts);
        config->canonical_url = build_http_url(parts);
        if (lua_istable(L, 2))
        {
            read_nested_headers(L, 2, config->headers);
            config->timeout_ms = table_integer(L, 2, "timeout_ms", k_default_timeout_ms);
            config->verify_tls = table_bool(L, 2, "verify_tls", true);
            config->max_response_bytes = table_integer(L, 2, "max_response_bytes", k_default_response_bytes);
            if (config->max_response_bytes < 0)
            {
                config->max_response_bytes = k_default_response_bytes;
            }
            std::string http_version;
            if (table_string(L, 2, "http_version", http_version))
            {
                if (!valid_http_version(http_version))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                config->http_version = http_version;
            }
            table_string(L, 2, "proxy", config->proxy);
            table_string(L, 2, "ca_pem", config->ca_pem);
        }
        auto default_headers = std::make_shared<std::vector<std::pair<std::string, std::string>>>(config->headers);
        bool has_content_type = false;
        for (const auto& entry : *default_headers)
        {
            if (header_name_equal(entry.first, "content-type"))
            {
                has_content_type = true;
                break;
            }
        }
        if (!has_content_type)
        {
            default_headers->emplace_back("Content-Type", "application/json");
        }
        config->default_headers = std::move(default_headers);

        auto state = std::make_shared<RpcClientState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->config = std::move(config);

        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.rpc.client");
        return 1;
    }

    int rpc_serve(lua_State* L)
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

        auto state = std::make_shared<RpcServerState>();
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = host;
        if (state->host.empty())
        {
            state->host = k_loopback_host;
        }
        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("rpc", state->host, static_cast<uint16_t>(port));
            if (rt->push_existing_aux_endpoint(L, endpoint))
            {
                return 1;
            }
        }
        state->expose_errors = table_bool(L, options_index, "expose_errors", false);
        std::string io_workers;
        if (!read_io_workers_option(L, options_index, io_workers))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (!load_rpc_methods(L, options_index, *state))
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        std::string path;
        if (table_string(L, options_index, "path", path) && !path.empty())
        {
            if (path.front() != '/')
            {
                path.insert(path.begin(), '/');
            }
            state->path = path;
        }
        long max_body = table_integer(L, options_index, "max_body_bytes", k_default_max_body_bytes);
        state->max_body_bytes = max_body > 0 ? max_body : 0;
        state->handler_timeout_ms = table_integer(L, options_index, "handler_timeout_ms", k_handler_wait_ms);
        if (state->handler_timeout_ms < 0)
        {
            state->handler_timeout_ms = k_handler_wait_ms;
        }
        const long batch_concurrency = table_integer(L, options_index, "batch_concurrency", 1);
        if (batch_concurrency < 1 || batch_concurrency > 1024)
        {
            state->release_refs(L);
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        state->batch_concurrency = static_cast<std::size_t>(batch_concurrency);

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

        HttpServerOptions server_options;
        server_options.max_body_bytes = state->max_body_bytes > 0 ? static_cast<std::size_t>(state->max_body_bytes) : 0;
        server_options.handler_timeout_ms = state->handler_timeout_ms;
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

        std::weak_ptr<RpcServerState> weak_state = state;
        auto server = std::make_shared<HttpServer>(rt->io_pool, server_options, [weak_state](std::shared_ptr<HttpExchange> exchange) {
            auto locked = weak_state.lock();
            if (!locked || locked->closed.load() || locked->closing.load())
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "server closed");
                return;
            }
            auto runtime = locked->runtime.lock();
            if (!runtime)
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "no runtime");
                return;
            }
            auto request = std::make_shared<RpcRequestState>();
            request->runtime = runtime;
            request->server = locked;
            request->exchange = exchange;
            if (!runtime->add_event_target(request))
            {
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "server closed");
                return;
            }
            std::weak_ptr<Runtime> weak_runtime = runtime;
            std::weak_ptr<RpcRequestState> weak_request = request;
            auto cancel_callback = [weak_runtime, weak_request]() {
                auto owner = weak_runtime.lock();
                auto active = weak_request.lock();
                if (!owner || !active || owner->closed.load() || active->closed.load())
                {
                    return;
                }
                RpcRequestCancelEvent event;
                event.target = make_event_target(*active);
                owner->post_completion_event(make_stabilized_event(std::move(event)));
            };
            exchange->set_close_callback(cancel_callback);
            exchange->set_timeout_callback(cancel_callback);
            RpcRequestDispatchEvent dispatch_event;
            dispatch_event.target = make_event_target(*request);
            if (!runtime->post_event(make_stabilized_event(std::move(dispatch_event))))
            {
                runtime->retire_event_target(request);
                HttpHeaderList headers;
                headers.emplace_back("content-type", "application/json");
                exchange->send(503, headers, "runtime queue full");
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
        push_state_userdata(L, state, "selenite.rpc.server");
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_aux_endpoint(endpoint, state, luaL_ref(L, LUA_REGISTRYINDEX));
        }
        return 1;
    }

} // namespace selenite
