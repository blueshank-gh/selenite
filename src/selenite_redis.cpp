#include "selenite_redis.hpp"
#include "selenite_redis_internal.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

namespace selenite
{
    using namespace lua_util;

    namespace redis_detail
    {
        struct RedisClientState;
        struct RedisRequest;
        struct RedisSubscription;

        constexpr int k_redis_link_connecting = 0;
        constexpr int k_redis_link_connected = 1;
        constexpr int k_redis_link_closed = 2;
        constexpr int k_redis_link_disconnected = 3;

        struct RedisAuxGuard
        {
            std::weak_ptr<Runtime> runtime;
            std::uint64_t id = 0;

            ~RedisAuxGuard()
            {
                if (auto rt = runtime.lock())
                {
                    rt->remove_aux_handle(id);
                }
            }
        };

        void dispatch_request_completion(lua_State* L, const std::shared_ptr<RedisRequest>& request);

        bool resp_scalar_string(const RespValue& value, std::string& out)
        {
            if (value.kind == RespKind::simple_string || value.kind == RespKind::bulk_string)
            {
                out = value.str;
                return true;
            }
            return false;
        }

        struct RedisRequest : AuxHandle, std::enable_shared_from_this<RedisRequest>
        {
            struct Completion
            {
                enum class Kind
                {
                    none,
                    response,
                    error
                };

                Kind kind = Kind::none;
                bool resumed = false;
                RespValue value;
                std::string error_code;
                std::string error_message;
                std::string redis_code;
            };

            std::weak_ptr<RedisClientState> client;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            std::mutex mutex;
            Completion completion;
            std::atomic<bool> finished{ false };
            std::uint64_t deadline_ns = 0;

            void settle_response(RespValue value)
            {
                if (finished.exchange(true))
                {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    completion.kind = Completion::Kind::response;
                    completion.value = std::move(value);
                }
                if (auto rt = runtime.lock())
                {
                    if (!rt->closed.load())
                    {
                        RedisRequestCompletionEvent event;
                        event.target = make_event_target(*this);
                        rt->post_completion_event(make_stabilized_event(std::move(event)));
                    }
                }
            }

            void settle_error(const std::string& code, const std::string& message, const std::string& redis_code = std::string())
            {
                if (finished.exchange(true))
                {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    completion.kind = Completion::Kind::error;
                    completion.error_code = code;
                    completion.error_message = message;
                    completion.redis_code = redis_code;
                }
                if (auto rt = runtime.lock())
                {
                    if (!rt->closed.load())
                    {
                        RedisRequestCompletionEvent event;
                        event.target = make_event_target(*this);
                        rt->post_completion_event(make_stabilized_event(std::move(event)));
                    }
                }
            }

            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>&, EventPayload&, lua_State*) override;
        };

        struct RedisSubscription : AuxHandle, std::enable_shared_from_this<RedisSubscription>
        {
            explicit RedisSubscription(RuntimeIoBinding io_binding)
                : binding(std::move(io_binding))
                , connect_timer(binding.io())
                , reconnect_timer(binding.io())
            {
            }

            ~RedisSubscription() override
            {
                io_closed.store(true);
                close_socket();
            }

            std::weak_ptr<RedisClientState> client;
            std::string host;
            int port = 0;
            bool tls = false;
            std::string server_name;
            bool verify_tls = true;
            RedisHandshakeConfig handshake_config;
            std::size_t max_reply_bytes = k_redis_default_max_reply_bytes;
            std::size_t max_bulk_bytes = k_redis_default_max_bulk_bytes;
            std::size_t max_array_length = k_redis_default_max_array_length;
            long connect_timeout_ms = k_redis_default_connect_timeout_ms;
            bool reconnect_enabled = true;
            long reconnect_delay_ms = k_redis_default_reconnect_delay_ms;
            long max_reconnect_attempts = 0;
            long reconnect_jitter_ms = 0;
            long reconnect_attempts = 0;
            bool reconnecting = false;
            bool ever_connected = false;
            bool pattern = false;
            std::string channel;
            int on_message_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::atomic<bool> connected{ false };
            std::atomic<bool> io_closed{ false };
            std::atomic<bool> terminating{ false };
            std::atomic<std::uint64_t> connect_generation{ 0 };
            std::atomic<int> link_status{ 0 };

            RuntimeIoBinding binding;
            std::shared_ptr<SocketStream> stream;
            asio::steady_timer connect_timer;
            asio::steady_timer reconnect_timer;
            std::array<char, k_redis_read_buffer> read_buffer{};
            InboundBuffer inbound;
            RespFrameScanner scanner;
            OutboundBuffer outbound;
            bool handshake_complete = false;
            bool subscribed = false;
            RedisHandshake handshake;
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            std::shared_ptr<ClientTlsSession> tls_session = std::make_shared<ClientTlsSession>();
#endif

