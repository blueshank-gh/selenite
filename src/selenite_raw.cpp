#include "selenite_runtime.hpp"
#include "selenite_lua_util.hpp"
#include "selenite_socket_stream.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

namespace selenite
{
    using namespace lua_util;

    namespace
    {
        struct HandleBox
        {
            std::shared_ptr<Handle> handle;
        };

        struct RawSocketOptions
        {
            bool nodelay = false;
            bool keepalive = false;
            int recv_buffer = 0;
            int send_buffer = 0;
            int backlog = 0;
            long connect_timeout_ms = 0;
            long read_timeout_ms = 0;
            long write_timeout_ms = 0;
        };

        bool read_boolean_option(lua_State* L, int index, const char* name, bool& out)
        {
            lua_getfield(L, index, name);
            bool ok = true;
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) == LUA_TBOOLEAN)
                {
                    out = lua_toboolean(L, -1) != 0;
                }
                else
                {
                    ok = false;
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        bool read_integer_option(lua_State* L, int index, const char* name, long minimum, bool positive_only, long& out)
        {
            lua_getfield(L, index, name);
            bool ok = true;
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TNUMBER)
                {
                    ok = false;
                }
                else
                {
                    const double value = static_cast<double>(lua_tonumber(L, -1));
                    if (!std::isfinite(value) || value != std::floor(value) || value < static_cast<double>(minimum)
                        || value > static_cast<double>(std::numeric_limits<long>::max()) || (positive_only && value == 0))
                    {
                        ok = false;
                    }
                    else
                    {
                        out = static_cast<long>(value);
                    }
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        bool parse_raw_options(lua_State* L, int index, RawSocketOptions& out)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            long recv_buffer = 0;
            long send_buffer = 0;
            long backlog = 0;
            long connect_timeout_ms = 0;
            long read_timeout_ms = 0;
            long write_timeout_ms = 0;
            if (!read_boolean_option(L, index, "nodelay", out.nodelay) || !read_boolean_option(L, index, "keepalive", out.keepalive))
            {
                return false;
            }
            if (!read_integer_option(L, index, "recv_buffer", 0, true, recv_buffer)
                || !read_integer_option(L, index, "send_buffer", 0, true, send_buffer) || !read_integer_option(L, index, "backlog", 1, false, backlog)
                || !read_integer_option(L, index, "connect_timeout_ms", 0, false, connect_timeout_ms)
                || !read_integer_option(L, index, "read_timeout_ms", 0, false, read_timeout_ms)
                || !read_integer_option(L, index, "write_timeout_ms", 0, false, write_timeout_ms))
            {
                return false;
            }
            out.recv_buffer = static_cast<int>(recv_buffer);
            out.send_buffer = static_cast<int>(send_buffer);
            out.backlog = static_cast<int>(backlog);
            out.connect_timeout_ms = connect_timeout_ms;
            out.read_timeout_ms = read_timeout_ms;
            out.write_timeout_ms = write_timeout_ms;
            return true;
        }

        void store_raw_options(const RawSocketOptions& options, Handle& h)
        {
            h.nodelay = options.nodelay;
            h.keepalive = options.keepalive;
            h.recv_buffer = options.recv_buffer;
            h.send_buffer = options.send_buffer;
            h.read_timeout_ms = options.read_timeout_ms;
            h.write_timeout_ms = options.write_timeout_ms;
        }

        RawSocketOptions load_raw_options(const Handle& h)
        {
            RawSocketOptions options;
            options.nodelay = h.nodelay;
            options.keepalive = h.keepalive;
            options.recv_buffer = h.recv_buffer;
            options.send_buffer = h.send_buffer;
            options.read_timeout_ms = h.read_timeout_ms;
            options.write_timeout_ms = h.write_timeout_ms;
            return options;
        }

        bool apply_tcp_options(asio::ip::tcp::socket& socket, const RawSocketOptions& options, asio::error_code& ec)
        {
            socket.set_option(asio::ip::tcp::no_delay(options.nodelay), ec);
            if (!ec)
            {
                socket.set_option(asio::socket_base::keep_alive(options.keepalive), ec);
            }
            if (!ec && options.recv_buffer > 0)
            {
                socket.set_option(asio::socket_base::receive_buffer_size(options.recv_buffer), ec);
            }
            if (!ec && options.send_buffer > 0)
            {
                socket.set_option(asio::socket_base::send_buffer_size(options.send_buffer), ec);
            }
            return !ec;
        }

        bool apply_udp_options(asio::ip::udp::socket& socket, const RawSocketOptions& options, asio::error_code& ec)
        {
            if (options.recv_buffer > 0)
            {
                socket.set_option(asio::socket_base::receive_buffer_size(options.recv_buffer), ec);
            }
            if (!ec && options.send_buffer > 0)
            {
                socket.set_option(asio::socket_base::send_buffer_size(options.send_buffer), ec);
            }
            return !ec;
        }

        bool apply_unix_options(asio::local::stream_protocol::socket& socket, const RawSocketOptions& options, asio::error_code& ec)
        {
            if (options.recv_buffer > 0)
            {
                socket.set_option(asio::socket_base::receive_buffer_size(options.recv_buffer), ec);
            }
            if (!ec && options.send_buffer > 0)
            {
                socket.set_option(asio::socket_base::send_buffer_size(options.send_buffer), ec);
            }
            return !ec;
        }

        bool valid_unix_path(const std::string& path)
        {
            if (path.empty())
            {
                return false;
            }
            try
            {
                asio::local::stream_protocol::endpoint endpoint(path);
                (void)endpoint;
            }
            catch (const std::exception&)
            {
                return false;
            }
            return true;
        }

        std::string make_unix_endpoint_key(const char* kind, const std::string& path)
        {
            std::string key(kind != nullptr ? kind : "");
            key.push_back('|');
            key.append(path);
            return key;
        }

        std::shared_ptr<Handle> make_handle_on_shard(Runtime& rt, handle_kind kind, RuntimeIoShard& shard)
        {
            if (rt.closed.load())
            {
                return nullptr;
            }
            auto h = std::make_shared<Handle>(shard, kind);
            h->id = rt.next_id.fetch_add(1);
            h->runtime = rt.shared_from_this();
            rt.add_handle(h);
            if (h->closed.load())
            {
                return nullptr;
            }
            return h;
        }

        std::shared_ptr<Handle> make_handle(Runtime& rt, handle_kind kind)
        {
            RuntimeIoShard* shard = rt.io_pool.choose_shard();
            if (shard == nullptr)
            {
                return nullptr;
            }
            return make_handle_on_shard(rt, kind, *shard);
        }

        void track_listener_child(const std::shared_ptr<Handle>& listener, const std::shared_ptr<Handle>& child)
        {
            if (!listener || !child)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(listener->listener_connections_mutex);
            listener->listener_connections.erase(
                std::remove_if(
                    listener->listener_connections.begin(), listener->listener_connections.end(),
                    [](const std::weak_ptr<Handle>& item) { return item.expired(); }),
                listener->listener_connections.end());
            listener->listener_connections.push_back(child);
        }

        void close_handle_from_owner(const std::shared_ptr<Runtime>& rt, const std::shared_ptr<Handle>& h)
        {
            if (!rt || rt->closed.load() || !h || h->transport_io_stopped())
            {
                return;
            }
            if (rt->io_pool.started() && rt->io_pool.owns_io(h->owning_io))
            {
                h->post_transport([h]() { h->close_transport(); });
            }
        }

#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> make_server_context(const std::string& cert_pem, const std::string& key_pem)
        {
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_server);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
            context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            return context;
        }
#endif