            void start_connect();
            void after_tcp_connect(asio::ip::tcp::socket socket);
            void begin_protocol();
            void advance_handshake();
            void finish_connect();
            void start_read();
            void do_read();
            bool process_incoming();
            bool handle_value(RespValue& value);
            void queue_raw(std::string data);
            void do_write();
            void close_socket();
            void shutdown_on_io();
            void manual_disconnect();
            void start_manual_connect();
            bool request_connect();
            bool request_disconnect();
            void terminate(const char* code, const std::string& message, bool notify_error, bool retryable = true);
            bool schedule_reconnect(const char* code);
            void start_reconnect();
            void post_error(const std::string& code, const std::string& message);
            void post_message(const std::string& channel_value, const std::string& payload, const std::string& pattern_value, bool has_pattern);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>&, EventPayload&, lua_State*) override;
            void shutdown(lua_State* L);
        };

        struct RedisClientState : AuxHandle, std::enable_shared_from_this<RedisClientState>
        {
            explicit RedisClientState(RuntimeIoBinding io_binding)
                : binding(std::move(io_binding))
                , connect_timer(binding.io())
                , reconnect_timer(binding.io())
                , command_timer(binding.io())
            {
            }

            ~RedisClientState() override
            {
                io_closed.store(true);
                close_socket();
                command_timer.cancel();
                outbound.discard_all();
                inbound.clear();
                scanner.reset();
                pending_requests.clear();
            }

            std::string host;
            int port = 0;
            bool tls = false;
            std::string server_name;
            bool verify_tls = true;
            RedisHandshakeConfig handshake_config;
            std::size_t max_reply_bytes = k_redis_default_max_reply_bytes;
            std::size_t max_bulk_bytes = k_redis_default_max_bulk_bytes;
            std::size_t max_array_length = k_redis_default_max_array_length;
            long connect_timeout_ms = k_redis_default_connect_timeout_ms;
            long command_timeout_ms = k_redis_default_command_timeout_ms;
            bool reconnect_enabled = true;
            long reconnect_delay_ms = k_redis_default_reconnect_delay_ms;
            long max_reconnect_attempts = 0;
            long reconnect_jitter_ms = 0;
            long reconnect_attempts = 0;
            bool reconnecting = false;
            bool ever_connected = false;

            int on_connect_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::atomic<bool> connected{ false };
            std::atomic<bool> io_closed{ false };
            std::atomic<bool> terminating{ false };
            std::atomic<std::uint64_t> connect_generation{ 0 };
            std::atomic<int> link_status{ 0 };
            std::atomic<std::size_t> pending_count{ 0 };
            std::atomic<int> active_protocol{ 2 };

            bool handshake_complete = false;
            RedisHandshake handshake;
            RuntimeIoBinding binding;
            std::shared_ptr<SocketStream> stream;
            asio::steady_timer connect_timer;
            asio::steady_timer reconnect_timer;
            asio::steady_timer command_timer;
            std::uint64_t command_timer_deadline_ns = 0;
            std::array<char, k_redis_read_buffer> read_buffer{};
            InboundBuffer inbound;
            RespFrameScanner scanner;
            OutboundBuffer outbound;
            std::deque<std::weak_ptr<RedisRequest>> pending_requests;
            std::vector<std::weak_ptr<RedisSubscription>> subscriptions;
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            std::shared_ptr<ClientTlsSession> tls_session = std::make_shared<ClientTlsSession>();
#endif

            void start_connect();
            void after_tcp_connect(asio::ip::tcp::socket socket);
            void begin_protocol();
            void advance_handshake();
            void finish_connect();
            void start_read();
            void do_read();
            bool process_incoming();
            bool handle_value(RespValue& value);
            void queue_raw(std::string data);
            void do_write();
            void close_socket();
            void shutdown_on_io();
            void manual_disconnect();
            void start_manual_connect();
            bool request_connect();
            bool request_disconnect();
            void terminate(const char* code, const std::string& message, bool notify_disconnect, bool retryable = true);
            bool schedule_reconnect(const char* code);
            void start_reconnect();
            void post_error(const std::string& code, const std::string& message);
            void post_disconnect(const std::string& code, const std::string& message);
            void post_connect();
            void post_reconnect();
            void fail_pending_requests(const std::string& code, const std::string& message);
            void arm_command_timer(std::uint64_t deadline_ns);
            void on_command_timer();
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>&, EventPayload&, lua_State*) override;
        };

        void RedisRequest::stop_transport()
        {
            finished.store(true);
        }

        void RedisRequest::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_response_ref);
            unref_ref(L, on_error_ref);
        }

        bool RedisRequest::dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<RedisRequestCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_request_completion(L, std::static_pointer_cast<RedisRequest>(self));
            return true;
        }

        void dispatch_request_completion(lua_State* L, const std::shared_ptr<RedisRequest>& request)
        {
            RedisAuxGuard aux_guard{ request->runtime, request->id };
            auto cleanup = [&]() {
                unref_ref(L, request->on_response_ref);
                unref_ref(L, request->on_error_ref);
            };
            if (request->closed.load())
            {
                cleanup();
                return;
            }
            RedisRequest::Completion completion;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                completion = request->completion;
            }
            if (completion.kind == RedisRequest::Completion::Kind::none)
            {
                cleanup();
                return;
            }
            if (completion.kind == RedisRequest::Completion::Kind::response)
            {
                if (request->on_response_ref != LUA_NOREF && request->on_response_ref != LUA_REFNIL)
                {
                    int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                    push_resp_value(L, completion.value);
                    pcall_callback(L, 1, 0, "redis request response");
                    lua_settop(L, top);
                }
                cleanup();
                return;
            }
            if (request->on_error_ref != LUA_NOREF && request->on_error_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_error_ref);
                push_redis_error(L, completion.error_code, completion.error_message, request->id, completion.redis_code);
                pcall_callback(L, 1, 0, "redis request error");
                lua_settop(L, top);
            }
            else if (request->on_response_ref != LUA_NOREF && request->on_response_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                lua_pushnil(L);
                push_redis_error(L, completion.error_code, completion.error_message, request->id, completion.redis_code);
                pcall_callback(L, 2, 0, "redis request");
                lua_settop(L, top);
            }
            cleanup();
        }

        void RedisClientState::post_error(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            RedisClientErrorEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void RedisClientState::post_disconnect(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            RedisClientDisconnectEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void RedisClientState::post_connect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            RedisClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = false;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void RedisClientState::post_reconnect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            RedisClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = true;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        bool RedisClientState::dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<RedisClientState> client = std::static_pointer_cast<RedisClientState>(self);
            if (auto* event = std::get_if<RedisClientErrorEvent>(&payload))
            {
                invoke_aux_self(L, self, client->on_error_ref, [&](lua_State* L) {
                    push_redis_error(L, event->code, event->message, client->id);
                    return 1;
                });
                return true;
            }
            if (std::holds_alternative<RedisClientConnectEvent>(payload))
            {
                auto* event = std::get_if<RedisClientConnectEvent>(&payload);
                invoke_aux_self(L, self, event->reconnect ? client->on_reconnect_ref : client->on_connect_ref, nullptr);
                return true;
            }
            if (auto* event = std::get_if<RedisClientDisconnectEvent>(&payload))
            {
                invoke_aux_self(L, self, client->on_disconnect_ref, [&](lua_State* L) {
                    push_redis_error(L, event->code, event->message, client->id);
                    return 1;
                });
                return true;
            }
            return false;
        }

        void RedisClientState::arm_command_timer(std::uint64_t deadline_ns)
        {
            if (deadline_ns == 0)
            {
                command_timer_deadline_ns = 0;
                command_timer.cancel();
                return;
            }
            if (command_timer_deadline_ns != 0 && command_timer_deadline_ns <= deadline_ns)
            {
                return;
            }
            command_timer_deadline_ns = deadline_ns;
            const std::uint64_t now_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            const std::chrono::nanoseconds delay(deadline_ns > now_ns ? deadline_ns - now_ns : 0);
            command_timer.expires_after(delay);
            auto self = shared_from_this();
            command_timer.async_wait([self](const asio::error_code& ec) {
                if (ec)
                {
                    return;
                }
                self->on_command_timer();
            });
        }

        void RedisClientState::on_command_timer()
        {
            command_timer_deadline_ns = 0;
            if (io_closed.load() || closed.load() || !connected.load())
            {
                return;
            }
            const std::uint64_t now_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            std::vector<std::shared_ptr<RedisRequest>> expired;
            std::uint64_t next_deadline_ns = 0;
            for (const auto& weak : pending_requests)
            {
                auto request = weak.lock();
                if (!request || request->finished.load() || request->deadline_ns == 0)
                {
                    continue;
                }
                if (request->deadline_ns <= now_ns)
                {
                    expired.push_back(std::move(request));
                }
                else if (next_deadline_ns == 0 || request->deadline_ns < next_deadline_ns)
                {
                    next_deadline_ns = request->deadline_ns;
                }
            }
            if (!expired.empty())
            {
                for (const auto& request : expired)
                {
                    request->settle_error("timeout", "command timed out");
                }
                terminate("timeout", "command timed out", true);
                return;
            }
            if (next_deadline_ns != 0)
            {
                arm_command_timer(next_deadline_ns);
            }
        }

        void RedisClientState::fail_pending_requests(const std::string& code, const std::string& message)
        {
            command_timer_deadline_ns = 0;
            command_timer.cancel();
            const std::size_t count = pending_requests.size();
            std::deque<std::weak_ptr<RedisRequest>> pending;
            pending.swap(pending_requests);
            if (count > 0)
            {
                pending_count.fetch_sub(count, std::memory_order_relaxed);
            }
            for (auto& weak : pending)
            {
                if (auto request = weak.lock())
                {
                    if (!request->finished.load())
                    {
                        request->settle_error(code, message);
                    }
                }
            }
        }

        void RedisClientState::queue_raw(std::string data)
        {
            if (io_closed.load() || closed.load() || !stream || data.empty())
            {
                return;
            }
            outbound.append_owned(std::move(data));
            if (!outbound.in_flight())
            {
                do_write();
            }
        }

        void RedisClientState::do_write()
        {
            if (io_closed.load() || closed.load() || !stream || !outbound.begin_write())
            {
                return;
            }
            constexpr std::size_t kCoalesceLimit = 64 * 1024;
            const std::size_t slice = outbound.next_slice_size(kCoalesceLimit);
            const std::uint64_t generation = outbound.generation();
            auto self = shared_from_this();
            stream->async_write(asio::buffer(outbound.active_data(), slice), [self, generation](const asio::error_code& ec, std::size_t n) {
                if (generation != self->outbound.generation())
                {
                    self->outbound.complete_write(n, generation);
                    if (!self->io_closed.load() && !self->closed.load() && self->stream && self->outbound.has_pending())
                    {
                        self->do_write();
                    }
                    return;
                }
                if (ec)
                {
                    if (ec == asio::error::operation_aborted)
                    {
                        self->outbound.complete_write(0, generation);
                        return;
                    }
                    self->outbound.discard_all();
                    if (self->io_closed.load() || self->closed.load())
                    {
                        return;
                    }
                    self->terminate("connection_closed", ec.message(), true);
                    return;
                }
                if (self->io_closed.load() || self->closed.load())
                {
                    self->outbound.complete_write(n, generation);
                    return;
                }
                if (self->outbound.complete_write(n, generation))
                {
                    self->do_write();
                }
            });
        }

        void RedisClientState::close_socket()
        {
            connect_generation.fetch_add(1, std::memory_order_relaxed);
            connect_timer.cancel();
            reconnect_timer.cancel();
            if (stream)
            {
                stream->close();
                stream.reset();
            }
        }

        void RedisClientState::shutdown_on_io()
        {
            io_closed.store(true);
            connected.store(false);
            link_status.store(k_redis_link_closed);
            close_socket();
            fail_pending_requests("connection_closed", "client closed");
            outbound.reset_generation();
            inbound.clear();
            scanner.reset();
            handshake_complete = false;
        }

        void RedisClientState::manual_disconnect()
        {
            if (closed.load())
            {
                return;
            }
            io_closed.store(true);
            connected.store(false);
            close_socket();
            fail_pending_requests("connection_closed", "client disconnected");
            outbound.reset_generation();
            inbound.clear();
            scanner.reset();
            handshake_complete = false;
            ever_connected = false;
            reconnecting = false;
            reconnect_attempts = 0;
            terminating.store(false);
        }

        void RedisClientState::start_manual_connect()
        {
            if (closed.load())
            {
                return;
            }
            ever_connected = false;
            reconnecting = false;
            reconnect_attempts = 0;
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            handshake_complete = false;
            inbound.clear();
            scanner.reset();
            outbound.reset_generation();
            connect_timer.cancel();
            if (stream)
            {
                stream->close();
                stream.reset();
            }
            start_connect();
        }

        bool RedisClientState::request_connect()
        {
            if (closed.load())
            {
                return false;
            }
            int expected = k_redis_link_disconnected;
            if (!link_status.compare_exchange_strong(expected, k_redis_link_connecting))
            {
                return false;
            }
            auto self = shared_from_this();
            asio::post(binding.io(), [self]() { self->start_manual_connect(); });
            for (auto& weak : subscriptions)
            {
                if (auto sub = weak.lock())
                {
                    sub->request_connect();
                }
            }
            return true;
        }

        bool RedisClientState::request_disconnect()
        {
            if (closed.load())
            {
                return false;
            }
            int status = link_status.load();
            while (status == k_redis_link_connecting || status == k_redis_link_connected)
            {
                if (link_status.compare_exchange_weak(status, k_redis_link_disconnected))
                {
                    connected.store(false);
                    io_closed.store(true);
                    connect_generation.fetch_add(1, std::memory_order_relaxed);
                    auto self = shared_from_this();
                    asio::post(binding.io(), [self]() { self->manual_disconnect(); });
                    for (auto& weak : subscriptions)
                    {
                        if (auto sub = weak.lock())
                        {
                            sub->request_disconnect();
                        }
                    }
                    return true;
                }
            }
            return false;
        }

        void RedisClientState::stop_transport()
        {
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (rt)
            {
                if (binding.io().stopped())
                {
                    shutdown_on_io();
                    return;
                }
                asio::post(binding.io(), [self]() { self->shutdown_on_io(); });
                return;
            }
            shutdown_on_io();
        }

        void RedisClientState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_connect_ref);
            unref_ref(L, on_disconnect_ref);
            unref_ref(L, on_reconnect_ref);
            unref_ref(L, on_error_ref);
            std::vector<std::weak_ptr<RedisSubscription>> subs;
            subs.swap(subscriptions);
            for (auto& weak : subs)
            {
                if (auto sub = weak.lock())
                {
                    sub->shutdown(L);
                }
            }
        }

        void RedisClientState::start_connect()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                terminate("internal", "no runtime", false, false);
                return;
            }
            const std::uint64_t generation = connect_generation.fetch_add(1, std::memory_order_relaxed) + 1;
            if (connect_timeout_ms > 0)
            {
                connect_timer.expires_after(std::chrono::milliseconds(connect_timeout_ms));
                connect_timer.async_wait([self, generation](const asio::error_code& ec) {
                    if (ec || self->connected.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                    {
                        return;
                    }
                    self->terminate("timeout", "connect timeout", false);
                });
            }
            auto socket = std::make_shared<asio::ip::tcp::socket>(binding.io());
            auto resolver = std::make_shared<asio::ip::tcp::resolver>(binding.io());
            std::string host_value = host;
            std::string service = std::to_string(port);
            resolver->async_resolve(
                host_value, service, [self, socket, resolver, generation](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                    if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                    {
                        return;
                    }
                    if (ec)
                    {
                        self->terminate("dns_error", ec.message(), false);
                        return;
                    }
                    asio::async_connect(
                        *socket, results, [self, socket, generation](const asio::error_code& connect_ec, const asio::ip::tcp::endpoint&) {
                            if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                            {
                                return;
                            }
                            if (connect_ec)
                            {
                                self->terminate("connect_error", connect_ec.message(), false);
                                return;
                            }
                            asio::error_code option_ec;
                            socket->set_option(asio::ip::tcp::no_delay(true), option_ec);
                            self->after_tcp_connect(std::move(*socket));
                        });
                });
        }

        void RedisClientState::after_tcp_connect(asio::ip::tcp::socket socket)
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
#if SELENITE_ENABLE_TLS
            if (tls && !tls_context)
            {
                terminate("tls_config", "TLS context is unavailable", false, false);
                return;
            }
            stream = std::make_shared<SocketStream>(
                std::move(socket), tls ? tls_context : nullptr, true, verify_tls, server_name, tls ? tls_session : nullptr);