        void post_error_event(const std::shared_ptr<Runtime>& rt, const std::shared_ptr<Handle>& h, const char* code, std::string message)
        {
            SocketErrorEvent event;
            event.target = make_event_target(*h);
            event.code = code;
            event.message = std::move(message);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void post_timeout_event(const std::shared_ptr<Runtime>& rt, const std::shared_ptr<Handle>& h, std::string message)
        {
            SocketTimeoutEvent event;
            event.target = make_event_target(*h);
            event.message = std::move(message);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void post_close_event(const std::shared_ptr<Runtime>& rt, const std::shared_ptr<Handle>& h)
        {
            SocketCloseEvent event;
            event.target = make_event_target(*h);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void post_connect_event(const std::shared_ptr<Runtime>& rt, const std::shared_ptr<Handle>& h)
        {
            SocketConnectEvent event;
            event.target = make_event_target(*h);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        int handle_gc(lua_State* L)
        {
            HandleBox* box = static_cast<HandleBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<Handle> h = box->handle;
                if (h && !h->closed.exchange(true))
                {
                    std::shared_ptr<Runtime> rt = h->runtime.lock();
                    if (rt)
                    {
                        close_handle_from_owner(rt, h);
                    }
                    unref_all(L, *h);
                    if (rt)
                    {
                        rt->remove_handle(h->id, L);
                    }
                }
                box->~HandleBox();
            }
            return 0;
        }

        void handle_luau_dtor(lua_State*, void* memory)
        {
            HandleBox* box = static_cast<HandleBox*>(memory);
            std::shared_ptr<Handle> h = std::move(box->handle);
            box->~HandleBox();
            if (!h || h->closed.exchange(true))
            {
                return;
            }
            auto cleanup = [h](lua_State* L) {
                std::shared_ptr<Runtime> rt = h->runtime.lock();
                if (L != nullptr && rt)
                {
                    close_handle_from_owner(rt, h);
                }
                unref_all(L, *h);
                if (rt && L != nullptr)
                {
                    rt->remove_handle(h->id, L);
                }
            };
            if (auto rt = h->runtime.lock())
            {
                rt->defer_gc_cleanup(std::move(cleanup));
            }
            else
            {
                cleanup(nullptr);
            }
        }

        int set_handler(lua_State* L, int Handle::* slot)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int ref = lua_capture_optional_handler(L, 2);
            unref_ref(L, h.get()->*slot);
            h.get()->*slot = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int handle_on_connect(lua_State* L)
        {
            return set_handler(L, &Handle::on_connect_ref);
        }

        int handle_on_accept(lua_State* L)
        {
            return set_handler(L, &Handle::on_accept_ref);
        }

        int handle_on_data(lua_State* L)
        {
            return set_handler(L, &Handle::on_data_ref);
        }

        int handle_on_close(lua_State* L)
        {
            return set_handler(L, &Handle::on_close_ref);
        }

        int handle_on_error(lua_State* L)
        {
            return set_handler(L, &Handle::on_error_ref);
        }

        int handle_connect(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            const bool unix_client = h->kind == handle_kind::unix_socket && h->unix_client;
            if (!(h->kind == handle_kind::tcp_socket && h->tcp_client) && !unix_client)
            {
                lua_pushnil(L);
                lua_pushstring(L, "unsupported");
                return 2;
            }
            int expected = k_handle_link_disconnected;
            if (!h->link_status.compare_exchange_strong(expected, k_handle_link_connecting))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            std::shared_ptr<Runtime> rt = h->runtime.lock();
            if (!rt || rt->closed.load())
            {
                h->link_status.store(k_handle_link_disconnected);
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            h->post_transport([h, unix_client]() {
                if (unix_client)
                {
                    h->start_unix_connect();
                }
                else
                {
                    h->start_tcp_connect();
                }
            });
            lua_pushboolean(L, 1);
            return 1;
        }

        int handle_disconnect(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.load())
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            const bool unix_client = h->kind == handle_kind::unix_socket && h->unix_client;
            if (!(h->kind == handle_kind::tcp_socket && h->tcp_client) && !unix_client)
            {
                lua_pushnil(L);
                lua_pushstring(L, "unsupported");
                return 2;
            }
            int status = h->link_status.load();
            while (status == k_handle_link_connecting || status == k_handle_link_connected)
            {
                if (h->link_status.compare_exchange_weak(status, k_handle_link_disconnected))
                {
                    h->attempt_generation.fetch_add(1, std::memory_order_relaxed);
                    h->post_transport([h]() {
                        h->outbound.reset_generation();
                        h->close_transport();
                    });
                    lua_pushboolean(L, 1);
                    return 1;
                }
            }
            lua_pushboolean(L, 0);
            return 1;
        }

        int handle_status(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.load())
            {
                lua_pushstring(L, "closed");
                return 1;
            }
            if (h->kind == handle_kind::tcp_listener || h->kind == handle_kind::unix_listener)
            {
                lua_pushstring(L, "listening");
                return 1;
            }
            if (h->kind == handle_kind::udp_socket)
            {
                lua_pushstring(L, "bound");
                return 1;
            }
            if (!h->tcp_client && !h->unix_client)
            {
                lua_pushstring(L, "connected");
                return 1;
            }
            const int status = h->link_status.load();
            if (status == k_handle_link_disconnected)
            {
                lua_pushstring(L, "disconnected");
            }
            else if (status == k_handle_link_connected)
            {
                lua_pushstring(L, "connected");
            }
            else
            {
                lua_pushstring(L, "connecting");
            }
            return 1;
        }

        int handle_close(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            h->link_status.store(k_handle_link_closed);
            h->attempt_generation.fetch_add(1, std::memory_order_relaxed);
            std::shared_ptr<Runtime> rt = h->runtime.lock();
            if (rt)
            {
                close_handle_from_owner(rt, h);
                unref_all(L, *h);
                rt->remove_handle(h->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int handle_id(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            push_lua_unsigned(L, static_cast<unsigned long long>(h->id));
            return 1;
        }

        int handle_connections(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->kind != handle_kind::tcp_listener && h->kind != handle_kind::unix_listener)
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_listener");
                return 2;
            }
            std::vector<std::shared_ptr<Handle>> live;
            {
                std::lock_guard<std::mutex> lock(h->listener_connections_mutex);
                h->listener_connections.erase(
                    std::remove_if(
                        h->listener_connections.begin(), h->listener_connections.end(),
                        [](const std::weak_ptr<Handle>& item) {
                            auto child = item.lock();
                            return !child || child->closed.load();
                        }),
                    h->listener_connections.end());
                for (const auto& item : h->listener_connections)
                {
                    if (auto child = item.lock())
                    {
                        if (!child->closed.load() && child->self_ref != LUA_NOREF)
                        {
                            live.push_back(std::move(child));
                        }
                    }
                }
            }
            lua_createtable(L, static_cast<int>(live.size()), 0);
            int index = 1;
            for (const auto& child : live)
            {
                int top = lua_gettop(L);
                if (push_self_reference(L, child->self_ref))
                {
                    lua_rawseti(L, -2, index);
                    ++index;
                }
                else
                {
                    lua_settop(L, top);
                }
            }
            return 1;
        }

        int handle_send(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (h->kind != handle_kind::tcp_socket && h->kind != handle_kind::unix_socket)
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_tcp");
                return 2;
            }
            if ((h->tcp_client || h->unix_client) && h->link_status.load() != k_handle_link_connected)
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            std::string message(data, len);
            std::shared_ptr<Runtime> rt = h->runtime.lock();
            if (!rt || rt->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            h->post_transport([h, message = std::move(message)]() mutable { h->queue_write(std::move(message)); });
            lua_pushboolean(L, 1);
            return 1;
        }

        int handle_send_to(lua_State* L)
        {
            std::shared_ptr<Handle> h = check_handle(L, 1);
            if (h->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (h->kind != handle_kind::udp_socket)
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_udp");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            std::size_t hostlen = 0;
            const char* host = luaL_checklstring(L, 3, &hostlen);
            int port = check_lua_int32(L, 4);
            std::string message(data, len);
            std::string hoststr(host, hostlen);
            std::shared_ptr<Runtime> rt = h->runtime.lock();
            if (!rt || rt->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            h->post_transport([rt, h, message = std::move(message), hoststr = std::move(hoststr), port]() {
                asio::error_code ec;
                asio::ip::address address = asio::ip::make_address(hoststr, ec);
                if (ec)
                {
                    post_error_event(rt, h, "address_error", ec.message());
                    return;
                }
                auto buffer = std::make_shared<std::string>(std::move(message));
                h->udp_socket.async_send_to(
                    asio::buffer(*buffer), asio::ip::udp::endpoint(address, static_cast<unsigned short>(port)),
                    [rt, h, buffer](const asio::error_code& sendec, std::size_t) {
                        if (sendec && sendec != asio::error::operation_aborted)
                        {
                            post_error_event(rt, h, "send_error", sendec.message());
                        }
                    });
            });
            lua_pushboolean(L, 1);
            return 1;
        }
    } // namespace

    void Handle::start_tcp_connect()
    {
        if (closed.load() || !tcp_client)
        {
            return;
        }
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load())
        {
            link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
            return;
        }
        const std::uint64_t attempt = attempt_generation.fetch_add(1, std::memory_order_relaxed) + 1;
        link_status.store(k_handle_link_connecting, std::memory_order_relaxed);
        asio::error_code cleanup_ec;
        read_timer.cancel();
        write_timer.cancel();
#if SELENITE_ENABLE_TLS
        if (tls_stream)
        {
            tls_stream->lowest_layer().close(cleanup_ec);
            tls_stream.reset();
        }
#endif
        if (tcp_socket.is_open())
        {
            tcp_socket.close(cleanup_ec);
        }
        outbound.reset_generation();
        read_timed_out.store(false);
        write_timed_out.store(false);

        RawSocketOptions sockopts = load_raw_options(*this);
        sockopts.connect_timeout_ms = connect_timeout_ms;
        std::string hoststr = connect_host;
        std::string server_name_value = connect_server_name;
        int port = connect_port;
        bool tls_requested = connect_tls;
        bool verify_tls = connect_verify_tls;

        auto connect_timer = std::make_shared<asio::steady_timer>(transport_io());
        auto connect_timed_out = std::make_shared<std::atomic<bool>>(false);
        auto stop_timer = [connect_timer]() { connect_timer->cancel(); };
        if (sockopts.connect_timeout_ms > 0)
        {
            connect_timer->expires_after(std::chrono::milliseconds(sockopts.connect_timeout_ms));
            connect_timer->async_wait([rt, self, connect_timer, connect_timed_out, attempt](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt
                    || connect_timed_out->exchange(true))
                {
                    return;
                }
                post_timeout_event(rt, self, "connect timed out");
                self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                self->close_transport();
            });
        }

        auto resolver = std::make_shared<asio::ip::tcp::resolver>(transport_io());
        std::string service = std::to_string(port);
        resolver->async_resolve(
            hoststr, service,
            [rt, self, resolver, server_name_value, tls_requested, verify_tls, sockopts, connect_timer, connect_timed_out, stop_timer,
             attempt](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                stop_timer();
                if (self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt || connect_timed_out->load())
                {
                    return;
                }
                if (ec)
                {
                    self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                    post_error_event(rt, self, "dns_error", ec.message());
                    return;
                }
                auto endpoints = std::make_shared<asio::ip::tcp::resolver::results_type>(std::move(results));
                if (endpoints->empty())
                {
                    self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                    post_error_event(rt, self, "dns_error", "no endpoints");
                    return;
                }

                asio::error_code option_ec;
                self->tcp_socket.open(endpoints->begin()->endpoint().protocol(), option_ec);
                if (!option_ec)
                {
                    apply_tcp_options(self->tcp_socket, sockopts, option_ec);
                }
                if (option_ec)
                {
                    self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                    post_error_event(rt, self, "socket_error", option_ec.message());
                    return;
                }

                asio::async_connect(
                    self->tcp_socket, *endpoints,
                    [rt, self, endpoints, server_name_value, tls_requested, verify_tls, connect_timer, connect_timed_out, stop_timer,
                     attempt](const asio::error_code& connectec, const asio::ip::tcp::endpoint&) {
                        stop_timer();
                        if (self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt || connect_timed_out->load())
                        {
                            return;
                        }
                        if (connectec)
                        {
                            self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                            post_error_event(rt, self, "connect_error", connectec.message());
                            return;
                        }
#if SELENITE_ENABLE_TLS
                        if (tls_requested)
                        {
                            try
                            {
                                auto stream = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(
                                    std::move(self->tcp_socket), *self->tls_context);
                                if (!server_name_value.empty())
                                {
                                    SSL_set_tlsext_host_name(stream->native_handle(), server_name_value.c_str());
                                }
                                if (verify_tls)
                                {
                                    stream->set_verify_mode(asio::ssl::verify_peer);
                                    stream->set_verify_callback(asio::ssl::host_name_verification(server_name_value));
                                }
                                else
                                {
                                    stream->set_verify_mode(asio::ssl::verify_none);
                                }
                                self->tls_stream = std::move(stream);
                                self->tls_stream->async_handshake(asio::ssl::stream_base::client, [rt, self, attempt](const asio::error_code& hec) {
                                    if (self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt)
                                    {
                                        return;
                                    }
                                    if (hec)
                                    {
                                        self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                                        post_error_event(rt, self, "tls_error", hec.message());
                                        self->close_transport();
                                        return;
                                    }
                                    self->link_status.store(k_handle_link_connected, std::memory_order_relaxed);
                                    post_connect_event(rt, self);
                                });
                            }
                            catch (const std::exception& e)
                            {
                                self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                                post_error_event(rt, self, "tls_error", e.what());
                            }
                            return;
                        }
#endif
                        self->link_status.store(k_handle_link_connected, std::memory_order_relaxed);
                        post_connect_event(rt, self);
                    });
            });
    }

    void Handle::start_unix_connect()
    {
        if (closed.load() || !unix_client)
        {
            return;
        }
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load())
        {
            link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
            return;
        }
        const std::uint64_t attempt = attempt_generation.fetch_add(1, std::memory_order_relaxed) + 1;
        link_status.store(k_handle_link_connecting, std::memory_order_relaxed);
        asio::error_code cleanup_ec;
        read_timer.cancel();
        write_timer.cancel();
        if (unix_socket.is_open())
        {
            unix_socket.close(cleanup_ec);
        }
        outbound.reset_generation();
        read_timed_out.store(false);
        write_timed_out.store(false);

        RawSocketOptions sockopts = load_raw_options(*this);
        sockopts.connect_timeout_ms = connect_timeout_ms;
        std::string path = unix_connect_path;

        asio::local::stream_protocol::endpoint endpoint;
        try
        {
            endpoint = asio::local::stream_protocol::endpoint(path);
        }
        catch (const std::exception& e)
        {
            link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
            post_error_event(rt, self, "connect_error", e.what());
            return;
        }

        auto connect_timer = std::make_shared<asio::steady_timer>(transport_io());
        auto connect_timed_out = std::make_shared<std::atomic<bool>>(false);
        auto stop_timer = [connect_timer]() { connect_timer->cancel(); };
        if (sockopts.connect_timeout_ms > 0)
        {
            connect_timer->expires_after(std::chrono::milliseconds(sockopts.connect_timeout_ms));
            connect_timer->async_wait([rt, self, connect_timer, connect_timed_out, attempt](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt
                    || connect_timed_out->exchange(true))
                {
                    return;
                }
                post_timeout_event(rt, self, "connect timed out");
                self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                self->close_transport();
            });
        }

        self->unix_socket.open(asio::local::stream_protocol(), cleanup_ec);
        if (!cleanup_ec)
        {
            apply_unix_options(self->unix_socket, sockopts, cleanup_ec);
        }
        if (cleanup_ec)
        {
            stop_timer();
            self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
            post_error_event(rt, self, "socket_error", cleanup_ec.message());
            return;
        }

        self->unix_socket.async_connect(endpoint, [rt, self, connect_timer, connect_timed_out, stop_timer, attempt](const asio::error_code& ec) {
            stop_timer();
            if (self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt || connect_timed_out->load())
            {
                return;
            }
            if (ec)
            {
                self->link_status.store(k_handle_link_disconnected, std::memory_order_relaxed);
                post_error_event(rt, self, "connect_error", ec.message());
                return;
            }
            self->link_status.store(k_handle_link_connected, std::memory_order_relaxed);
            post_connect_event(rt, self);
        });
    }

    void push_handle_userdata(lua_State* L, const std::shared_ptr<Handle>& h, bool weak)
    {
        void* memory = new_userdata_box<HandleBox>(L, &handle_luau_dtor);
        new (memory) HandleBox{ h };
        lua_getfield(L, LUA_REGISTRYINDEX, "selenite.raw.handle");
        lua_setmetatable(L, -2);
        h->self_ref = register_self_reference(L, -1, weak);
    }

    std::shared_ptr<Handle> check_handle(lua_State* L, int index)
    {
        HandleBox* box = static_cast<HandleBox*>(luaL_checkudata(L, index, "selenite.raw.handle"));
        return box->handle;
    }

    int handle_index(lua_State* L)
    {
        const char* key = lua_tolstring(L, 2, nullptr);
        lua_CFunction fn = nullptr;
        if (key != nullptr)
        {
            if (std::strcmp(key, "send") == 0)
                fn = &handle_send;
            else if (std::strcmp(key, "send_to") == 0)
                fn = &handle_send_to;
            else if (std::strcmp(key, "connect") == 0)
                fn = &handle_connect;
            else if (std::strcmp(key, "disconnect") == 0)
                fn = &handle_disconnect;
            else if (std::strcmp(key, "status") == 0)
                fn = &handle_status;
            else if (std::strcmp(key, "close") == 0)
                fn = &handle_close;
            else if (std::strcmp(key, "id") == 0)
                fn = &handle_id;
            else if (std::strcmp(key, "connections") == 0)
                fn = &handle_connections;
            else if (std::strcmp(key, "on_connect") == 0)
                fn = &handle_on_connect;
            else if (std::strcmp(key, "on_accept") == 0)
                fn = &handle_on_accept;
            else if (std::strcmp(key, "on_data") == 0)
                fn = &handle_on_data;
            else if (std::strcmp(key, "on_close") == 0)
                fn = &handle_on_close;
            else if (std::strcmp(key, "on_error") == 0)
                fn = &handle_on_error;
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

    void raw_setup_metatable(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.raw.handle") != 0)
        {
            lua_pushcclosure(L, &handle_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &handle_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    void Handle::queue_write(std::string message)
    {
        if (closed.load())
        {
            return;
        }
#if SELENITE_ENABLE_TLS
        if (using_tls && !tls_stream)
        {
            if (auto rt = runtime.lock())
            {
                post_error_event(rt, shared_from_this(), "tls_error", "tls handshake not complete");
            }
            return;
        }
#endif
        outbound.append_owned(std::move(message));
        if (!outbound.in_flight())
        {
            do_write();
        }
    }

    void Handle::do_write()
    {
        if (!outbound.begin_write())
        {
            return;
        }
        constexpr std::size_t kCoalesceLimit = 64 * 1024;
        const std::size_t slice = outbound.next_slice_size(kCoalesceLimit);
        const std::uint64_t generation = outbound.generation();
        auto self = shared_from_this();
        const std::uint64_t attempt = attempt_generation.load(std::memory_order_relaxed);
        if (self->write_timeout_ms > 0)
        {
            self->write_timer.expires_after(std::chrono::milliseconds(self->write_timeout_ms));
            self->write_timer.async_wait([self, attempt](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt || self->write_timed_out.load())
                {
                    return;
                }
                self->write_timed_out.store(true);
                std::shared_ptr<Runtime> rt = self->runtime.lock();
                if (rt)
                {
                    post_timeout_event(rt, self, "write timed out");
                    post_close_event(rt, self);
                }
                self->cancel_io();
            });
        }
        self->async_write(asio::buffer(self->outbound.active_data(), slice), [self, generation, attempt](const asio::error_code& ec, std::size_t n) {
            self->write_timer.cancel();
            if (self->write_timed_out.load())
            {
                self->outbound.discard_all();
                return;
            }
            if (self->attempt_generation.load(std::memory_order_relaxed) != attempt)
            {
                self->outbound.complete_write(n, generation);
                return;
            }
            if (ec)
            {
                self->outbound.discard_all();
                if (ec != asio::error::operation_aborted)
                {
                    std::shared_ptr<Runtime> rt = self->runtime.lock();
                    if (rt)
                    {
                        post_error_event(rt, self, "send_error", ec.message());
                    }
                }
                return;
            }
            if (self->outbound.complete_write(n, generation))
            {
                self->do_write();
            }
        });
    }

    void Handle::start_read()
    {
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load() || closed.load())
        {
            return;
        }
        self->post_transport([self]() { self->do_read(); });
    }

    void Handle::do_read()
    {
        auto self = shared_from_this();
        const std::uint64_t attempt = attempt_generation.load(std::memory_order_relaxed);
        if (self->read_timeout_ms > 0)
        {
            self->read_timer.expires_after(std::chrono::milliseconds(self->read_timeout_ms));
            self->read_timer.async_wait([self, attempt](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt || self->read_timed_out.load())
                {
                    return;
                }
                self->read_timed_out.store(true);
                std::shared_ptr<Runtime> rt = self->runtime.lock();
                if (rt)
                {
                    post_timeout_event(rt, self, "read timed out");
                    post_close_event(rt, self);
                }
                self->cancel_io();
            });
        }
        self->async_read_some(asio::buffer(read_buffer), [self, attempt](const asio::error_code& ec, std::size_t n) {
            self->read_timer.cancel();
            if (self->closed.load() || self->attempt_generation.load(std::memory_order_relaxed) != attempt || self->read_timed_out.load())
            {
                return;
            }
            std::shared_ptr<Runtime> rt = self->runtime.lock();
            if (!rt)
            {
                return;
            }
            if (ec)
            {
                if (ec == asio::error::operation_aborted)
                {
                    return;
                }
                if (ec != asio::error::eof)
                {
                    post_error_event(rt, self, "socket_error", ec.message());
                }
                post_close_event(rt, self);
                return;
            }
            SocketDataEvent event;
            event.target = make_event_target(*self);
            event.data.assign(self->read_buffer.data(), n);
            rt->post_event(make_stabilized_event(std::move(event)));
            self->do_read();
        });
    }

    void Handle::start_accept()
    {
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load() || closed.load())
        {
            return;
        }
        self->post_transport([self]() { self->do_accept(); });
    }

    void Handle::do_accept()
    {
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load() || self->closed.load())
        {
            return;
        }
        RuntimeIoShard* child_shard = rt->io_pool.choose_shard();
        if (child_shard == nullptr)
        {
            post_error_event(rt, self, "accept_error", "io pool unavailable");
            return;
        }
        asio::io_context& child_io = child_shard->io;
        RawSocketOptions inherited = load_raw_options(*self);
#if SELENITE_ENABLE_TLS
        const bool using_tls = self->using_tls;
        std::shared_ptr<asio::ssl::context> tls_context = self->tls_context;
#endif
        auto continue_accept = [self, rt]() {
            if (!self->closed.load() && !rt->closed.load())
            {
                self->post_transport([self]() {
                    if (!self->closed.load())
                    {
                        self->do_accept();
                    }
                });
            }
        };
        acceptor.async_accept(
            child_io,
            asio::bind_executor(
                child_io.get_executor(),
                [self, rt, child_shard, inherited, continue_accept
#if SELENITE_ENABLE_TLS
                 ,
                 using_tls, tls_context
#endif
        ](const asio::error_code& ec, asio::ip::tcp::socket sock) {
                    std::shared_ptr<Runtime> locked = self->runtime.lock();
                    if (!locked)
                    {
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        return;
                    }
                    if (ec)
                    {
                        if (ec == asio::error::operation_aborted || self->closed.load() || locked->closed.load())
                        {
                            return;
                        }
                        post_error_event(locked, self, "accept_error", ec.message());
                        continue_accept();
                        return;
                    }
                    if (self->closed.load() || locked->closed.load())
                    {
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        return;
                    }
                    auto deliver = [self, locked](const std::shared_ptr<Handle>& child) {
                        SocketAcceptEvent event;
                        event.target = make_event_target(*self);
                        event.child = make_event_target(*child);
                        locked->post_event(make_stabilized_event(std::move(event)));
                    };
                    asio::error_code option_ec;
                    if (!apply_tcp_options(sock, inherited, option_ec))
                    {
                        post_error_event(locked, self, "socket_error", option_ec.message());
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        continue_accept();
                        return;
                    }
#if SELENITE_ENABLE_TLS
                    if (using_tls && tls_context)
                    {
                        try
                        {
                            auto stream = std::make_shared<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(sock), *tls_context);
                            stream->async_handshake(
                                asio::ssl::stream_base::server,
                                [self, locked, child_shard, stream, inherited, tls_context, deliver](const asio::error_code& hec) {
                                    if (hec)
                                    {
                                        if (!self->closed.load() && !locked->closed.load())
                                        {
                                            post_error_event(locked, self, "tls_error", hec.message());
                                        }
                                        return;
                                    }
                                    if (locked->closed.load())
                                    {
                                        asio::error_code ignored;
                                        stream->lowest_layer().close(ignored);
                                        return;
                                    }
                                    std::shared_ptr<Handle> child = make_handle_on_shard(*locked, handle_kind::tcp_socket, *child_shard);
                                    if (!child)
                                    {
                                        asio::error_code ignored;
                                        stream->lowest_layer().close(ignored);
                                        return;
                                    }
                                    child->using_tls = true;
                                    child->tls_context = tls_context;
                                    store_raw_options(inherited, *child);
                                    child->tls_stream = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(*stream));
                                    track_listener_child(self, child);
                                    deliver(child);
                                });
                            continue_accept();
                        }
                        catch (const std::exception& exception)
                        {
                            post_error_event(locked, self, "tls_error", exception.what());
                            asio::error_code ignored;
                            if (sock.is_open())
                            {
                                sock.close(ignored);
                            }
                            continue_accept();
                        }
                        return;
                    }
#endif
                    std::shared_ptr<Handle> child = make_handle_on_shard(*locked, handle_kind::tcp_socket, *child_shard);
                    if (!child)
                    {
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        return;
                    }
                    store_raw_options(inherited, *child);
                    child->tcp_socket = std::move(sock);
                    track_listener_child(self, child);
                    deliver(child);
                    continue_accept();
                }));
    }

    void Handle::do_unix_accept()
    {
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load() || self->closed.load())
        {
            return;
        }
        RuntimeIoShard* child_shard = rt->io_pool.choose_shard();
        if (child_shard == nullptr)
        {
            post_error_event(rt, self, "accept_error", "io pool unavailable");
            return;
        }
        asio::io_context& child_io = child_shard->io;
        RawSocketOptions inherited = load_raw_options(*self);
        auto continue_accept = [self, rt]() {
            if (!self->closed.load() && !rt->closed.load())
            {
                self->post_transport([self]() {
                    if (!self->closed.load())
                    {
                        self->do_unix_accept();
                    }
                });
            }
        };
        unix_acceptor.async_accept(
            child_io,
            asio::bind_executor(
                child_io.get_executor(),
                [self, rt, child_shard, inherited, continue_accept](const asio::error_code& ec, asio::local::stream_protocol::socket sock) {
                    std::shared_ptr<Runtime> locked = self->runtime.lock();
                    if (!locked)
                    {
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        return;
                    }
                    if (ec)
                    {
                        if (ec == asio::error::operation_aborted || self->closed.load() || locked->closed.load())
                        {
                            return;
                        }
                        post_error_event(locked, self, "accept_error", ec.message());
                        continue_accept();
                        return;
                    }
                    if (self->closed.load() || locked->closed.load())
                    {
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        return;
                    }
                    asio::error_code option_ec;
                    if (!apply_unix_options(sock, inherited, option_ec))
                    {
                        post_error_event(locked, self, "socket_error", option_ec.message());
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        continue_accept();
                        return;
                    }
                    std::shared_ptr<Handle> child = make_handle_on_shard(*locked, handle_kind::unix_socket, *child_shard);
                    if (!child)
                    {
                        asio::error_code ignored;
                        if (sock.is_open())
                        {
                            sock.close(ignored);
                        }
                        return;
                    }
                    store_raw_options(inherited, *child);
                    child->unix_socket = std::move(sock);
                    track_listener_child(self, child);
                    SocketAcceptEvent event;
                    event.target = make_event_target(*self);
                    event.child = make_event_target(*child);
                    locked->post_event(make_stabilized_event(std::move(event)));
                    continue_accept();
                }));
    }

    void Handle::start_receive()
    {
        auto self = shared_from_this();
        std::shared_ptr<Runtime> rt = runtime.lock();
        if (!rt || rt->closed.load() || closed.load())
        {
            return;
        }
        self->post_transport([self]() { self->do_receive(); });
    }

    void Handle::do_receive()
    {
        auto self = shared_from_this();
        if (self->read_timeout_ms > 0)
        {
            self->read_timer.expires_after(std::chrono::milliseconds(self->read_timeout_ms));
            self->read_timer.async_wait([self](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->read_timed_out.load())
                {
                    return;
                }
                self->read_timed_out.store(true);
                std::shared_ptr<Runtime> rt = self->runtime.lock();
                if (rt)
                {
                    post_timeout_event(rt, self, "read timed out");
                    post_close_event(rt, self);
                }
                self->cancel_io();
            });
        }
        udp_socket.async_receive_from(asio::buffer(read_buffer), udp_last_peer, [self](const asio::error_code& ec, std::size_t n) {
            self->read_timer.cancel();
            if (self->read_timed_out.load())
            {
                return;
            }
            std::shared_ptr<Runtime> rt = self->runtime.lock();
            if (!rt)
            {
                return;
            }
            if (ec)
            {
                if (ec == asio::error::operation_aborted || self->closed.load())
                {
                    return;
                }
                post_error_event(rt, self, "socket_error", ec.message());
                self->do_receive();
                return;
            }
            SocketDataEvent event;
            event.target = make_event_target(*self);
            event.data.assign(self->read_buffer.data(), n);
            event.has_peer = true;
            event.peer_host = self->udp_last_peer.address().to_string();
            event.peer_port = self->udp_last_peer.port();
            rt->post_event(make_stabilized_event(std::move(event)));
            self->do_receive();
        });
    }

    int raw_tcp_connect(lua_State* L)
    {
        std::size_t hostlen = 0;
        const char* host = luaL_checklstring(L, 1, &hostlen);
        int port = check_lua_int32(L, 2);
        int handlers = 3;
        int options = lua_istable(L, 4) ? 4 : 3;
        RawSocketOptions sockopts;
        if (!parse_raw_options(L, options, sockopts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool tls_requested = table_bool(L, options, "tls", false);
        bool verify_tls = table_bool(L, options, "verify_tls", true);
        std::string server_name;
        std::string ca_pem;
        std::string cert_pem;
        std::string key_pem;
        table_string(L, options, "server_name", server_name);
        table_string(L, options, "ca_pem", ca_pem);
        table_string(L, options, "cert_pem", cert_pem);
        table_string(L, options, "key_pem", key_pem);
        std::vector<std::string> alpn_protocols;
        lua_getfield(L, options, "alpn_protocols");
        if (!lua_isnil(L, -1))
        {
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
#if LUA_VERSION_NUM >= 502
            std::size_t alpn_count = static_cast<std::size_t>(lua_rawlen(L, -1));
#else
            std::size_t alpn_count = static_cast<std::size_t>(lua_objlen(L, -1));
#endif
            for (std::size_t i = 1; i <= alpn_count; ++i)
            {
                lua_rawgeti(L, -1, static_cast<int>(i));
                if (!lua_isstring(L, -1))
                {
                    lua_pop(L, 2);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                alpn_protocols.emplace_back(value, len);
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
        if (alpn_protocols.size() > 255)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if ((!ca_pem.empty() || !cert_pem.empty() || !key_pem.empty() || !alpn_protocols.empty())
            && (!tls_requested || cert_pem.empty() != key_pem.empty()))
        {
            lua_pushnil(L);
            lua_pushstring(L, "tls_config");
            return 2;
        }

#if !SELENITE_ENABLE_TLS
        if (tls_requested)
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

#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context;
        if (tls_requested)
        {
            std::string tls_error;
            tls_context = rt->tls_context_cache ? rt->tls_context_cache->get(verify_tls, ca_pem, cert_pem, key_pem, tls_error, alpn_protocols)
                                                : make_client_tls_context(verify_tls, ca_pem, cert_pem, key_pem, tls_error, alpn_protocols);
            if (!tls_context)
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
        }
        std::fill(key_pem.begin(), key_pem.end(), '\0');
#endif

        std::shared_ptr<Handle> h = make_handle(*rt, handle_kind::tcp_socket);
        if (!h)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        h->using_tls = tls_requested;
        store_raw_options(sockopts, *h);
#if SELENITE_ENABLE_TLS
        h->tls_context = std::move(tls_context);
#endif
        h->on_connect_ref = take_handler(L, handlers, "on_connect");
        h->on_data_ref = take_handler(L, handlers, "on_data");
        h->on_close_ref = take_handler(L, handlers, "on_close");
        h->on_error_ref = take_handler(L, handlers, "on_error");
        push_handle_userdata(L, h);

        std::string hoststr(host, hostlen);
        if (server_name.empty())
        {
            server_name = hoststr;
        }
        h->tcp_client = true;
        h->connect_host = hoststr;
        h->connect_port = port;
        h->connect_tls = tls_requested;
        h->connect_verify_tls = verify_tls;
        h->connect_server_name = std::move(server_name);
        h->connect_timeout_ms = sockopts.connect_timeout_ms;
        h->post_transport([h]() { h->start_tcp_connect(); });
        return 1;
    }

    int raw_tcp_listen(lua_State* L)
    {
        std::size_t hostlen = 0;
        const char* host = luaL_checklstring(L, 1, &hostlen);
        int port = check_lua_int32(L, 2);
        int handlers = 3;
        int options = lua_istable(L, 4) ? 4 : 3;
        RawSocketOptions sockopts;
        if (!parse_raw_options(L, options, sockopts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool tls_requested = table_bool(L, options, "tls", false);

#if !SELENITE_ENABLE_TLS
        if (tls_requested)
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

        std::string hoststr(host, hostlen);
        if (hoststr.empty())
        {
            hoststr = "127.0.0.1";
        }
        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("raw_tcp", hoststr, static_cast<uint16_t>(port));
            if (rt->push_existing_handle_endpoint(L, endpoint))
            {
                return 1;
            }
        }

#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> tls_context;
        if (tls_requested)
        {
            std::string cert_pem;
            std::string key_pem;
            table_string(L, options, "cert_pem", cert_pem);
            table_string(L, options, "key_pem", key_pem);
            if (cert_pem.empty() || key_pem.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
            try
            {
                tls_context = make_server_context(cert_pem, key_pem);
            }
            catch (const std::exception&)
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
        }
#endif

        std::shared_ptr<Handle> h = make_handle(*rt, handle_kind::tcp_listener);
        if (!h)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        h->using_tls = tls_requested;
        store_raw_options(sockopts, *h);
#if SELENITE_ENABLE_TLS
        h->tls_context = std::move(tls_context);
#endif
        h->on_accept_ref = take_handler(L, handlers, "on_accept");
        h->on_close_ref = take_handler(L, handlers, "on_close");
        h->on_error_ref = take_handler(L, handlers, "on_error");
        push_handle_userdata(L, h);
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_handle_endpoint(endpoint, h, luaL_ref(L, LUA_REGISTRYINDEX));
        }

        h->post_transport([rt, h, hoststr = std::move(hoststr), port, backlog = sockopts.backlog, endpoint = std::move(endpoint)]() {
            if (h->closed.load())
            {
                rt->release_endpoint_async(endpoint, h->id);
                return;
            }
            asio::error_code ec;
            asio::ip::address address = asio::ip::make_address(hoststr, ec);
            if (ec)
            {
                rt->release_endpoint_async(endpoint, h->id);
                post_error_event(rt, h, "bind_error", ec.message());
                return;
            }
            h->acceptor.open(address.is_v6() ? asio::ip::tcp::v6() : asio::ip::tcp::v4(), ec);
            if (!ec)
            {
                h->acceptor.set_option(asio::socket_base::reuse_address(true), ec);
            }
            if (!ec)
            {
                h->acceptor.bind(asio::ip::tcp::endpoint(address, static_cast<unsigned short>(port)), ec);
            }
            if (!ec)
            {
                const int effective_backlog = backlog > 0 ? backlog : asio::socket_base::max_listen_connections;
                h->acceptor.listen(effective_backlog, ec);
            }
            if (ec)
            {
                rt->release_endpoint_async(endpoint, h->id);
                post_error_event(rt, h, "bind_error", ec.message());
                return;
            }
            h->do_accept();
        });
        return 1;
    }

    int raw_udp_bind(lua_State* L)
    {
        std::size_t hostlen = 0;
        const char* host = luaL_checklstring(L, 1, &hostlen);
        int port = check_lua_int32(L, 2);
        int handlers = 3;
        int options = lua_istable(L, 4) ? 4 : 3;
        RawSocketOptions sockopts;
        if (!parse_raw_options(L, options, sockopts))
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

        std::string hoststr(host, hostlen);
        if (hoststr.empty())
        {
            hoststr = "127.0.0.1";
        }
        std::string endpoint;
        if (port > 0 && port <= 65535)
        {
            endpoint = make_endpoint_key("raw_udp", hoststr, static_cast<uint16_t>(port));
            if (rt->push_existing_handle_endpoint(L, endpoint))
            {
                return 1;
            }
        }

        std::shared_ptr<Handle> h = make_handle(*rt, handle_kind::udp_socket);
        if (!h)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        store_raw_options(sockopts, *h);
        h->on_data_ref = take_handler(L, handlers, "on_data");
        h->on_close_ref = take_handler(L, handlers, "on_close");
        h->on_error_ref = take_handler(L, handlers, "on_error");
        push_handle_userdata(L, h);
        if (!endpoint.empty())
        {
            lua_pushvalue(L, -1);
            rt->register_handle_endpoint(endpoint, h, luaL_ref(L, LUA_REGISTRYINDEX));
        }

        h->post_transport([rt, h, hoststr = std::move(hoststr), port, sockopts, endpoint = std::move(endpoint)]() {
            if (h->closed.load())
            {
                rt->release_endpoint_async(endpoint, h->id);
                return;
            }
            asio::error_code ec;
            asio::ip::address address = asio::ip::make_address(hoststr, ec);
            if (ec)
            {
                rt->release_endpoint_async(endpoint, h->id);
                post_error_event(rt, h, "bind_error", ec.message());
                return;
            }
            h->udp_socket.open(address.is_v6() ? asio::ip::udp::v6() : asio::ip::udp::v4(), ec);
            if (!ec)
            {
                apply_udp_options(h->udp_socket, sockopts, ec);
            }
            if (!ec)
            {
                h->udp_socket.bind(asio::ip::udp::endpoint(address, static_cast<unsigned short>(port)), ec);
            }
            if (ec)
            {
                rt->release_endpoint_async(endpoint, h->id);
                post_error_event(rt, h, "bind_error", ec.message());
                return;
            }
            h->do_receive();
        });
        return 1;
    }

    int raw_unix_connect(lua_State* L)
    {
        std::size_t pathlen = 0;
        const char* path = luaL_checklstring(L, 1, &pathlen);
        int handlers = 2;
        int options = lua_istable(L, 3) ? 3 : 2;
        RawSocketOptions sockopts;
        if (!parse_raw_options(L, options, sockopts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (table_bool(L, options, "tls", false))
        {
            lua_pushnil(L);
            lua_pushstring(L, "unsupported");
            return 2;
        }
        std::string pathstr(path, pathlen);
        if (!valid_unix_path(pathstr))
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

        std::shared_ptr<Handle> h = make_handle(*rt, handle_kind::unix_socket);
        if (!h)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        store_raw_options(sockopts, *h);
        h->on_connect_ref = take_handler(L, handlers, "on_connect");
        h->on_data_ref = take_handler(L, handlers, "on_data");
        h->on_close_ref = take_handler(L, handlers, "on_close");
        h->on_error_ref = take_handler(L, handlers, "on_error");
        push_handle_userdata(L, h);

        h->unix_client = true;
        h->unix_connect_path = std::move(pathstr);
        h->connect_timeout_ms = sockopts.connect_timeout_ms;
        h->post_transport([h]() { h->start_unix_connect(); });
        return 1;
    }

    int raw_unix_listen(lua_State* L)
    {
        std::size_t pathlen = 0;
        const char* path = luaL_checklstring(L, 1, &pathlen);
        int handlers = 2;
        int options = lua_istable(L, 3) ? 3 : 2;
        RawSocketOptions sockopts;
        if (!parse_raw_options(L, options, sockopts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (table_bool(L, options, "tls", false))
        {
            lua_pushnil(L);
            lua_pushstring(L, "unsupported");
            return 2;
        }
        std::string pathstr(path, pathlen);
        if (!valid_unix_path(pathstr))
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

        std::string endpoint = make_unix_endpoint_key("raw_unix", pathstr);
        if (rt->push_existing_handle_endpoint(L, endpoint))
        {
            return 1;
        }

        std::shared_ptr<Handle> h = make_handle(*rt, handle_kind::unix_listener);
        if (!h)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        store_raw_options(sockopts, *h);
        h->on_accept_ref = take_handler(L, handlers, "on_accept");
        h->on_close_ref = take_handler(L, handlers, "on_close");
        h->on_error_ref = take_handler(L, handlers, "on_error");
        push_handle_userdata(L, h);
        lua_pushvalue(L, -1);
        rt->register_handle_endpoint(endpoint, h, luaL_ref(L, LUA_REGISTRYINDEX));

        h->post_transport([rt, h, pathstr = std::move(pathstr), backlog = sockopts.backlog, endpoint = std::move(endpoint)]() {
            if (h->closed.load())
            {
                rt->release_endpoint_async(endpoint, h->id);
                return;
            }
            asio::error_code ec;
            asio::local::stream_protocol::endpoint local_endpoint;
            try
            {
                local_endpoint = asio::local::stream_protocol::endpoint(pathstr);
            }
            catch (const std::exception& e)
            {
                rt->release_endpoint_async(endpoint, h->id);
                post_error_event(rt, h, "bind_error", e.what());
                return;
            }
            h->unix_acceptor.open(asio::local::stream_protocol(), ec);
            if (!ec)
            {
                h->unix_acceptor.bind(local_endpoint, ec);
                if (!ec)
                {
                    h->unix_bound = true;
                    h->unix_bound_path = pathstr;
                }
            }
            if (!ec)
            {
                const int effective_backlog = backlog > 0 ? backlog : asio::socket_base::max_listen_connections;
                h->unix_acceptor.listen(effective_backlog, ec);
            }
            if (ec)
            {
                h->close_transport();
                rt->release_endpoint_async(endpoint, h->id);
                post_error_event(rt, h, "bind_error", ec.message());
                return;
            }
            h->do_unix_accept();
        });
        return 1;
    }
} // namespace selenite