#else
            if (tls)
            {
                terminate("tls_unavailable", "TLS requires a build with TLS support", false, false);
                return;
            }
            stream = std::make_shared<SocketStream>(std::move(socket), true, verify_tls, server_name);
#endif
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            stream->async_handshake([self, generation](const asio::error_code& ec) {
                if (self->io_closed.load() || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                if (ec)
                {
                    self->terminate("tls_error", ec.message(), false, false);
                    return;
                }
                self->begin_protocol();
            });
        }

        void RedisClientState::begin_protocol()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            start_read();
            handshake.reset(handshake_config);
            advance_handshake();
        }

        void RedisClientState::advance_handshake()
        {
            std::string encoded;
            if (handshake.next_command(encoded))
            {
                queue_raw(std::move(encoded));
                return;
            }
            handshake_complete = true;
            finish_connect();
        }

        void RedisClientState::finish_connect()
        {
            const bool was_reconnect = ever_connected;
            ever_connected = true;
            active_protocol.store(handshake.active_protocol());
            connected.store(true);
            io_closed.store(false);
            link_status.store(k_redis_link_connected);
            reconnect_attempts = 0;
            reconnecting = false;
            connect_timer.cancel();
            if (was_reconnect)
            {
                post_reconnect();
            }
            else
            {
                post_connect();
            }
        }

        void RedisClientState::start_read()
        {
            if (!stream || io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            stream->async_read_some(asio::buffer(read_buffer), [self, generation](const asio::error_code& ec, std::size_t n) {
                if (self->io_closed.load() || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                if (ec)
                {
                    self->terminate("connection_closed", ec.message(), true);
                    return;
                }
                if (n == 0)
                {
                    return;
                }
                self->inbound.append(self->read_buffer.data(), n);
                if (!self->process_incoming())
                {
                    return;
                }
                if (!self->io_closed.load() && !self->closed.load())
                {
                    self->do_read();
                }
            });
        }

        void RedisClientState::do_read()
        {
            start_read();
        }

        bool RedisClientState::process_incoming()
        {
            for (;;)
            {
                const std::string_view window = inbound.view();
                if (window.empty())
                {
                    break;
                }
                RespParseLimits limits;
                limits.max_bulk_bytes = max_bulk_bytes;
                limits.max_array_length = max_array_length;
                limits.max_depth = k_redis_max_depth;
                std::size_t frame_size = 0;
                std::string error;
                const RespParseStatus scan = scan_resp_frame(window, limits, scanner, frame_size, error);
                if (scan == RespParseStatus::incomplete)
                {
                    if (window.size() > max_reply_bytes)
                    {
                        terminate("protocol_error", "reply exceeds max_reply_bytes", true, false);
                        return false;
                    }
                    break;
                }
                if (scan == RespParseStatus::error)
                {
                    terminate("protocol_error", error.empty() ? "malformed reply" : error, true, false);
                    return false;
                }
                if (frame_size == 0 || frame_size > max_reply_bytes)
                {
                    terminate("protocol_error", "reply exceeds max_reply_bytes", true, false);
                    return false;
                }
                std::size_t parse_pos = 0;
                RespValue value;
                std::string parse_error;
                RespParseState state;
                const RespParseStatus status = parse_resp_value(window.substr(0, frame_size), parse_pos, limits, 0, state, value, parse_error);
                if (status != RespParseStatus::ok || parse_pos != frame_size)
                {
                    terminate("protocol_error", parse_error.empty() ? "malformed reply" : parse_error, true, false);
                    return false;
                }
                scanner.reset();
                inbound.consume(frame_size);
                if (!handle_value(value))
                {
                    return false;
                }
            }
            inbound.compact();
            return true;
        }

        bool RedisClientState::handle_value(RespValue& value)
        {
            if (!handshake_complete)
            {
                std::string code;
                std::string message;
                if (!handshake.on_reply(value, code, message))
                {
                    terminate(code.c_str(), message, false, false);
                    return false;
                }
                advance_handshake();
                return true;
            }
            if (value.kind == RespKind::push)
            {
                return true;
            }
            if (pending_requests.empty())
            {
                terminate("protocol_error", "unexpected reply from server", true, false);
                return false;
            }
            std::weak_ptr<RedisRequest> weak = pending_requests.front();
            pending_requests.pop_front();
            pending_count.fetch_sub(1, std::memory_order_relaxed);
            if (auto request = weak.lock())
            {
                if (!request->finished.load() && !request->closed.load())
                {
                    if (resp_value_is_error(value))
                    {
                        request->settle_error("redis_error", resp_error_text(value), resp_error_code(resp_error_text(value)));
                    }
                    else
                    {
                        request->settle_response(std::move(value));
                    }
                }
            }
            return true;
        }

        bool RedisClientState::schedule_reconnect(const char* code)
        {
            if (!reconnect_enabled || closed.load() || !ever_connected)
            {
                return false;
            }
            if (code != nullptr)
            {
                const std::string name(code);
                if (name == "tls_unavailable" || name == "tls_config" || name == "tls_error" || name == "protocol_error" || name == "auth_error"
                    || name == "internal")
                {
                    return false;
                }
            }
            if (max_reconnect_attempts > 0 && reconnect_attempts >= max_reconnect_attempts)
            {
                post_error("reconnect_exhausted", "reconnect attempts exhausted");
                return false;
            }
            long base = reconnect_delay_ms > 0 ? reconnect_delay_ms : 1;
            long shift = reconnect_attempts > 20 ? 20 : reconnect_attempts;
            long long delay = static_cast<long long>(base) << shift;
            if (delay > k_redis_max_reconnect_delay_ms)
            {
                delay = k_redis_max_reconnect_delay_ms;
            }
            if (reconnect_jitter_ms > 0)
            {
                std::random_device random;
                std::uniform_int_distribution<long> distribution(0, reconnect_jitter_ms);
                delay += distribution(random);
            }
            ++reconnect_attempts;
            reconnecting = true;
            link_status.store(k_redis_link_connecting);
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            reconnect_timer.expires_after(std::chrono::milliseconds(delay));
            reconnect_timer.async_wait([self, generation](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                self->start_reconnect();
            });
            return true;
        }

        void RedisClientState::start_reconnect()
        {
            if (closed.load())
            {
                link_status.store(k_redis_link_closed);
                return;
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                link_status.store(k_redis_link_disconnected);
                return;
            }
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            handshake_complete = false;
            inbound.clear();
            scanner.reset();
            outbound.reset_generation();
            connect_timer.cancel();
            if (stream)
            {
                stream->close();
                stream.reset();
            }
            start_connect();
        }

        void RedisClientState::terminate(const char* code, const std::string& message, bool notify_disconnect, bool retryable)
        {
            bool expected = false;
            if (!terminating.compare_exchange_strong(expected, true))
            {
                return;
            }
            const bool was_connected = connected.exchange(false);
            if (was_connected)
            {
                ever_connected = true;
            }
            io_closed.store(true);
            close_socket();
            fail_pending_requests("connection_closed", message.empty() ? "connection closed" : message);
            outbound.reset_generation();
            inbound.clear();
            scanner.reset();
            handshake_complete = false;
            if (closed.load())
            {
                link_status.store(k_redis_link_closed);
                return;
            }
            if (code != nullptr)
            {
                post_error(code, message);
            }
            if (notify_disconnect && was_connected)
            {
                post_disconnect(code != nullptr ? code : "connection_closed", message);
            }
            if (!retryable || !schedule_reconnect(code))
            {
                link_status.store(k_redis_link_disconnected);
            }
            else
            {
                link_status.store(k_redis_link_connecting);
            }
        }

        void RedisSubscription::queue_raw(std::string data)
        {
            if (io_closed.load() || closed.load() || !stream || data.empty())
            {
                return;
            }
            outbound.append_owned(std::move(data));
            if (!outbound.in_flight())
            {
                do_write();
            }
        }

        void RedisSubscription::do_write()
        {
            if (io_closed.load() || closed.load() || !stream || !outbound.begin_write())
            {
                return;
            }
            constexpr std::size_t kCoalesceLimit = 64 * 1024;
            const std::size_t slice = outbound.next_slice_size(kCoalesceLimit);
            const std::uint64_t generation = outbound.generation();
            auto self = shared_from_this();
            stream->async_write(asio::buffer(outbound.active_data(), slice), [self, generation](const asio::error_code& ec, std::size_t n) {
                if (generation != self->outbound.generation())
                {
                    self->outbound.complete_write(n, generation);
                    if (!self->io_closed.load() && !self->closed.load() && self->stream && self->outbound.has_pending())
                    {
                        self->do_write();
                    }
                    return;
                }
                if (ec)
                {
                    if (ec == asio::error::operation_aborted)
                    {
                        self->outbound.complete_write(0, generation);
                        return;
                    }
                    self->outbound.discard_all();
                    if (self->io_closed.load() || self->closed.load())
                    {
                        return;
                    }
                    self->terminate("connection_closed", ec.message(), false);
                    return;
                }
                if (self->io_closed.load() || self->closed.load())
                {
                    self->outbound.complete_write(n, generation);
                    return;
                }
                if (self->outbound.complete_write(n, generation))
                {
                    self->do_write();
                }
            });
        }

        void RedisSubscription::close_socket()
        {
            connect_generation.fetch_add(1, std::memory_order_relaxed);
            connect_timer.cancel();
            reconnect_timer.cancel();
            if (stream)
            {
                stream->close();
                stream.reset();
            }
        }

        void RedisSubscription::shutdown_on_io()
        {
            io_closed.store(true);
            connected.store(false);
            link_status.store(k_redis_link_closed);
            close_socket();
            outbound.reset_generation();
            inbound.clear();
            scanner.reset();
            handshake_complete = false;
            subscribed = false;
        }

        void RedisSubscription::manual_disconnect()
        {
            if (closed.load())
            {
                return;
            }
            io_closed.store(true);
            connected.store(false);
            close_socket();
            outbound.reset_generation();
            inbound.clear();
            scanner.reset();
            handshake_complete = false;
            subscribed = false;
            ever_connected = false;
            reconnecting = false;
            reconnect_attempts = 0;
            terminating.store(false);
        }

        void RedisSubscription::start_manual_connect()
        {
            if (closed.load())
            {
                return;
            }
            ever_connected = false;
            reconnecting = false;
            reconnect_attempts = 0;
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            handshake_complete = false;
            subscribed = false;
            inbound.clear();
            scanner.reset();
            outbound.reset_generation();
            connect_timer.cancel();
            if (stream)
            {
                stream->close();
                stream.reset();
            }
            start_connect();
        }

        bool RedisSubscription::request_connect()
        {
            if (closed.load())
            {
                return false;
            }
            int expected = k_redis_link_disconnected;
            if (!link_status.compare_exchange_strong(expected, k_redis_link_connecting))
            {
                return false;
            }
            auto self = shared_from_this();
            asio::post(binding.io(), [self]() { self->start_manual_connect(); });
            return true;
        }

        bool RedisSubscription::request_disconnect()
        {
            if (closed.load())
            {
                return false;
            }
            int status = link_status.load();
            while (status == k_redis_link_connecting || status == k_redis_link_connected)
            {
                if (link_status.compare_exchange_weak(status, k_redis_link_disconnected))
                {
                    connected.store(false);
                    io_closed.store(true);
                    connect_generation.fetch_add(1, std::memory_order_relaxed);
                    auto self = shared_from_this();
                    asio::post(binding.io(), [self]() { self->manual_disconnect(); });
                    return true;
                }
            }
            return false;
        }

        void RedisSubscription::stop_transport()
        {
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (rt)
            {
                if (binding.io().stopped())
                {
                    shutdown_on_io();
                    return;
                }
                asio::post(binding.io(), [self]() { self->shutdown_on_io(); });
                return;
            }
            shutdown_on_io();
        }

        void RedisSubscription::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_message_ref);
            unref_ref(L, on_error_ref);
        }

        void RedisSubscription::shutdown(lua_State* L)
        {
            if (closed.exchange(true))
            {
                return;
            }
            stop_transport();
            release_refs(L);
            if (auto rt = runtime.lock())
            {
                rt->remove_aux_handle(id, L);
            }
        }

        void RedisSubscription::post_error(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            RedisSubscriptionErrorEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void RedisSubscription::post_message(
            const std::string& channel_value, const std::string& payload, const std::string& pattern_value, bool has_pattern)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            RedisSubscriptionMessageEvent event;
            event.target = make_event_target(*this);
            event.channel = channel_value;
            event.payload = payload;
            event.pattern = pattern_value;
            event.has_pattern = has_pattern;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        bool RedisSubscription::dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            auto sub = std::static_pointer_cast<RedisSubscription>(self);
            if (auto* event = std::get_if<RedisSubscriptionMessageEvent>(&payload))
            {
                invoke_aux_self(L, self, sub->on_message_ref, [&](lua_State* L) {
                    push_string(L, event->channel);
                    push_string(L, event->payload);
                    lua_createtable(L, 0, 1);
                    if (event->has_pattern)
                    {
                        push_string(L, event->pattern);
                        lua_setfield(L, -2, "pattern");
                    }
                    return 3;
                });
                return true;
            }
            if (auto* event = std::get_if<RedisSubscriptionErrorEvent>(&payload))
            {
                invoke_aux_self(L, self, sub->on_error_ref, [&](lua_State* L) {
                    push_redis_error(L, event->code, event->message, sub->id);
                    return 1;
                });
                return true;
            }
            return false;
        }

        void RedisSubscription::start_connect()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                terminate("internal", "no runtime", true, false);
                return;
            }
            const std::uint64_t generation = connect_generation.fetch_add(1, std::memory_order_relaxed) + 1;
            if (connect_timeout_ms > 0)
            {
                connect_timer.expires_after(std::chrono::milliseconds(connect_timeout_ms));
                connect_timer.async_wait([self, generation](const asio::error_code& ec) {
                    if (ec || self->connected.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                    {
                        return;
                    }
                    self->terminate("timeout", "connect timeout", false);
                });
            }
            auto socket = std::make_shared<asio::ip::tcp::socket>(binding.io());
            auto resolver = std::make_shared<asio::ip::tcp::resolver>(binding.io());
            std::string host_value = host;
            std::string service = std::to_string(port);
            resolver->async_resolve(
                host_value, service, [self, socket, resolver, generation](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                    if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                    {
                        return;
                    }
                    if (ec)
                    {
                        self->terminate("dns_error", ec.message(), false);
                        return;
                    }
                    asio::async_connect(
                        *socket, results, [self, socket, generation](const asio::error_code& connect_ec, const asio::ip::tcp::endpoint&) {
                            if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != generation)
                            {
                                return;
                            }
                            if (connect_ec)
                            {
                                self->terminate("connect_error", connect_ec.message(), false);
                                return;
                            }
                            asio::error_code option_ec;
                            socket->set_option(asio::ip::tcp::no_delay(true), option_ec);
                            self->after_tcp_connect(std::move(*socket));
                        });
                });
        }

        void RedisSubscription::after_tcp_connect(asio::ip::tcp::socket socket)
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
#if SELENITE_ENABLE_TLS
            if (tls && !tls_context)
            {
                terminate("tls_config", "TLS context is unavailable", true, false);
                return;
            }
            stream = std::make_shared<SocketStream>(
                std::move(socket), tls ? tls_context : nullptr, true, verify_tls, server_name, tls ? tls_session : nullptr);
#else
            if (tls)
            {
                terminate("tls_unavailable", "TLS requires a build with TLS support", true, false);
                return;
            }
            stream = std::make_shared<SocketStream>(std::move(socket), true, verify_tls, server_name);
#endif
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            stream->async_handshake([self, generation](const asio::error_code& ec) {
                if (self->io_closed.load() || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                if (ec)
                {
                    self->terminate("tls_error", ec.message(), true, false);
                    return;
                }
                self->begin_protocol();
            });
        }

        void RedisSubscription::begin_protocol()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            start_read();
            handshake.reset(handshake_config);
            advance_handshake();
        }

        void RedisSubscription::advance_handshake()
        {
            std::string encoded;
            if (handshake.next_command(encoded))
            {
                queue_raw(std::move(encoded));
                return;
            }
            handshake_complete = true;
            finish_connect();
        }

        void RedisSubscription::finish_connect()
        {
            ever_connected = true;
            connected.store(true);
            io_closed.store(false);
            link_status.store(k_redis_link_connected);
            reconnect_attempts = 0;
            reconnecting = false;
            connect_timer.cancel();
            std::vector<std::string> args;
            args.push_back(pattern ? "PSUBSCRIBE" : "SUBSCRIBE");
            args.push_back(channel);
            std::string encoded;
            append_resp_command(encoded, args);
            subscribed = true;
            queue_raw(std::move(encoded));
        }

        void RedisSubscription::start_read()
        {
            if (!stream || io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            stream->async_read_some(asio::buffer(read_buffer), [self, generation](const asio::error_code& ec, std::size_t n) {
                if (self->io_closed.load() || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                if (ec)
                {
                    self->terminate("connection_closed", ec.message(), false);
                    return;
                }
                if (n == 0)
                {
                    return;
                }
                self->inbound.append(self->read_buffer.data(), n);
                if (!self->process_incoming())
                {
                    return;
                }
                if (!self->io_closed.load() && !self->closed.load())
                {
                    self->do_read();
                }
            });
        }

        void RedisSubscription::do_read()
        {
            start_read();
        }

        bool RedisSubscription::process_incoming()
        {
            for (;;)
            {
                const std::string_view window = inbound.view();
                if (window.empty())
                {
                    break;
                }
                RespParseLimits limits;
                limits.max_bulk_bytes = max_bulk_bytes;
                limits.max_array_length = max_array_length;
                limits.max_depth = k_redis_max_depth;
                std::size_t frame_size = 0;
                std::string error;
                const RespParseStatus scan = scan_resp_frame(window, limits, scanner, frame_size, error);
                if (scan == RespParseStatus::incomplete)
                {
                    if (window.size() > max_reply_bytes)
                    {
                        terminate("protocol_error", "reply exceeds max_reply_bytes", false, false);
                        return false;
                    }
                    break;
                }
                if (scan == RespParseStatus::error)
                {
                    terminate("protocol_error", error.empty() ? "malformed reply" : error, true, false);
                    return false;
                }
                if (frame_size == 0 || frame_size > max_reply_bytes)
                {
                    terminate("protocol_error", "reply exceeds max_reply_bytes", true, false);
                    return false;
                }
                std::size_t parse_pos = 0;
                RespValue value;
                std::string parse_error;
                RespParseState state;
                const RespParseStatus status = parse_resp_value(window.substr(0, frame_size), parse_pos, limits, 0, state, value, parse_error);
                if (status != RespParseStatus::ok || parse_pos != frame_size)
                {
                    terminate("protocol_error", parse_error.empty() ? "malformed reply" : parse_error, true, false);
                    return false;
                }
                scanner.reset();
                inbound.consume(frame_size);
                if (!handle_value(value))
                {
                    return false;
                }
            }
            inbound.compact();
            return true;
        }

        bool RedisSubscription::handle_value(RespValue& value)
        {
            if (!handshake_complete)
            {
                std::string code;
                std::string message;
                if (!handshake.on_reply(value, code, message))
                {
                    terminate(code.c_str(), message, true, false);
                    return false;
                }
                advance_handshake();
                return true;
            }
            if (resp_value_is_error(value))
            {
                const std::string text = resp_error_text(value);
                terminate("redis_error", text, true, false);
                return false;
            }
            if (value.kind != RespKind::array && value.kind != RespKind::push)
            {
                return true;
            }
            if (value.elements.empty())
            {
                return true;
            }
            std::string kind;
            if (!resp_scalar_string(value.elements[0], kind))
            {
                return true;
            }
            if (kind == "message" && value.elements.size() >= 3)
            {
                std::string message_channel;
                std::string payload;
                if (resp_scalar_string(value.elements[1], message_channel) && resp_scalar_string(value.elements[2], payload))
                {
                    post_message(message_channel, payload, std::string(), false);
                }
                return true;
            }
            if (kind == "pmessage" && value.elements.size() >= 4)
            {
                std::string message_pattern;
                std::string message_channel;
                std::string payload;
                if (resp_scalar_string(value.elements[1], message_pattern) && resp_scalar_string(value.elements[2], message_channel)
                    && resp_scalar_string(value.elements[3], payload))
                {
                    post_message(message_channel, payload, message_pattern, true);
                }
                return true;
            }
            return true;
        }

        bool RedisSubscription::schedule_reconnect(const char* code)
        {
            if (!reconnect_enabled || closed.load() || !ever_connected)
            {
                return false;
            }
            if (code != nullptr)
            {
                const std::string name(code);
                if (name == "tls_unavailable" || name == "tls_config" || name == "tls_error" || name == "protocol_error" || name == "auth_error"
                    || name == "redis_error" || name == "internal")
                {
                    return false;
                }
            }
            if (max_reconnect_attempts > 0 && reconnect_attempts >= max_reconnect_attempts)
            {
                post_error("reconnect_exhausted", "reconnect attempts exhausted");
                return false;
            }
            long base = reconnect_delay_ms > 0 ? reconnect_delay_ms : 1;
            long shift = reconnect_attempts > 20 ? 20 : reconnect_attempts;
            long long delay = static_cast<long long>(base) << shift;
            if (delay > k_redis_max_reconnect_delay_ms)
            {
                delay = k_redis_max_reconnect_delay_ms;
            }
            if (reconnect_jitter_ms > 0)
            {
                std::random_device random;
                std::uniform_int_distribution<long> distribution(0, reconnect_jitter_ms);
                delay += distribution(random);
            }
            ++reconnect_attempts;
            reconnecting = true;
            link_status.store(k_redis_link_connecting);
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            reconnect_timer.expires_after(std::chrono::milliseconds(delay));
            reconnect_timer.async_wait([self, generation](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                self->start_reconnect();
            });
            return true;
        }

        void RedisSubscription::start_reconnect()
        {
            if (closed.load())
            {
                link_status.store(k_redis_link_closed);
                return;
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                link_status.store(k_redis_link_disconnected);
                return;
            }
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            handshake_complete = false;
            subscribed = false;
            inbound.clear();
            scanner.reset();
            outbound.reset_generation();
            connect_timer.cancel();
            if (stream)
            {
                stream->close();
                stream.reset();
            }
            start_connect();
        }

        void RedisSubscription::terminate(const char* code, const std::string& message, bool notify_error, bool retryable)
        {
            bool expected = false;
            if (!terminating.compare_exchange_strong(expected, true))
            {
                return;
            }
            const bool was_connected = connected.exchange(false);
            if (was_connected)
            {
                ever_connected = true;
            }
            io_closed.store(true);
            close_socket();
            outbound.reset_generation();
            inbound.clear();
            scanner.reset();
            handshake_complete = false;
            subscribed = false;
            if (closed.load())
            {
                link_status.store(k_redis_link_closed);
                return;
            }
            (void)notify_error;
            const bool will_retry = retryable && schedule_reconnect(code);
            if (!will_retry)
            {
                link_status.store(k_redis_link_disconnected);
                if (code != nullptr)
                {
                    post_error(code, message);
                }
            }
        }

        int redis_request_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.redis.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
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

        int redis_request_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.redis.request"))->state;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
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

        int redis_request_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.redis.request"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &redis_request_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &redis_request_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            RedisRequest::Completion completion;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->completion.kind != RedisRequest::Completion::Kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.kind == RedisRequest::Completion::Kind::response;
                    completion = state->completion;
                }
            }
            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    push_resp_value(L, completion.value);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_redis_error(L, completion.error_code, completion.error_message, state->id, completion.redis_code);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int redis_request_await(lua_State* L)
        {
            bool completed = false;
            bool is_response = false;
            bool is_closed = false;
            RedisRequest::Completion completion;
            std::shared_ptr<RedisRequest> request;
            {
                auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, 1, "selenite.redis.request"))->state;
                request = state;
                if (state->closed.load())
                {
                    is_closed = true;
                }
                else
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->completion.kind != RedisRequest::Completion::Kind::none)
                    {
                        completed = true;
                        is_response = state->completion.kind == RedisRequest::Completion::Kind::response;
                        completion = state->completion;
                    }
                }
            }
            if (is_closed)
            {
                lua_pushnil(L);
                push_redis_error(L, "closed", "request is closed", request ? request->id : 0);
                return 2;
            }
            if (completed)
            {
                if (is_response)
                {
                    push_resp_value(L, completion.value);
                    return 1;
                }
                lua_pushnil(L);
                push_redis_error(L, completion.error_code, completion.error_message, request ? request->id : 0, completion.redis_code);
                return 2;
            }
            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &redis_request_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int redis_request_set_handler(lua_State* L, int RedisRequest::* slot)
        {
            auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, 1, "selenite.redis.request"))->state;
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

        int redis_request_cancel(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, 1, "selenite.redis.request"))->state;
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

        int redis_request_gc(lua_State* L)
        {
            return state_gc<RedisRequest>(L);
        }

        int redis_request_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return redis_request_set_handler(L, &RedisRequest::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return redis_request_set_handler(L, &RedisRequest::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &redis_request_await;
                }
                else if (std::strcmp(key, "cancel") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &redis_request_cancel;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RedisRequest>*>(luaL_checkudata(L, 1, "selenite.redis.request"))->state;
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

        int redis_subscription_set_handler(lua_State* L, int RedisSubscription::* slot)
        {
            auto state = static_cast<StateBox<RedisSubscription>*>(luaL_checkudata(L, 1, "selenite.redis.subscription"))->state;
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

        int redis_subscription_unsubscribe(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisSubscription>*>(luaL_checkudata(L, 1, "selenite.redis.subscription"))->state;
            if (state->closed.load())
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->shutdown(L);
            lua_pushboolean(L, 1);
            return 1;
        }

        int redis_subscription_gc(lua_State* L)
        {
            return state_gc<RedisSubscription>(L);
        }

        int redis_subscription_connect(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisSubscription>*>(luaL_checkudata(L, 1, "selenite.redis.subscription"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, state->request_connect() ? 1 : 0);
            return 1;
        }

        int redis_subscription_disconnect(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisSubscription>*>(luaL_checkudata(L, 1, "selenite.redis.subscription"))->state;
            lua_pushboolean(L, state->request_disconnect() ? 1 : 0);
            return 1;
        }

        int redis_subscription_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_message") == 0)
                {
                    fn = [](lua_State* L) { return redis_subscription_set_handler(L, &RedisSubscription::on_message_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return redis_subscription_set_handler(L, &RedisSubscription::on_error_ref); };
                }
                else if (std::strcmp(key, "unsubscribe") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &redis_subscription_unsubscribe;
                }
                else if (std::strcmp(key, "connect") == 0)
                {
                    fn = &redis_subscription_connect;
                }
                else if (std::strcmp(key, "disconnect") == 0)
                {
                    fn = &redis_subscription_disconnect;
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RedisSubscription>*>(luaL_checkudata(L, 1, "selenite.redis.subscription"))->state;
                        const int status = state->link_status.load();
                        if (state->closed.load() || status == k_redis_link_closed)
                        {
                            lua_pushstring(L, "closed");
                        }
                        else if (status == k_redis_link_disconnected)
                        {
                            lua_pushstring(L, "disconnected");
                        }
                        else if (status == k_redis_link_connected && state->connected.load())
                        {
                            lua_pushstring(L, "connected");
                        }
                        else
                        {
                            lua_pushstring(L, "connecting");
                        }
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RedisSubscription>*>(luaL_checkudata(L, 1, "selenite.redis.subscription"))->state;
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

        void push_subscription_userdata(lua_State* L, const std::shared_ptr<RedisSubscription>& sub)
        {
            push_state_userdata(L, sub, "selenite.redis.subscription");
        }

        int redis_client_call(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!state->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }
            const int top = lua_gettop(L);
            int options_index = 0;
            int last_arg = top;
            if (top >= 2 && lua_istable(L, top))
            {
                options_index = top;
                last_arg = top - 1;
            }
            if (last_arg < 2)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (lua_type(L, 2) != LUA_TSTRING)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            const int arg_count = last_arg - 1;
            std::size_t reserve_size = 32;
            for (int i = 2; i <= last_arg; ++i)
            {
                const int type = lua_type(L, i);
                if (type != LUA_TSTRING && type != LUA_TNUMBER)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t length = 0;
                const char* value = lua_tolstring(L, i, &length);
                if (value == nullptr || (i == 2 && length == 0))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                reserve_size += length + 32;
            }
            std::string encoded;
            encoded.reserve(reserve_size);
            encoded.push_back('*');
            encoded += std::to_string(arg_count);
            encoded += "\r\n";
            for (int i = 2; i <= last_arg; ++i)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, i, &length);
                encoded.push_back('$');
                encoded += std::to_string(length);
                encoded += "\r\n";
                encoded.append(value, length);
                encoded += "\r\n";
            }
            if (encoded.size() > k_redis_max_command_bytes)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            long timeout_ms = state->command_timeout_ms;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            if (options_index > 0)
            {
                timeout_ms = table_integer(L, options_index, "timeout_ms", state->command_timeout_ms);
                if (timeout_ms < 0)
                {
                    timeout_ms = 0;
                }
                on_response_ref = take_handler(L, options_index, "on_response");
                on_error_ref = take_handler(L, options_index, "on_error");
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_response_ref);
                unref_ref(L, on_error_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto request = std::make_shared<RedisRequest>();
            request->id = rt->next_id.fetch_add(1);
            request->runtime = rt;
            request->client = state;
            request->on_response_ref = on_response_ref;
            request->on_error_ref = on_error_ref;
            const std::size_t count = state->pending_count.fetch_add(1) + 1;
            if (count > k_redis_max_pending_commands)
            {
                state->pending_count.fetch_sub(1);
                unref_ref(L, request->on_response_ref);
                unref_ref(L, request->on_error_ref);
                lua_pushnil(L);
                lua_pushstring(L, "queue_full");
                return 2;
            }
            rt->add_aux_handle(request);
            auto self = state;
            asio::post(state->binding.io(), [self, request, encoded = std::move(encoded), timeout_ms]() mutable {
                if (self->io_closed.load() || self->closed.load() || !self->connected.load())
                {
                    self->pending_count.fetch_sub(1, std::memory_order_relaxed);
                    request->settle_error("connection_closed", "connection closed");
                    return;
                }
                self->pending_requests.push_back(request);
                self->queue_raw(std::move(encoded));
                if (timeout_ms > 0)
                {
                    const std::uint64_t deadline_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                                     std::chrono::steady_clock::now().time_since_epoch())
                                                                                     .count())
                        + static_cast<std::uint64_t>(timeout_ms) * 1000000ull;
                    request->deadline_ns = deadline_ns;
                    self->arm_command_timer(deadline_ns);
                }
            });
            push_state_userdata(L, request, "selenite.redis.request");
            return 1;
        }

        int redis_client_subscribe_impl(lua_State* L, bool pattern)
        {
            auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!state->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return 2;
            }
            if (lua_type(L, 2) != LUA_TSTRING)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t channel_len = 0;
            const char* channel_value = lua_tolstring(L, 2, &channel_len);
            if (channel_value == nullptr || channel_len == 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string channel(channel_value, channel_len);
            int on_message_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            if (lua_istable(L, 3))
            {
                on_message_ref = take_handler(L, 3, "on_message");
                on_error_ref = take_handler(L, 3, "on_error");
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                unref_ref(L, on_error_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto sub = std::make_shared<RedisSubscription>(rt->io_pool.choose_binding());
            sub->id = rt->next_id.fetch_add(1);
            sub->runtime = rt;
            sub->client = state;
            sub->host = state->host;
            sub->port = state->port;
            sub->tls = state->tls;
            sub->server_name = state->server_name;
            sub->verify_tls = state->verify_tls;
            sub->handshake_config = state->handshake_config;
            sub->handshake_config.for_subscription = true;
            sub->handshake_config.db = 0;
            sub->handshake_config.client_name.clear();
            sub->handshake_config.protocol_mode = state->active_protocol.load();
            sub->max_reply_bytes = state->max_reply_bytes;
            sub->max_bulk_bytes = state->max_bulk_bytes;
            sub->max_array_length = state->max_array_length;
            sub->connect_timeout_ms = state->connect_timeout_ms;
            sub->reconnect_enabled = state->reconnect_enabled;
            sub->reconnect_delay_ms = state->reconnect_delay_ms;
            sub->max_reconnect_attempts = state->max_reconnect_attempts;
            sub->reconnect_jitter_ms = state->reconnect_jitter_ms;
            sub->pattern = pattern;
            sub->channel = channel;
            sub->on_message_ref = on_message_ref;
            sub->on_error_ref = on_error_ref;
#if SELENITE_ENABLE_TLS
            sub->tls_context = state->tls_context;
#endif
            rt->add_aux_handle(sub);
            push_subscription_userdata(L, sub);
            state->subscriptions.push_back(sub);
            asio::post(sub->binding.io(), [sub]() { sub->start_connect(); });
            return 1;
        }

        int redis_client_subscribe(lua_State* L)
        {
            return redis_client_subscribe_impl(L, false);
        }

        int redis_client_psubscribe(lua_State* L)
        {
            return redis_client_subscribe_impl(L, true);
        }

        int redis_client_connect(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, state->request_connect() ? 1 : 0);
            return 1;
        }

        int redis_client_disconnect(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
            lua_pushboolean(L, state->request_disconnect() ? 1 : 0);
            return 1;
        }

        int redis_client_set_handler(lua_State* L, int RedisClientState::* slot)
        {
            auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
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

        int redis_client_close(lua_State* L)
        {
            auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->link_status.store(k_redis_link_closed);
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int redis_client_gc(lua_State* L)
        {
            return state_gc<RedisClientState>(L);
        }

        int redis_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "call") == 0)
                {
                    fn = &redis_client_call;
                }
                else if (std::strcmp(key, "subscribe") == 0)
                {
                    fn = &redis_client_subscribe;
                }
                else if (std::strcmp(key, "psubscribe") == 0)
                {
                    fn = &redis_client_psubscribe;
                }
                else if (std::strcmp(key, "connect") == 0)
                {
                    fn = &redis_client_connect;
                }
                else if (std::strcmp(key, "disconnect") == 0)
                {
                    fn = &redis_client_disconnect;
                }
                else if (std::strcmp(key, "on_connect") == 0)
                {
                    fn = [](lua_State* L) { return redis_client_set_handler(L, &RedisClientState::on_connect_ref); };
                }
                else if (std::strcmp(key, "on_disconnect") == 0)
                {
                    fn = [](lua_State* L) { return redis_client_set_handler(L, &RedisClientState::on_disconnect_ref); };
                }
                else if (std::strcmp(key, "on_reconnect") == 0)
                {
                    fn = [](lua_State* L) { return redis_client_set_handler(L, &RedisClientState::on_reconnect_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return redis_client_set_handler(L, &RedisClientState::on_error_ref); };
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &redis_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_connected") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
                        lua_pushboolean(L, (!state->closed.load() && state->connected.load()) ? 1 : 0);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<RedisClientState>*>(luaL_checkudata(L, 1, "selenite.redis.client"))->state;
                        const int status = state->link_status.load();
                        if (state->closed.load() || status == k_redis_link_closed)
                        {
                            lua_pushstring(L, "closed");
                        }
                        else if (status == k_redis_link_disconnected)
                        {
                            lua_pushstring(L, "disconnected");
                        }
                        else if (status == k_redis_link_connected && state->connected.load())
                        {
                            lua_pushstring(L, "connected");
                        }
                        else
                        {
                            lua_pushstring(L, "connecting");
                        }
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

        bool parse_protocol_option(lua_State* L, int options_index, int& mode)
        {
            if (options_index <= 0 || !lua_istable(L, options_index))
            {
                return true;
            }
            lua_getfield(L, options_index, "protocol");
            bool ok = true;
            if (lua_isnil(L, -1))
            {
                ok = true;
            }
            else if (lua_type(L, -1) == LUA_TNUMBER)
            {
                long long value = 0;
                if (!lua_to_int64(L, -1, value) || (value != 2 && value != 3))
                {
                    ok = false;
                }
                else
                {
                    mode = static_cast<int>(value);
                }
            }
            else if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* text = lua_tolstring(L, -1, &length);
                const std::string value(text != nullptr ? text : "", length);
                if (value == "auto")
                {
                    mode = 0;
                }
                else if (value == "2")
                {
                    mode = 2;
                }
                else if (value == "3")
                {
                    mode = 3;
                }
                else
                {
                    ok = false;
                }
            }
            else
            {
                ok = false;
            }
            lua_pop(L, 1);
            return ok;
        }
    } // namespace redis_detail

    using namespace redis_detail;

    void redis_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.redis.client") != 0)
        {
            lua_pushcclosure(L, &redis_client_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &redis_client_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.redis.request") != 0)
        {
            lua_pushcclosure(L, &redis_request_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &redis_request_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.redis.subscription") != 0)
        {
            lua_pushcclosure(L, &redis_subscription_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &redis_subscription_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int redis_connect(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url_value = luaL_checklstring(L, 1, &url_len);
        std::string url(url_value, url_len);

        RedisUrlParts parts;
        if (!parse_redis_url(url, parts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        const bool tls = parts.tls;
#if !SELENITE_ENABLE_TLS
        if (tls)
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

        auto state = std::make_shared<RedisClientState>(rt->io_pool.choose_binding());
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = parts.host;
        state->port = parts.port;
        state->tls = tls;
        state->handshake_config.protocol_mode = 2;
        state->handshake_config.has_username = parts.has_username;
        state->handshake_config.username = parts.username;
        state->handshake_config.has_password = parts.has_password;
        state->handshake_config.password = parts.password;
        state->handshake_config.db = parts.db;

        int options_index = lua_istable(L, 2) ? 2 : 0;
        std::string ca_pem;
        std::string cert_pem;
        std::string key_pem;
        if (options_index > 0)
        {
            std::string option;
            if (table_string(L, options_index, "username", option))
            {
                state->handshake_config.username = option;
                state->handshake_config.has_username = true;
            }
            if (table_string(L, options_index, "password", option))
            {
                state->handshake_config.password = option;
                state->handshake_config.has_password = true;
            }
            const long db_value = table_integer(L, options_index, "db", state->handshake_config.db);
            if (db_value < 0 || db_value > std::numeric_limits<int>::max())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            state->handshake_config.db = static_cast<int>(db_value);
            table_string(L, options_index, "client_name", state->handshake_config.client_name);
            if (!parse_protocol_option(L, options_index, state->handshake_config.protocol_mode))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            state->verify_tls = table_bool(L, options_index, "verify_tls", true);
            table_string(L, options_index, "server_name", state->server_name);
            table_string(L, options_index, "ca_pem", ca_pem);
            table_string(L, options_index, "cert_pem", cert_pem);
            table_string(L, options_index, "key_pem", key_pem);
            const long max_reply = table_integer(L, options_index, "max_reply_bytes", static_cast<long>(k_redis_default_max_reply_bytes));
            state->max_reply_bytes = max_reply > 0 ? static_cast<std::size_t>(max_reply) : k_redis_default_max_reply_bytes;
            const long max_bulk = table_integer(L, options_index, "max_bulk_bytes", static_cast<long>(k_redis_default_max_bulk_bytes));
            state->max_bulk_bytes = max_bulk > 0 ? static_cast<std::size_t>(max_bulk) : k_redis_default_max_bulk_bytes;
            const long max_array = table_integer(L, options_index, "max_array_length", static_cast<long>(k_redis_default_max_array_length));
            state->max_array_length = max_array > 0 ? static_cast<std::size_t>(max_array) : k_redis_default_max_array_length;
            state->connect_timeout_ms = table_integer(L, options_index, "connect_timeout_ms", k_redis_default_connect_timeout_ms);
            if (state->connect_timeout_ms < 0)
            {
                state->connect_timeout_ms = 0;
            }
            state->command_timeout_ms = table_integer(L, options_index, "command_timeout_ms", k_redis_default_command_timeout_ms);
            if (state->command_timeout_ms < 0)
            {
                state->command_timeout_ms = 0;
            }
            state->reconnect_enabled = table_bool(L, options_index, "reconnect", true);
            const long reconnect_delay = table_integer(L, options_index, "reconnect_delay_ms", k_redis_default_reconnect_delay_ms);
            state->reconnect_delay_ms = reconnect_delay > 0 ? reconnect_delay : 1;
            const long max_reconnect = table_integer(L, options_index, "max_reconnect_attempts", 0);
            state->max_reconnect_attempts = max_reconnect > 0 ? max_reconnect : 0;
            const long reconnect_jitter = table_integer(L, options_index, "reconnect_jitter_ms", 0);
            state->reconnect_jitter_ms = reconnect_jitter > 0 ? reconnect_jitter : 0;
        }
        if (state->handshake_config.has_username && !state->handshake_config.has_password)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (state->server_name.empty())
        {
            state->server_name = state->host;
        }
        if (!ca_pem.empty() || !cert_pem.empty() || !key_pem.empty())
        {
            if (!tls || cert_pem.empty() != key_pem.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
        }
#if SELENITE_ENABLE_TLS
        if (tls)
        {
            std::string tls_error;
            state->tls_context = rt->tls_context_cache ? rt->tls_context_cache->get(state->verify_tls, ca_pem, cert_pem, key_pem, tls_error)
                                                       : make_client_tls_context(state->verify_tls, ca_pem, cert_pem, key_pem, tls_error);
            if (!state->tls_context || !tls_error.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "tls_config");
                return 2;
            }
        }
#endif
        if (options_index > 0)
        {
            state->on_connect_ref = take_handler(L, options_index, "on_connect");
            state->on_disconnect_ref = take_handler(L, options_index, "on_disconnect");
            state->on_reconnect_ref = take_handler(L, options_index, "on_reconnect");
            state->on_error_ref = take_handler(L, options_index, "on_error");
        }
        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.redis.client");
        asio::post(state->binding.io(), [state]() { state->start_connect(); });
        return 1;
    }
} // namespace selenite
