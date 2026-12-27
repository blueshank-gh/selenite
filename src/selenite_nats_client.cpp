#include "selenite_nats.hpp"
#include "selenite_socket_stream.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_SODIUM
    #include <sodium.h>
#elif defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <bcrypt.h>
#endif

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
    #include <openssl/evp.h>
#endif

#include "selenite_lua_util.hpp"
#include "selenite_nats_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace nats_detail;

    namespace
    {
        std::size_t split_space_views(std::string_view line, std::string_view* tokens, std::size_t max_tokens)
        {
            std::size_t count = 0;
            std::size_t i = 0;
            while (i < line.size())
            {
                while (i < line.size() && line[i] == ' ')
                {
                    ++i;
                }
                const std::size_t start = i;
                while (i < line.size() && line[i] != ' ')
                {
                    ++i;
                }
                if (i > start)
                {
                    if (count >= max_tokens)
                    {
                        return max_tokens + 1;
                    }
                    tokens[count++] = line.substr(start, i - start);
                }
            }
            return count;
        }

        bool parse_u64_token(std::string_view token, std::uint64_t& out)
        {
            if (token.empty())
            {
                return false;
            }
            std::uint64_t value = 0;
            const auto result = std::from_chars(token.data(), token.data() + token.size(), value);
            if (result.ec != std::errc() || result.ptr != token.data() + token.size())
            {
                return false;
            }
            out = value;
            return true;
        }
    } // namespace

    namespace nats_detail
    {
        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        void nats_subscription_luau_dtor(lua_State*, void* memory)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(memory);
            std::shared_ptr<NatsSubscription> sub = std::move(box->sub);
            std::weak_ptr<Runtime> runtime = box->runtime;
            box->~NatsSubscriptionBox();
            if (!sub)
            {
                return;
            }
            auto cleanup = [sub](lua_State* L) {
                if (sub && sub->active)
                {
                    sub->active = false;
                    if (auto client = sub->client.lock())
                    {
                        client->subscriptions_by_sid.erase(sub->sid);
                        client->post_unsubscribe(sub->sid, 0);
                    }
                    unref_ref(L, sub->on_message_ref);
                    unref_self_reference(L, sub->self_ref);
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

        void push_subscription_userdata(lua_State* L, const std::shared_ptr<NatsSubscription>& sub)
        {
            void* memory = new_userdata_box<NatsSubscriptionBox>(L, &nats_subscription_luau_dtor);
            new (memory) NatsSubscriptionBox{ sub, get_runtime(L) };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.subscription");
            lua_setmetatable(L, -2);
            sub->self_ref = register_self_reference(L, -1, true);
        }

        void invoke_client_self(lua_State* L, const std::shared_ptr<NatsClientState>& state, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (state->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || state->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!push_self_reference(L, state->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            int nargs = 1 + (push_args ? push_args(L) : 0);
            pcall_callback(L, nargs, 0, "nats callback");
            lua_settop(L, top);
        }

        void dispatch_request_completion(lua_State* L, const std::shared_ptr<NatsRequest>& request)
        {
            NatsAuxGuard aux_guard{ request->runtime, request->id };
            auto cleanup = [&]() {
                unref_ref(L, request->on_response_ref);
                unref_ref(L, request->on_error_ref);
            };
            if (auto client = request->client.lock())
            {
                client->forget_request(request->sid, request);
            }
            if (request->closed.load())
            {
                cleanup();
                return;
            }

            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                completion = request->completion;
            }
            if (completion.type == NatsCompletion::kind::none)
            {
                cleanup();
                return;
            }

            std::function<void(const NatsCompletion&)> native;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                native = std::move(request->native_completion);
                request->native_completion = nullptr;
            }
            if (native)
            {
                cleanup();
                native(completion);
                return;
            }

            if (completion.type == NatsCompletion::kind::response)
            {
                if (request->on_response_ref != LUA_NOREF && request->on_response_ref != LUA_REFNIL)
                {
                    int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                    push_nats_response(L, completion);
                    pcall_callback(L, 1, 0, "nats request response");
                    lua_settop(L, top);
                }
                cleanup();
                return;
            }

            if (request->on_error_ref != LUA_NOREF && request->on_error_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_error_ref);
                push_nats_error(L, completion.error_code, completion.error_message, request->id);
                pcall_callback(L, 1, 0, "nats request error");
                lua_settop(L, top);
            }
            else if (request->on_response_ref != LUA_NOREF && request->on_response_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, request->id);
                pcall_callback(L, 2, 0, "nats request");
                lua_settop(L, top);
            }
            cleanup();
        }

        bool NatsPull::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<NatsPullCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_pull_completion(L, std::static_pointer_cast<NatsPull>(self));
            return true;
        }

        void NatsRequest::settle_response(
            std::string subject, std::string reply, std::string payload, std::vector<std::pair<std::string, std::string>> headers, int status)
        {
            if (finished.exchange(true))
            {
                return;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::response;
                completion.subject = std::move(subject);
                completion.reply = std::move(reply);
                completion.payload = std::move(payload);
                completion.headers = std::move(headers);
                completion.status = status;
            }
            if (auto rt = runtime.lock())
            {
                NatsRequestCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsRequest::settle_error(const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::error;
                completion.error_code = code;
                completion.error_message = message;
            }
            if (auto rt = runtime.lock())
            {
                NatsRequestCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        bool NatsRequest::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<NatsRequestCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_request_completion(L, std::static_pointer_cast<NatsRequest>(self));
            return true;
        }

        void NatsRequest::stop_transport()
        {
            finished.store(true);
            if (auto owner = client.lock())
            {
                owner->cancel_request(shared_from_this());
            }
        }

        void NatsRequest::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_response_ref);
            unref_ref(L, on_error_ref);
        }

        void dispatch_flush_completion(lua_State* L, const std::shared_ptr<NatsFlush>& flush)
        {
            NatsAuxGuard aux_guard{ flush->runtime, flush->id };
            if (flush->closed.load())
            {
                return;
            }
            auto cleanup = [&]() {
                unref_ref(L, flush->on_response_ref);
                unref_ref(L, flush->on_error_ref);
            };
            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(flush->mutex);
                completion = flush->completion;
            }
            if (completion.type == NatsCompletion::kind::none)
            {
                cleanup();
                return;
            }

            if (completion.type == NatsCompletion::kind::response)
            {
                if (flush->on_response_ref != LUA_NOREF && flush->on_response_ref != LUA_REFNIL)
                {
                    int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, flush->on_response_ref);
                    lua_pushboolean(L, 1);
                    pcall_callback(L, 1, 0, "nats flush response");
                    lua_settop(L, top);
                }
                cleanup();
                return;
            }

            if (flush->on_error_ref != LUA_NOREF && flush->on_error_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, flush->on_error_ref);
                push_nats_error(L, completion.error_code, completion.error_message, flush->id);
                pcall_callback(L, 1, 0, "nats flush error");
                lua_settop(L, top);
            }
            else if (flush->on_response_ref != LUA_NOREF && flush->on_response_ref != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, flush->on_response_ref);
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, flush->id);
                pcall_callback(L, 2, 0, "nats flush");
                lua_settop(L, top);
            }
            cleanup();
        }

        void NatsFlush::settle_ok()
        {
            if (finished.exchange(true))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::response;
            }
            if (auto rt = runtime.lock())
            {
                NatsFlushCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsFlush::settle_error(const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                completion.type = NatsCompletion::kind::error;
                completion.error_code = code;
                completion.error_message = message;
            }
            if (auto rt = runtime.lock())
            {
                NatsFlushCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        bool NatsFlush::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<NatsFlushCompletionEvent>(payload))
            {
                return false;
            }
            dispatch_flush_completion(L, std::static_pointer_cast<NatsFlush>(self));
            return true;
        }

        void NatsFlush::stop_transport()
        {
            finished.store(true);
        }

        void NatsFlush::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_response_ref);
            unref_ref(L, on_error_ref);
        }

        void NatsPull::add_message(Message message)
        {
            bool complete = false;
            bool is_timeout = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (finished.load())
                {
                    return;
                }
                if (message.status == 408)
                {
                    complete = true;
                    is_timeout = true;
                }
                else if (message.status >= 300 && message.status != 0)
                {
                    complete = true;
                }
                else
                {
                    messages.push_back(std::move(message));
                    if (messages.size() >= batch)
                    {
                        complete = true;
                    }
                }
            }
            if (complete)
            {
                settle_done(is_timeout);
            }
        }

        void NatsPull::settle_done(bool from_timeout)
        {
            if (finished.exchange(true))
            {
                return;
            }
            timed_out = from_timeout;
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            if (auto owner = client.lock())
            {
                owner->routes.erase(sid);
                if (!owner->io_closed.load())
                {
                    std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                    owner->queue_raw(std::move(line));
                }
            }
            if (auto rt = runtime.lock())
            {
                NatsPullCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsPull::settle_error(const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                has_error = true;
                error_code = code;
                error_message = message;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
            if (auto owner = client.lock())
            {
                owner->routes.erase(sid);
                if (!owner->io_closed.load())
                {
                    std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                    owner->queue_raw(std::move(line));
                }
            }
            if (auto rt = runtime.lock())
            {
                NatsPullCompletionEvent event;
                event.target = make_event_target(*this);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void NatsPull::stop_transport()
        {
            finished.store(true);
            std::shared_ptr<NatsClientState> owner = client.lock();
            if (owner)
            {
                if (owner->binding.io().stopped())
                {
                    if (timer)
                    {
                        timer->cancel();
                        timer.reset();
                    }
                    owner->routes.erase(sid);
                    return;
                }
                auto self = shared_from_this();
                asio::post(owner->binding.io(), [self]() {
                    if (self->timer)
                    {
                        self->timer->cancel();
                        self->timer.reset();
                    }
                    if (auto active_owner = self->client.lock())
                    {
                        active_owner->routes.erase(self->sid);
                        if (!active_owner->io_closed.load())
                        {
                            std::string line = "UNSUB " + std::to_string(self->sid) + "\r\n";
                            active_owner->queue_raw(std::move(line));
                        }
                    }
                });
                return;
            }
            if (timer)
            {
                timer->cancel();
                timer.reset();
            }
        }

        void NatsPull::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_done_ref);
        }

        void NatsJsState::stop_transport()
        {
        }

        void NatsJsState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
        }

        void NatsKvState::stop_transport()
        {
        }

        void NatsKvState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
        }

        void NatsObjectState::stop_transport()
        {
        }

        void NatsObjectState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
        }

        bool NatsClientState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<NatsClientState> client = std::static_pointer_cast<NatsClientState>(self);
            if (auto* event = std::get_if<NatsClientErrorEvent>(&payload))
            {
                if (client->on_error_ref == LUA_NOREF || client->on_error_ref == LUA_REFNIL || client->self_ref == LUA_NOREF)
                {
                    return true;
                }
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, client->on_error_ref);
                if (!push_self_reference(L, client->self_ref))
                {
                    lua_settop(L, top);
                    return true;
                }
                push_nats_error(L, event->code, event->message, client->id);
                pcall_callback(L, 2, 0, "nats error callback");
                lua_settop(L, top);
                return true;
            }
            if (auto* event = std::get_if<NatsClientDisconnectEvent>(&payload))
            {
                invoke_client_self(L, client, client->on_disconnect_ref, [&](lua_State* L) {
                    push_nats_error(L, event->code, event->message, client->id);
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<NatsClientConnectEvent>(&payload))
            {
                if (event->reconnect || !client->subscriptions_by_sid.empty())
                {
                    std::vector<std::pair<std::uint64_t, std::string>> lines;
                    for (const auto& entry : client->subscriptions_by_sid)
                    {
                        const std::shared_ptr<NatsSubscription>& sub = entry.second;
                        if (!sub || !sub->active)
                        {
                            continue;
                        }
                        std::string line = "SUB " + sub->subject;
                        if (!sub->queue.empty())
                        {
                            line += " " + sub->queue;
                        }
                        line += " " + std::to_string(sub->sid) + "\r\n";
                        lines.emplace_back(sub->sid, std::move(line));
                    }
                    if (!lines.empty())
                    {
                        if (std::shared_ptr<Runtime> rt = client->runtime.lock())
                        {
                            asio::post(client->binding.io(), [client, lines = std::move(lines)]() mutable {
                                if (client->io_closed.load())
                                {
                                    return;
                                }
                                for (auto& entry : lines)
                                {
                                    NatsIoRoute route;
                                    route.is_request = false;
                                    client->routes[entry.first] = route;
                                    client->queue_raw(std::move(entry.second));
                                }
                            });
                        }
                    }
                }
                if (event->reconnect)
                {
                    invoke_client_self(L, client, client->on_reconnect_ref, nullptr);
                }
                else
                {
                    invoke_client_self(L, client, client->on_connect_ref, nullptr);
                }
                return true;
            }
            if (auto* event = std::get_if<NatsMessageEvent>(&payload))
            {
                client->dispatch_subscription_message(L, event->sid, event->subject, event->reply, event->payload, event->headers, event->status);
                return true;
            }
            return false;
        }

        void NatsClientState::post_error(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientErrorEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::post_disconnect(const std::string& code, const std::string& message)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientDisconnectEvent event;
            event.target = make_event_target(*this);
            event.code = code;
            event.message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::post_reconnect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = true;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::post_connect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = false;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                tls_stream->async_read_some(buffer, std::move(handler));
                return;
            }
#endif
            tcp_socket.async_read_some(buffer, std::move(handler));
        }

        void NatsClientState::async_write_all(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
        {
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                asio::async_write(*tls_stream, buffer, std::move(handler));
                return;
            }
#endif
            asio::async_write(tcp_socket, buffer, std::move(handler));
        }

        void NatsClientState::close_socket()
        {
            connect_generation.fetch_add(1, std::memory_order_relaxed);
            connect_timer.cancel();
            reconnect_timer.cancel();
            asio::error_code ec;
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                asio::error_code stream_ec;
                tls_stream->lowest_layer().close(stream_ec);
            }
#endif
            if (tcp_socket.is_open())
            {
                tcp_socket.close(ec);
            }
        }

        void NatsClientState::queue_raw(std::string data)
        {
            if (io_closed.load() || data.empty())
            {
                return;
            }
            outbound.append_owned(std::move(data));
            if (!outbound.in_flight())
            {
                do_write();
            }
        }

        void NatsClientState::do_write()
        {
            if (!outbound.begin_write())
            {
                return;
            }
            constexpr std::size_t kCoalesceLimit = 64 * 1024;
            const std::size_t slice = outbound.next_slice_size(kCoalesceLimit);
            const std::uint64_t generation = outbound.generation();
            auto self = shared_from_this();
            async_write_all(asio::buffer(outbound.active_data(), slice), [self, generation](const asio::error_code& ec, std::size_t n) {
                if (generation != self->outbound.generation())
                {
                    self->outbound.complete_write(n, generation);
                    if (self->connect_sent && !self->io_closed.load() && self->outbound.has_pending())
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
                    self->terminate("io_error", ec.message(), self->connected.load());
                    return;
                }
                if (self->outbound.complete_write(n, generation))
                {
                    self->do_write();
                }
            });
        }

        void NatsClientState::fail_all_requests(const std::string& code, const std::string& message)
        {
            std::vector<NatsIoRoute> pending;
            pending.reserve(routes.size());
            for (auto& entry : routes)
            {
                pending.push_back(entry.second);
            }
            routes.clear();
            for (auto& route : pending)
            {
                if (route.is_request)
                {
                    if (auto request = route.request.lock())
                    {
                        request->settle_error(code, message);
                    }
                }
                else if (auto pull = route.pull.lock())
                {
                    pull->settle_error(code, message);
                }
            }
        }

        void NatsClientState::terminate(const char* code, const std::string& message, bool notify_disconnect)
        {
            bool expected = false;
            if (!terminating.compare_exchange_strong(expected, true))
            {
                return;
            }
            bool was_connected = connected.load();
            io_closed.store(true);
            connected.store(false);
            outbound.reset_generation();
            close_socket();
            fail_all_requests("connection_closed", message.empty() ? "connection closed" : message);
            if (closed.load())
            {
                link_status.store(k_nats_link_closed);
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
            if (!schedule_reconnect(code))
            {
                link_status.store(k_nats_link_disconnected);
            }
        }

        bool NatsClientState::schedule_reconnect(const char* code)
        {
            if (!reconnect_enabled || closed.load())
            {
                return false;
            }
            if (code != nullptr)
            {
                const std::string name(code);
                if (name == "tls_unavailable" || name == "tls_config" || name == "tls_error" || name == "protocol_error" || name == "internal")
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
            if (delay > 30000)
            {
                delay = 30000;
            }
            if (reconnect_jitter_ms > 0)
            {
                unsigned char bytes[4] = {};
                if (fill_secure_random(bytes, sizeof(bytes)))
                {
                    unsigned int value = static_cast<unsigned int>(bytes[0]) | (static_cast<unsigned int>(bytes[1]) << 8)
                        | (static_cast<unsigned int>(bytes[2]) << 16) | (static_cast<unsigned int>(bytes[3]) << 24);
                    delay += static_cast<long long>(value % static_cast<unsigned int>(reconnect_jitter_ms));
                }
            }
            ++reconnect_attempts;
            reconnecting = true;
            link_status.store(k_nats_link_connecting);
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

        void NatsClientState::start_reconnect()
        {
            if (closed.load())
            {
                link_status.store(k_nats_link_closed);
                return;
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                link_status.store(k_nats_link_disconnected);
                return;
            }
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            connect_sent = false;
            inbound.clear();
            has_pending_msg = false;
            pending_sid = 0;
            pending_subject.clear();
            pending_reply.clear();
            pending_size = 0;
            pending_header_size = 0;
            pending_has_headers = false;
            outbound.reset_generation();
            ping_markers.clear();
            asio::error_code ec;
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                tls_stream->lowest_layer().close(ec);
                tls_stream.reset();
            }
#endif
            if (tcp_socket.is_open())
            {
                tcp_socket.close(ec);
            }
            tcp_socket = asio::ip::tcp::socket(binding.io());
            start_connect();
        }

        void NatsClientState::shutdown_on_io()
        {
            io_closed.store(true);
            connected.store(false);
            link_status.store(k_nats_link_closed);
            outbound.reset_generation();
            close_socket();
            fail_all_requests("connection_closed", "client closed");
            clear_secrets();
        }

        void NatsClientState::manual_disconnect()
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
            fail_all_requests("connection_closed", "client disconnected");
            ping_markers.clear();
            connect_sent = false;
            has_pending_msg = false;
            pending_sid = 0;
            pending_subject.clear();
            pending_reply.clear();
            pending_size = 0;
            pending_header_size = 0;
            pending_has_headers = false;
            ever_connected = false;
            reconnecting = false;
            reconnect_attempts = 0;
            terminating.store(false);
        }

        void NatsClientState::start_manual_connect()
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
            connect_sent = false;
            inbound.clear();
            has_pending_msg = false;
            pending_sid = 0;
            pending_subject.clear();
            pending_reply.clear();
            pending_size = 0;
            pending_header_size = 0;
            pending_has_headers = false;
            outbound.reset_generation();
            ping_markers.clear();
            asio::error_code ec;
#if SELENITE_ENABLE_TLS
            if (tls_stream)
            {
                tls_stream->lowest_layer().close(ec);
                tls_stream.reset();
            }
#endif
            if (tcp_socket.is_open())
            {
                tcp_socket.close(ec);
            }
            tcp_socket = asio::ip::tcp::socket(binding.io());
            start_connect();
        }

        bool NatsClientState::request_connect()
        {
            if (closed.load())
            {
                return false;
            }
            int expected = k_nats_link_disconnected;
            if (!link_status.compare_exchange_strong(expected, k_nats_link_connecting))
            {
                return false;
            }
            auto self = shared_from_this();
            asio::post(binding.io(), [self]() { self->start_manual_connect(); });
            return true;
        }

        bool NatsClientState::request_disconnect()
        {
            if (closed.load())
            {
                return false;
            }
            int status = link_status.load();
            while (status == k_nats_link_connecting || status == k_nats_link_connected)
            {
                if (link_status.compare_exchange_weak(status, k_nats_link_disconnected))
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

        void NatsClientState::stop_transport()
        {
            auto self = shared_from_this();
            if (binding.io().stopped())
            {
                self->shutdown_on_io();
                return;
            }
            asio::post(binding.io(), [self]() { self->shutdown_on_io(); });
        }

        void NatsClientState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_connect_ref);
            unref_ref(L, on_disconnect_ref);
            unref_ref(L, on_reconnect_ref);
            unref_ref(L, on_error_ref);
        }

        void NatsClientState::clear_secrets()
        {
            has_auth_seed = false;
            secure_zero_memory(auth_seed.data(), auth_seed.size());
            auth_seed.fill(0);
            auth_public_key.clear();
            has_auth_jwt = false;
            secure_zero_string(auth_jwt);
            has_pass = false;
            secure_zero_string(pass);
            has_token = false;
            secure_zero_string(token);
        }

        NatsClientState::~NatsClientState()
        {
            io_closed.store(true);
            close_socket();
            clear_secrets();
        }

        void NatsClientState::cancel_request(const std::shared_ptr<NatsRequest>& request)
        {
            request->finished.store(true);
            auto self = shared_from_this();
            if (binding.io().stopped())
            {
                if (request->timer)
                {
                    request->timer->cancel();
                    request->timer.reset();
                }
                routes.erase(request->sid);
                return;
            }
            asio::post(binding.io(), [self, request]() {
                if (request->timer)
                {
                    request->timer->cancel();
                    request->timer.reset();
                }
                self->routes.erase(request->sid);
                if (!self->io_closed.load())
                {
                    std::string line = "UNSUB " + std::to_string(request->sid) + "\r\n";
                    self->queue_raw(std::move(line));
                }
            });
        }

        void NatsClientState::post_unsubscribe(std::uint64_t sid, long max_msgs)
        {
            auto self = shared_from_this();
            asio::post(binding.io(), [self, sid, max_msgs]() {
                self->routes.erase(sid);
                if (self->io_closed.load())
                {
                    return;
                }
                std::string line = "UNSUB " + std::to_string(sid);
                if (max_msgs > 0)
                {
                    line += " " + std::to_string(max_msgs);
                }
                line += "\r\n";
                self->queue_raw(std::move(line));
            });
        }

        void NatsClientState::forget_request(std::uint64_t sid, const std::shared_ptr<NatsRequest>& request)
        {
            auto it = requests_by_sid.find(sid);
            if (it != requests_by_sid.end() && it->second == request)
            {
                requests_by_sid.erase(it);
            }
        }

        void NatsClientState::do_read()
        {
            if (io_closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            async_read_some(asio::buffer(read_buffer), [self, generation](const asio::error_code& ec, std::size_t n) {
                if (self->io_closed.load() || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                if (ec)
                {
                    if (ec == asio::error::operation_aborted)
                    {
                        return;
                    }
                    bool was_connected = self->connected.load();
                    self->terminate(was_connected ? "connection_closed" : "connect_error", ec.message(), was_connected);
                    return;
                }
                if (n > 0)
                {
                    self->inbound.append(self->read_buffer.data(), n);
                    self->process_incoming();
                }
                if (!self->io_closed.load())
                {
                    self->do_read();
                }
            });
        }

        void NatsClientState::start_read()
        {
            do_read();
        }

        bool NatsClientState::parse_msg_line(std::string_view line)
        {
            std::string_view tokens[6];
            const std::size_t count = split_space_views(line, tokens, 6);
            if (count < 4 || count > 5)
            {
                terminate("protocol_error", "malformed MSG", connected.load());
                return false;
            }
            std::uint64_t parsed_size = 0;
            std::uint64_t sid = 0;
            if (!parse_u64_token(tokens[count - 1], parsed_size) || !parse_u64_token(tokens[2], sid))
            {
                terminate("protocol_error", "malformed MSG", connected.load());
                return false;
            }
            if (parsed_size > inbound_payload_limit())
            {
                terminate("protocol_error", "message exceeds max_payload", connected.load());
                return false;
            }
            pending_subject.assign(tokens[1].data(), tokens[1].size());
            pending_sid = sid;
            if (count == 5)
            {
                pending_reply.assign(tokens[3].data(), tokens[3].size());
            }
            else
            {
                pending_reply.clear();
            }
            pending_size = static_cast<std::size_t>(parsed_size);
            pending_header_size = 0;
            pending_has_headers = false;
            has_pending_msg = true;
            return true;
        }

        bool NatsClientState::parse_hmsg_line(std::string_view line)
        {
            std::string_view tokens[7];
            const std::size_t count = split_space_views(line, tokens, 7);
            if (count < 5 || count > 6)
            {
                terminate("protocol_error", "malformed HMSG", connected.load());
                return false;
            }
            std::uint64_t parsed_header = 0;
            std::uint64_t parsed_total = 0;
            std::uint64_t sid = 0;
            if (count == 5)
            {
                pending_reply.clear();
                if (!parse_u64_token(tokens[3], parsed_header) || !parse_u64_token(tokens[4], parsed_total))
                {
                    terminate("protocol_error", "malformed HMSG", connected.load());
                    return false;
                }
            }
            else
            {
                pending_reply.assign(tokens[3].data(), tokens[3].size());
                if (!parse_u64_token(tokens[4], parsed_header) || !parse_u64_token(tokens[5], parsed_total))
                {
                    terminate("protocol_error", "malformed HMSG", connected.load());
                    return false;
                }
            }
            if (!parse_u64_token(tokens[2], sid))
            {
                terminate("protocol_error", "malformed HMSG", connected.load());
                return false;
            }
            if (parsed_header > parsed_total)
            {
                terminate("protocol_error", "malformed HMSG", connected.load());
                return false;
            }
            if (parsed_total > inbound_payload_limit())
            {
                terminate("protocol_error", "message exceeds max_payload", connected.load());
                return false;
            }
            pending_subject.assign(tokens[1].data(), tokens[1].size());
            pending_sid = sid;
            pending_size = static_cast<std::size_t>(parsed_total);
            pending_header_size = static_cast<std::size_t>(parsed_header);
            pending_has_headers = true;
            has_pending_msg = true;
            return true;
        }

        bool NatsClientState::handle_line(std::string_view line)
        {
            if (line.rfind("HMSG ", 0) == 0)
            {
                return parse_hmsg_line(line);
            }
            if (line.rfind("MSG ", 0) == 0)
            {
                return parse_msg_line(line);
            }
            if (line == "PING")
            {
                queue_raw("PONG\r\n");
                return true;
            }
            if (line == "PONG")
            {
                on_pong();
                return true;
            }
            if (line.rfind("-ERR", 0) == 0)
            {
                std::string message = line.size() > 5 ? std::string(line.substr(5)) : std::string("server error");
                post_error("nats_error", message);
                return true;
            }
            if (line.rfind("+OK", 0) == 0)
            {
                return true;
            }
            if (line.rfind("INFO", 0) == 0)
            {
                handle_info(line.size() > 4 ? std::string(line.substr(5)) : std::string());
                return true;
            }
            return true;
        }

        void NatsClientState::handle_info(const std::string& body)
        {
            try
            {
                if (!body.empty())
                {
                    json info = json::parse(body);
                    if (!tls && info.value("tls_required", false))
                    {
                        terminate("tls_error", "server requires TLS", false);
                        return;
                    }
                    if (info.contains("max_payload") && info["max_payload"].is_number())
                    {
                        max_payload = info["max_payload"].get<std::size_t>();
                    }
                    if (info.contains("nonce") && info["nonce"].is_string())
                    {
                        info_nonce = info["nonce"].get<std::string>();
                    }
                    else
                    {
                        info_nonce.clear();
                    }
                }
            }
            catch (const std::exception&)
            {
            }
            if (!connect_sent)
            {
                send_connect();
            }
        }

        void NatsClientState::send_connect()
        {
            connect_sent = true;
            json options;
            options["verbose"] = false;
            options["pedantic"] = false;
            options["lang"] = "lua";
            options["protocol"] = 1;
            options["headers"] = true;
            if (has_name)
            {
                options["name"] = name;
            }
            if (has_auth_jwt)
            {
                options["jwt"] = auth_jwt;
                if (!info_nonce.empty() && has_auth_seed)
                {
                    std::array<unsigned char, 64> signature{};
                    if (!ed25519_sign(auth_seed, info_nonce, signature))
                    {
                        terminate("internal", "could not sign server nonce", false);
                        return;
                    }
                    options["sig"] = base64url_encode_nopad(signature.data(), signature.size());
                }
            }
            else if (has_auth_seed)
            {
                options["nkey"] = auth_public_key;
                if (!info_nonce.empty())
                {
                    std::array<unsigned char, 64> signature{};
                    if (!ed25519_sign(auth_seed, info_nonce, signature))
                    {
                        terminate("internal", "could not sign server nonce", false);
                        return;
                    }
                    options["sig"] = base64url_encode_nopad(signature.data(), signature.size());
                }
            }
            else if (has_token)
            {
                options["auth_token"] = token;
            }
            else if (has_user)
            {
                options["user"] = user;
                if (has_pass)
                {
                    options["pass"] = pass;
                }
            }
            std::string line = "CONNECT " + options.dump() + "\r\n";
            queue_raw(std::move(line));

            PingMarker marker;
            marker.kind = PingKind::connect;
            ping_markers.push_back(marker);
            queue_raw("PING\r\n");
        }

        void NatsClientState::on_pong()
        {
            if (ping_markers.empty())
            {
                return;
            }
            PingMarker marker = ping_markers.front();
            ping_markers.pop_front();
            switch (marker.kind)
            {
                case PingKind::connect:
                    if (!connected.exchange(true))
                    {
                        connect_timer.cancel();
                        reconnect_attempts = 0;
                        link_status.store(k_nats_link_connected);
                        bool was_reconnect = reconnecting && ever_connected;
                        reconnecting = false;
                        ever_connected = true;
                        if (was_reconnect)
                        {
                            post_reconnect();
                        }
                        else
                        {
                            post_connect();
                        }
                    }
                    break;
                case PingKind::flush:
                    if (auto flush = marker.flush.lock())
                    {
                        flush->settle_ok();
                    }
                    break;
                default:
                    break;
            }
        }

        void NatsClientState::deliver_message(
            std::uint64_t sid, std::string subject, std::string reply, std::string payload, std::vector<std::pair<std::string, std::string>> headers,
            int status)
        {
            if (io_closed.load())
            {
                return;
            }
            auto it = routes.find(sid);
            if (it != routes.end() && it->second.is_request)
            {
                auto request = it->second.request.lock();
                routes.erase(it);
                if (request)
                {
                    request->settle_response(std::move(subject), std::move(reply), std::move(payload), std::move(headers), status);
                    if (!io_closed.load())
                    {
                        std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                        queue_raw(std::move(line));
                    }
                }
                return;
            }
            if (it != routes.end())
            {
                auto pull = it->second.pull.lock();
                if (pull)
                {
                    NatsPull::Message message;
                    message.subject = std::move(subject);
                    message.reply = std::move(reply);
                    message.payload = std::move(payload);
                    message.headers = std::move(headers);
                    message.status = status;
                    pull->add_message(std::move(message));
                    return;
                }
            }

            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            NatsMessageEvent event;
            event.target = make_event_target(*this);
            event.sid = sid;
            event.subject = std::move(subject);
            event.reply = std::move(reply);
            event.payload = std::move(payload);
            event.headers = std::move(headers);
            event.status = status;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsClientState::dispatch_subscription_message(
            lua_State* L, std::uint64_t sid, const std::string& subject, const std::string& reply, const std::string& payload,
            const std::vector<std::pair<std::string, std::string>>& headers, int status)
        {
            if (closed.load())
            {
                return;
            }
            auto it = subscriptions_by_sid.find(sid);
            if (it == subscriptions_by_sid.end())
            {
                return;
            }
            std::shared_ptr<NatsSubscription> sub = it->second;
            if (!sub || !sub->active)
            {
                return;
            }
            if (sub->on_message_ref == LUA_NOREF || sub->on_message_ref == LUA_REFNIL || sub->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, sub->on_message_ref);
            if (!push_self_reference(L, sub->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            if (!sub->kv_prefix.empty())
            {
                std::string key = subject;
                if (key.size() > sub->kv_prefix.size() && key.compare(0, sub->kv_prefix.size(), sub->kv_prefix) == 0)
                {
                    key = key.substr(sub->kv_prefix.size());
                }
                long long revision = std::strtoll(header_value(headers, "Nats-Sequence").c_str(), nullptr, 10);
                std::string operation = header_value(headers, "KV-Operation");
                if (operation.empty())
                {
                    operation = "PUT";
                }
                lua_createtable(L, 0, 4);
                push_string(L, key);
                lua_setfield(L, -2, "key");
                push_string(L, payload);
                lua_setfield(L, -2, "value");
                push_lua_integer(L, static_cast<long long>(revision));
                lua_setfield(L, -2, "revision");
                push_string(L, operation);
                lua_setfield(L, -2, "operation");
            }
            else if (sub->jetstream)
            {
                auto message = std::make_shared<NatsJsMessage>();
                message->subject = subject;
                message->reply = reply;
                message->payload = payload;
                message->headers = headers;
                message->client = sub->client;
                push_js_message_userdata(L, message);
            }
            else
            {
                lua_createtable(L, 0, 5);
                push_string(L, subject);
                lua_setfield(L, -2, "subject");
                if (reply.empty())
                {
                    lua_pushnil(L);
                }
                else
                {
                    push_string(L, reply);
                }
                lua_setfield(L, -2, "reply");
                push_string(L, payload);
                lua_setfield(L, -2, "data");
                push_header_table(L, headers);
                lua_setfield(L, -2, "headers");
                lua_pushinteger(L, static_cast<lua_Integer>(status));
                lua_setfield(L, -2, "status");
            }
            pcall_callback(L, 2, 0, "nats on_message");
            lua_settop(L, top);
        }

        void NatsClientState::process_incoming()
        {
            std::size_t offset = 0;
            const std::string_view buffer = inbound.view();
            const std::size_t size = buffer.size();
            while (true)
            {
                if (has_pending_msg)
                {
                    const std::size_t available = size - offset;
                    if (available < pending_size || available - pending_size < 2)
                    {
                        break;
                    }
                    std::vector<std::pair<std::string, std::string>> headers;
                    int status = 0;
                    std::size_t body_offset = offset;
                    std::size_t body_size = pending_size;
                    if (pending_has_headers && pending_header_size > 0)
                    {
                        if (!parse_raw_headers(buffer.substr(offset, pending_header_size), headers, status))
                        {
                            if (offset > 0)
                            {
                                inbound.consume(offset);
                            }
                            terminate("protocol_error", "malformed header block", connected.load());
                            return;
                        }
                        body_offset += pending_header_size;
                        body_size -= pending_header_size;
                    }
                    std::string payload(buffer.substr(body_offset, body_size));
                    offset += pending_size + 2;
                    has_pending_msg = false;
                    deliver_message(
                        pending_sid, std::move(pending_subject), std::move(pending_reply), std::move(payload), std::move(headers), status);
                    if (io_closed.load())
                    {
                        if (offset > 0)
                        {
                            inbound.consume(offset);
                        }
                        return;
                    }
                    continue;
                }

                const std::size_t crlf = buffer.find("\r\n", offset);
                if (crlf == std::string_view::npos)
                {
                    if (size - offset > k_nats_max_line)
                    {
                        if (offset > 0)
                        {
                            inbound.consume(offset);
                        }
                        terminate("protocol_error", "control line too long", connected.load());
                        return;
                    }
                    break;
                }
                const std::string_view line = buffer.substr(offset, crlf - offset);
                offset = crlf + 2;
                if (!handle_line(line))
                {
                    if (offset > 0)
                    {
                        inbound.consume(offset);
                    }
                    return;
                }
            }
            if (offset > 0)
            {
                inbound.consume(offset);
            }
            inbound.compact();
        }

        void NatsClientState::after_tcp_connect()
        {
            if (io_closed.load())
            {
                return;
            }
#if SELENITE_ENABLE_TLS
            if (tls)
            {
                try
                {
                    auto stream = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(std::move(tcp_socket), *tls_context);
                    if (!server_name.empty())
                    {
                        SSL_set_tlsext_host_name(stream->native_handle(), server_name.c_str());
                    }
                    if (verify_tls)
                    {
                        stream->set_verify_mode(asio::ssl::verify_peer);
                        stream->set_verify_callback(asio::ssl::host_name_verification(server_name));
                    }
                    else
                    {
                        stream->set_verify_mode(asio::ssl::verify_none);
                    }
                    attach_client_tls_session(stream->native_handle(), tls_session);
                    tls_stream = std::move(stream);
                    auto self = shared_from_this();
                    const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
                    tls_stream->async_handshake(asio::ssl::stream_base::client, [self, generation](const asio::error_code& ec) {
                        if (self->io_closed.load() || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                        {
                            return;
                        }
                        if (ec)
                        {
                            self->terminate("tls_error", ec.message(), false);
                            return;
                        }
                        capture_client_tls_session(self->tls_stream->native_handle(), self->tls_session);
                        self->begin_protocol();
                    });
                    return;
                }
                catch (const std::exception& e)
                {
                    terminate("tls_error", e.what(), false);
                    return;
                }
            }
#else
            if (tls)
            {
                terminate("tls_unavailable", "tls:// requires a build with TLS support", false);
                return;
            }
#endif
            begin_protocol();
        }

        void NatsClientState::begin_protocol()
        {
            if (io_closed.load())
            {
                return;
            }
            start_read();
        }

        void NatsClientState::start_connect()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                terminate("internal", "no runtime", false);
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
            auto resolver = std::make_shared<asio::ip::tcp::resolver>(binding.io());
            std::string host_value = host;
            std::string service = std::to_string(port);
            resolver->async_resolve(
                host_value, service, [self, resolver, generation](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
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
                        self->tcp_socket, results, [self, generation](const asio::error_code& connect_ec, const asio::ip::tcp::endpoint&) {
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
                            self->tcp_socket.set_option(asio::ip::tcp::no_delay(true), option_ec);
                            self->after_tcp_connect();
                        });
                });
        }

        int nats_client_publish(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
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

            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);
            std::string payload(payload_value, payload_len);

            std::string reply;
            std::string header_block;
            bool has_headers = false;
            bool flush = false;
            if (lua_istable(L, 4))
            {
                table_string(L, 4, "reply", reply);
                flush = table_bool(L, 4, "flush", false);
                lua_getfield(L, 4, "headers");
                if (lua_istable(L, -1))
                {
                    bool ok = false;
                    header_block = build_header_block(L, lua_gettop(L), ok);
                    if (!ok)
                    {
                        lua_pop(L, 1);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    has_headers = !header_block.empty();
                }
                lua_pop(L, 1);
            }
            if (!reply.empty() && !valid_subject_token(reply))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t max_payload = state->max_payload.load();
            if (payload.size() > max_payload || header_block.size() > max_payload - payload.size())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string message;
            if (has_headers)
            {
                std::size_t total = header_block.size() + payload.size();
                message = "HPUB " + subject;
                if (!reply.empty())
                {
                    message += " " + reply;
                }
                message += " " + std::to_string(header_block.size()) + " " + std::to_string(total) + "\r\n";
                message += header_block;
                message += payload;
                message += "\r\n";
            }
            else
            {
                message = "PUB " + subject;
                if (!reply.empty())
                {
                    message += " " + reply;
                }
                message += " " + std::to_string(payload.size()) + "\r\n";
                message += payload;
                message += "\r\n";
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto self = state;
            asio::post(state->binding.io(), [self, message = std::move(message), flush]() mutable {
                self->queue_raw(std::move(message));
                if (flush)
                {
                    NatsClientState::PingMarker marker;
                    marker.kind = NatsClientState::PingKind::noop;
                    self->ping_markers.push_back(marker);
                    self->queue_raw("PING\r\n");
                }
            });
            lua_pushboolean(L, 1);
            return 1;
        }

        std::shared_ptr<NatsSubscription> nats_subscribe_internal(
            const std::shared_ptr<NatsClientState>& state, const std::shared_ptr<Runtime>& rt, const std::string& subject, const std::string& queue,
            int on_message_ref, bool jetstream, const std::string& kv_prefix)
        {
            auto sub = std::make_shared<NatsSubscription>();
            sub->id = rt->next_id.fetch_add(1);
            sub->sid = state->next_sid.fetch_add(1);
            sub->subject = subject;
            sub->queue = queue;
            sub->on_message_ref = on_message_ref;
            sub->jetstream = jetstream;
            sub->kv_prefix = kv_prefix;
            sub->client = state;
            sub->active = true;
            state->subscriptions_by_sid[sub->sid] = sub;

            std::string line = "SUB " + subject;
            if (!queue.empty())
            {
                line += " " + queue;
            }
            line += " " + std::to_string(sub->sid) + "\r\n";
            auto self = state;
            std::uint64_t sid = sub->sid;
            asio::post(state->binding.io(), [self, sid, line = std::move(line)]() mutable {
                NatsIoRoute route;
                route.is_request = false;
                self->routes[sid] = route;
                self->queue_raw(std::move(line));
            });
            return sub;
        }

        int nats_client_subscribe(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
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

            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string queue;
            int on_message_ref = LUA_NOREF;
            if (lua_istable(L, 3))
            {
                table_string(L, 3, "queue", queue);
                on_message_ref = take_handler(L, 3, "on_message");
            }
            if (!queue.empty() && !valid_subject_token(queue))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto sub = nats_subscribe_internal(state, rt, subject, queue, on_message_ref, false);
            push_subscription_userdata(L, sub);
            return 1;
        }

        std::shared_ptr<NatsRequest> nats_start_request(
            const std::shared_ptr<NatsClientState>& state, const std::shared_ptr<Runtime>& rt, const std::string& subject, const std::string& payload,
            long timeout_ms, const std::string& header_block)
        {
            auto request = std::make_shared<NatsRequest>();
            request->id = rt->next_id.fetch_add(1);
            request->sid = state->next_sid.fetch_add(1);
            request->inbox = state->inbox_prefix + "." + random_token();
            request->runtime = rt;
            request->client = state;
            rt->add_aux_handle(request);
            state->requests_by_sid[request->sid] = request;

            std::size_t max_payload = state->max_payload.load();
            if (payload.size() > max_payload || header_block.size() > max_payload - payload.size())
            {
                state->requests_by_sid.erase(request->sid);
                request->settle_error("invalid_argument", "payload exceeds max_payload");
                return request;
            }
            if (request->inbox.size() <= state->inbox_prefix.size() + 1)
            {
                state->requests_by_sid.erase(request->sid);
                request->settle_error("internal_error", "could not generate an inbox token");
                return request;
            }

            std::string sub_line = "SUB " + request->inbox + " " + std::to_string(request->sid) + "\r\n";
            std::string pub_line;
            if (header_block.empty())
            {
                pub_line = "PUB " + subject + " " + request->inbox + " " + std::to_string(payload.size()) + "\r\n" + payload + "\r\n";
            }
            else
            {
                std::size_t total = header_block.size() + payload.size();
                pub_line = "HPUB " + subject + " " + request->inbox + " " + std::to_string(header_block.size()) + " " + std::to_string(total) + "\r\n"
                    + header_block + payload + "\r\n";
            }
            auto self = state;
            std::uint64_t sid = request->sid;
            asio::post(
                state->binding.io(), [self, request, sid, timeout_ms, sub_line = std::move(sub_line), pub_line = std::move(pub_line)]() mutable {
                    if (self->io_closed.load())
                    {
                        request->settle_error("connection_closed", "connection closed");
                        return;
                    }
                    NatsIoRoute route;
                    route.is_request = true;
                    route.request = request;
                    self->routes[sid] = route;
                    self->queue_raw(std::move(sub_line));
                    self->queue_raw(std::move(pub_line));
                    if (timeout_ms > 0)
                    {
                        auto timer = std::make_shared<asio::steady_timer>(self->binding.io());
                        timer->expires_after(std::chrono::milliseconds(timeout_ms));
                        std::weak_ptr<NatsRequest> weak_request = request;
                        timer->async_wait([self, weak_request, sid](const asio::error_code& ec) {
                            if (ec || self->io_closed.load())
                            {
                                return;
                            }
                            auto active = weak_request.lock();
                            if (!active)
                            {
                                return;
                            }
                            active->settle_error("timeout", "request timed out");
                            self->routes.erase(sid);
                            if (!self->io_closed.load())
                            {
                                std::string line = "UNSUB " + std::to_string(sid) + "\r\n";
                                self->queue_raw(std::move(line));
                            }
                        });
                        request->timer = timer;
                    }
                });
            return request;
        }

        void NatsConsumeOp::start()
        {
            if (!client || client->closed.load() || client->io_closed.load())
            {
                finish(false, std::string(), "closed", "client is closed");
                return;
            }
            if (!client->connected.load())
            {
                finish(false, std::string(), "not_connected", "client is not connected");
                return;
            }
            if (!create_consumer && !deliver_subject.empty())
            {
                finish(true, deliver_subject, std::string(), std::string());
                return;
            }
            std::string subject;
            std::string payload;
            if (create_consumer)
            {
                if (deliver_subject.empty())
                {
                    deliver_subject = client->inbox_prefix + "." + random_token();
                    if (deliver_subject.size() <= client->inbox_prefix.size() + 1)
                    {
                        finish(false, std::string(), "internal", "could not generate a deliver subject");
                        return;
                    }
                }
                if (!valid_literal_subject(deliver_subject))
                {
                    finish(false, std::string(), "invalid_argument", "invalid deliver_subject");
                    return;
                }
                config["deliver_subject"] = deliver_subject;
                subject = "$JS.API.CONSUMER.CREATE." + stream + "." + consumer;
                payload = config.dump();
            }
            else
            {
                if (!deliver_subject.empty() && !valid_literal_subject(deliver_subject))
                {
                    finish(false, std::string(), "invalid_argument", "invalid deliver_subject");
                    return;
                }
                subject = "$JS.API.CONSUMER.INFO." + stream + "." + consumer;
            }
            request = nats_start_request(client, runtime, subject, payload, timeout_ms, std::string());
            request->internal = true;
            auto self = shared_from_this();
            request->native_completion = [self](const NatsCompletion& completion) { self->on_request(completion); };
        }

        void NatsConsumeOp::on_request(const NatsCompletion& completion)
        {
            if (completion.type != NatsCompletion::kind::response)
            {
                finish(false, std::string(), completion.error_code.empty() ? "connection_closed" : completion.error_code, completion.error_message);
                return;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (completion.status >= 300)
            {
                std::string message = "jetstream api status " + std::to_string(completion.status);
                if (parsed.is_object())
                {
                    auto error = parsed.find("error");
                    if (error != parsed.end() && error->is_object())
                    {
                        auto description = error->find("description");
                        if (description != error->end() && description->is_string())
                        {
                            message = description->get<std::string>();
                        }
                    }
                }
                finish(false, std::string(), "api_error", message);
                return;
            }
            if (parsed.is_discarded() || !parsed.is_object())
            {
                finish(false, std::string(), "invalid_response", "jetstream response is not valid json");
                return;
            }
            auto error = parsed.find("error");
            if (error != parsed.end() && !error->is_null())
            {
                std::string message = "jetstream api error";
                if (error->is_object())
                {
                    auto description = error->find("description");
                    if (description != error->end() && description->is_string())
                    {
                        message = description->get<std::string>();
                    }
                }
                finish(false, std::string(), "api_error", message);
                return;
            }
            std::string subject;
            if (create_consumer)
            {
                auto config_it = parsed.find("config");
                if (config_it != parsed.end() && config_it->is_object())
                {
                    auto deliver = config_it->find("deliver_subject");
                    if (deliver != config_it->end() && deliver->is_string())
                    {
                        subject = deliver->get<std::string>();
                    }
                }
                if (subject.empty())
                {
                    subject = deliver_subject;
                }
            }
            else
            {
                auto config_it = parsed.find("config");
                if (config_it != parsed.end() && config_it->is_object())
                {
                    auto deliver = config_it->find("deliver_subject");
                    if (deliver != config_it->end() && deliver->is_string())
                    {
                        subject = deliver->get<std::string>();
                    }
                }
            }
            if (subject.empty() || !valid_literal_subject(subject))
            {
                finish(false, std::string(), "invalid_argument", "consumer has no deliver_subject");
                return;
            }
            finish(true, subject, std::string(), std::string());
        }

        void NatsConsumeOp::finish(bool ok, const std::string& subject, const std::string& code, const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            std::shared_ptr<Runtime> rt = runtime;
            if (!rt || rt->closed.load())
            {
                return;
            }
            NatsConsumeResultEvent event;
            event.target = make_event_target(*this);
            event.ok = ok;
            event.deliver_subject = subject;
            event.error_code = code;
            event.error_message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsConsumeOp::release(lua_State* L)
        {
            finished.store(true);
            if (runtime)
            {
                if (auto self = weak_from_this().lock())
                {
                    runtime->retire_event_target(self);
                }
            }
            else
            {
                closed.store(true);
            }
            unref_ref(L, resume_ref);
            unref_ref(L, on_message_ref);
            unref_self_reference(L, self_ref);
        }

        bool NatsConsumeOp::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<NatsConsumeResultEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<NatsConsumeOp> op = std::static_pointer_cast<NatsConsumeOp>(self);
            int resume = op->resume_ref;
            op->resume_ref = LUA_NOREF;
            if (resume != LUA_NOREF && resume != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, resume);
                if (event->ok)
                {
                    auto sub = nats_subscribe_internal(op->client, op->runtime, event->deliver_subject, op->queue, op->on_message_ref, true);
                    op->on_message_ref = LUA_NOREF;
                    push_subscription_userdata(L, sub);
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, event->error_code, event->error_message, 0);
                }
                pcall_callback(L, event->ok ? 1 : 2, 0, "nats consume");
                lua_settop(L, top);
                luaL_unref(L, LUA_REGISTRYINDEX, resume);
            }
            unref_ref(L, op->on_message_ref);
            unref_self_reference(L, op->self_ref);
            if (auto rt = op->runtime)
            {
                rt->retire_event_target(op);
            }
            return true;
        }

        bool nats_publish_raw(const std::shared_ptr<NatsClientState>& state, const std::string& subject, const std::string& payload)
        {
            if (!state || state->closed.load() || !state->connected.load() || !valid_subject_token(subject))
            {
                return false;
            }
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                return false;
            }
            std::string message = "PUB " + subject + " " + std::to_string(payload.size()) + "\r\n" + payload + "\r\n";
            auto self = state;
            asio::post(state->binding.io(), [self, message = std::move(message)]() mutable { self->queue_raw(std::move(message)); });
            return true;
        }

        int nats_client_request(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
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

            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);
            std::string payload(payload_value, payload_len);
            if (payload.size() > state->max_payload.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            long timeout_ms = k_nats_default_request_timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", k_nats_default_request_timeout_ms);
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto request = nats_start_request(state, rt, subject, payload, timeout_ms, std::string());
            push_state_userdata(L, request, "selenite.nats.request");
            return 1;
        }

        int nats_client_flush(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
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
            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto flush = std::make_shared<NatsFlush>();
            flush->id = rt->next_id.fetch_add(1);
            flush->runtime = rt;
            flush->client = state;
            rt->add_aux_handle(flush);
            if (lua_istable(L, 2))
            {
                flush->on_response_ref = take_handler(L, 2, "on_response");
                flush->on_error_ref = take_handler(L, 2, "on_error");
            }

            auto self = state;
            asio::post(state->binding.io(), [self, flush]() {
                if (self->io_closed.load())
                {
                    flush->settle_error("closed", "client closed");
                    return;
                }
                NatsClientState::PingMarker marker;
                marker.kind = NatsClientState::PingKind::flush;
                marker.flush = flush;
                self->ping_markers.push_back(marker);
                self->queue_raw("PING\r\n");
            });

            push_state_userdata(L, flush, "selenite.nats.flush");
            return 1;
        }

        int nats_client_connect(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, state->request_connect() ? 1 : 0);
            return 1;
        }

        int nats_client_disconnect(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            lua_pushboolean(L, state->request_disconnect() ? 1 : 0);
            return 1;
        }

        int nats_client_set_handler(lua_State* L, int NatsClientState::* slot)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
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

        int nats_client_close(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->link_status.store(k_nats_link_closed);
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "publish") == 0)
                {
                    fn = &nats_client_publish;
                }
                else if (std::strcmp(key, "subscribe") == 0)
                {
                    fn = &nats_client_subscribe;
                }
                else if (std::strcmp(key, "request") == 0)
                {
                    fn = &nats_client_request;
                }
                else if (std::strcmp(key, "flush") == 0)
                {
                    fn = &nats_client_flush;
                }
                else if (std::strcmp(key, "jetstream") == 0)
                {
                    fn = &js_handle_new;
                }
                else if (std::strcmp(key, "kv") == 0)
                {
                    fn = &kv_handle_new;
                }
                else if (std::strcmp(key, "object_store") == 0)
                {
                    fn = &object_handle_new;
                }
                else if (std::strcmp(key, "connect") == 0)
                {
                    fn = &nats_client_connect;
                }
                else if (std::strcmp(key, "disconnect") == 0)
                {
                    fn = &nats_client_disconnect;
                }
                else if (std::strcmp(key, "on_connect") == 0)
                {
                    fn = [](lua_State* L) { return nats_client_set_handler(L, &NatsClientState::on_connect_ref); };
                }
                else if (std::strcmp(key, "on_disconnect") == 0)
                {
                    fn = [](lua_State* L) { return nats_client_set_handler(L, &NatsClientState::on_disconnect_ref); };
                }
                else if (std::strcmp(key, "on_reconnect") == 0)
                {
                    fn = [](lua_State* L) { return nats_client_set_handler(L, &NatsClientState::on_reconnect_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return nats_client_set_handler(L, &NatsClientState::on_error_ref); };
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &nats_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
                        push_lua_unsigned(L, static_cast<unsigned long long>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_connected") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
                        lua_pushboolean(L, (!state->closed.load() && state->connected.load()) ? 1 : 0);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
                        int status = state->link_status.load();
                        if (state->closed.load() || status == k_nats_link_closed)
                        {
                            lua_pushstring(L, "closed");
                        }
                        else if (status == k_nats_link_disconnected)
                        {
                            lua_pushstring(L, "disconnected");
                        }
                        else if (status == k_nats_link_connected && state->connected.load())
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

        int nats_client_gc(lua_State* L)
        {
            return state_gc<NatsClientState>(L);
        }

        std::shared_ptr<NatsJsState> check_js(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsJsState>*>(luaL_checkudata(L, index, "selenite.nats.jetstream"))->state;
        }

        std::shared_ptr<NatsKvState> check_kv(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsKvState>*>(luaL_checkudata(L, index, "selenite.nats.kv"))->state;
        }

        std::shared_ptr<NatsPull> check_pull(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsPull>*>(luaL_checkudata(L, index, "selenite.nats.pull"))->state;
        }

        std::shared_ptr<NatsRequest> request_from_upvalue(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsRequest>*>(lua_touserdata(L, index))->state;
        }

        bool client_ready(lua_State* L, const std::shared_ptr<NatsClientState>& client)
        {
            if (!client || client->closed.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return false;
            }
            if (!client->connected.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "not_connected");
                return false;
            }
            return true;
        }

        bool claim_completion(NatsRequest& request, NatsCompletion& completion)
        {
            std::lock_guard<std::mutex> lock(request.mutex);
            if (request.completion.type == NatsCompletion::kind::none || request.completion.resumed)
            {
                return false;
            }
            request.completion.resumed = true;
            completion = request.completion;
            return true;
        }

        void NatsObjectOp::send_request(
            const std::string& subject, const std::string& payload, const std::string& headers, std::function<void(const NatsCompletion&)> callback)
        {
            request = nats_start_request(client, runtime, subject, payload, timeout_ms, headers);
            request->internal = true;
            request->native_completion = std::move(callback);
        }

        void NatsObjectOp::check_completion(const NatsCompletion& completion, bool& ok, std::string& code, std::string& message)
        {
            ok = false;
            if (completion.type != NatsCompletion::kind::response)
            {
                code = completion.error_code.empty() ? "connection_closed" : completion.error_code;
                message = completion.error_message;
                return;
            }
            if (completion.status >= 300)
            {
                code = "api_error";
                message = "jetstream api status " + std::to_string(completion.status);
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object())
                {
                    auto error = parsed.find("error");
                    if (error != parsed.end() && error->is_object())
                    {
                        auto description = error->find("description");
                        if (description != error->end() && description->is_string())
                        {
                            message = description->get<std::string>();
                        }
                    }
                }
                return;
            }
            if (!completion.payload.empty())
            {
                json parsed = json::parse(completion.payload, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object())
                {
                    auto error = parsed.find("error");
                    if (error != parsed.end() && !error->is_null())
                    {
                        code = "api_error";
                        message = "jetstream api error";
                        if (error->is_object())
                        {
                            auto description = error->find("description");
                            if (description != error->end() && description->is_string())
                            {
                                message = description->get<std::string>();
                            }
                        }
                        return;
                    }
                }
            }
            ok = true;
        }

        void NatsObjectOp::start()
        {
            if (!client || client->closed.load() || client->io_closed.load())
            {
                finish(type, false, std::string(), std::string(), "closed", "client is closed");
                return;
            }
            if (!client->connected.load())
            {
                finish(type, false, std::string(), std::string(), "not_connected", "client is not connected");
                return;
            }
            if (type == kind::create)
            {
                auto self = shared_from_this();
                send_request("$JS.API.STREAM.CREATE." + stream, config.dump(), std::string(), [self](const NatsCompletion& completion) {
                    bool ok = false;
                    std::string code;
                    std::string message;
                    self->check_completion(completion, ok, code, message);
                    if (!ok)
                    {
                        self->finish(kind::create, false, std::string(), std::string(), code, message);
                        return;
                    }
                    self->finish(kind::create, true, std::string(), completion.payload, std::string(), std::string());
                });
                return;
            }
            if (type == kind::put)
            {
                if (chunks_total == 0)
                {
                    send_put_meta();
                }
                else
                {
                    chunk_index = 0;
                    send_next_chunk();
                }
                return;
            }
            if (type == kind::list)
            {
                send_list_consumer();
                return;
            }
            begin_meta_fetch(type == kind::get ? stage::meta_get_get : (type == kind::delete_object ? stage::meta_get_delete : stage::meta_get_info));
        }

        void NatsObjectOp::begin_meta_fetch(stage next_stage)
        {
            current = next_stage;
            json payload;
            payload["last_by_subj"] = meta_subject;
            auto self = shared_from_this();
            send_request("$JS.API.STREAM.MSG.GET." + stream, payload.dump(), std::string(), [self](const NatsCompletion& completion) {
                self->handle_meta_response(completion);
            });
        }

        void NatsObjectOp::handle_meta_response(const NatsCompletion& completion)
        {
            if (completion.type != NatsCompletion::kind::response)
            {
                finish(
                    type, false, std::string(), std::string(), completion.error_code.empty() ? "connection_closed" : completion.error_code,
                    completion.error_message);
                return;
            }
            if (completion.status == 404)
            {
                finish(type, false, std::string(), std::string(), "not_found", "object not found");
                return;
            }
            if (completion.status >= 300)
            {
                finish(type, false, std::string(), std::string(), "api_error", "jetstream api status " + std::to_string(completion.status));
                return;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                finish(type, false, std::string(), std::string(), "invalid_response", "object metadata response is not valid json");
                return;
            }
            auto error = parsed.find("error");
            if (error != parsed.end() && !error->is_null())
            {
                long long api_code = 0;
                std::string description = "object not found";
                if (error->is_object())
                {
                    auto code = error->find("code");
                    if (code != error->end() && code->is_number())
                    {
                        api_code = code->get<long long>();
                    }
                    auto text = error->find("description");
                    if (text != error->end() && text->is_string())
                    {
                        description = text->get<std::string>();
                    }
                }
                if (api_code == 404 || api_code == 10037 || api_code == 10059 || description.find("not found") != std::string::npos)
                {
                    finish(type, false, std::string(), std::string(), "not_found", description);
                }
                else
                {
                    finish(type, false, std::string(), std::string(), "api_error", description);
                }
                return;
            }
            auto message = parsed.find("message");
            if (message == parsed.end() || !message->is_object())
            {
                finish(type, false, std::string(), std::string(), "not_found", "object not found");
                return;
            }
            std::string encoded_data;
            auto data = message->find("data");
            if (data != message->end() && data->is_string())
            {
                encoded_data = data->get<std::string>();
            }
            std::string metadata_text;
            if (!base64_decode_any(encoded_data, metadata_text))
            {
                finish(type, false, std::string(), std::string(), "invalid_response", "object metadata is not valid base64");
                return;
            }
            json parsed_meta = json::parse(metadata_text, nullptr, false);
            if (parsed_meta.is_discarded() || !parsed_meta.is_object())
            {
                finish(type, false, std::string(), std::string(), "invalid_response", "object metadata is not valid json");
                return;
            }
            meta = std::move(parsed_meta);
            auto time = message->find("time");
            if (time != message->end() && time->is_string())
            {
                meta["mtime"] = time->get<std::string>();
            }
            bool deleted = false;
            auto deleted_it = meta.find("deleted");
            if (deleted_it != meta.end())
            {
                if (!deleted_it->is_boolean())
                {
                    finish(type, false, std::string(), std::string(), "invalid_response", "object metadata deleted field is invalid");
                    return;
                }
                deleted = deleted_it->get<bool>();
            }
            if (deleted && !show_deleted && type != kind::delete_object)
            {
                finish(type, false, std::string(), std::string(), "not_found", "object not found");
                return;
            }
            if (type == kind::info)
            {
                finish(kind::info, true, std::string(), meta.dump(), std::string(), std::string());
                return;
            }
            constexpr std::size_t k_max_object_chunks = 100000;
            constexpr std::size_t k_max_object_size = 512ULL * 1024 * 1024;
            auto read_size_field = [&](const char* field, std::size_t& out) -> bool {
                auto it = meta.find(field);
                if (it == meta.end())
                {
                    return false;
                }
                if (it->is_number_unsigned())
                {
                    unsigned long long value = it->get<unsigned long long>();
                    if (value > static_cast<unsigned long long>(k_max_object_size))
                    {
                        return false;
                    }
                    out = static_cast<std::size_t>(value);
                    return true;
                }
                if (it->is_number_integer())
                {
                    long long value = it->get<long long>();
                    if (value < 0 || static_cast<unsigned long long>(value) > static_cast<unsigned long long>(k_max_object_size))
                    {
                        return false;
                    }
                    out = static_cast<std::size_t>(value);
                    return true;
                }
                return false;
            };
            auto read_nuid = [&](std::string& out) -> bool {
                auto it = meta.find("nuid");
                if (it == meta.end())
                {
                    out.clear();
                    return true;
                }
                if (!it->is_string() || !valid_literal_token(it->get<std::string>()))
                {
                    return false;
                }
                out = it->get<std::string>();
                return true;
            };
            if (type == kind::get)
            {
                if (!read_nuid(nuid))
                {
                    finish(kind::get, false, std::string(), std::string(), "invalid_response", "object metadata nuid is invalid");
                    return;
                }
                if (!read_size_field("size", expected_size) || !read_size_field("chunks", chunks_total) || chunks_total > k_max_object_chunks)
                {
                    finish(kind::get, false, std::string(), std::string(), "invalid_response", "object metadata size is invalid");
                    return;
                }
                value.clear();
                remaining_chunks = chunks_total;
                if (chunks_total == 0 || expected_size == 0)
                {
                    finish(kind::get, true, std::string(), meta.dump(), std::string(), std::string());
                    return;
                }
                auto digest_it = meta.find("digest");
                if (nuid.empty() || digest_it == meta.end() || !digest_it->is_string())
                {
                    finish(kind::get, false, std::string(), std::string(), "invalid_response", "object metadata digest is invalid");
                    return;
                }
                expected_digest = digest_it->get<std::string>();
                chunk_subject = "$O." + bucket + ".C." + nuid;
                send_get_consumer();
                return;
            }
            if (type == kind::delete_object)
            {
                if (!read_nuid(nuid))
                {
                    finish(kind::delete_object, false, std::string(), std::string(), "invalid_response", "object metadata nuid is invalid");
                    return;
                }
                chunk_subject = nuid.empty() ? std::string() : "$O." + bucket + ".C." + nuid;
                meta["deleted"] = true;
                meta["size"] = 0;
                meta["chunks"] = 0;
                meta["digest"] = "";
                auto self = shared_from_this();
                send_request(meta_subject, meta.dump(), "NATS/1.0\r\nNats-Rollup: sub\r\n\r\n", [self](const NatsCompletion& ack) {
                    bool ok = false;
                    std::string code;
                    std::string message;
                    self->check_completion(ack, ok, code, message);
                    if (!ok)
                    {
                        self->finish(kind::delete_object, false, std::string(), std::string(), code, message);
                        return;
                    }
                    if (self->chunk_subject.empty())
                    {
                        self->finish(kind::delete_object, true, std::string(), self->meta.dump(), std::string(), std::string());
                        return;
                    }
                    json purge;
                    purge["subject"] = self->chunk_subject;
                    self->send_request("$JS.API.STREAM.PURGE." + self->stream, purge.dump(), std::string(), [self](const NatsCompletion& purge_ack) {
                        bool purge_ok = false;
                        std::string purge_code;
                        std::string purge_message;
                        self->check_completion(purge_ack, purge_ok, purge_code, purge_message);
                        if (!purge_ok)
                        {
                            self->finish(kind::delete_object, false, std::string(), std::string(), purge_code, purge_message);
                            return;
                        }
                        self->finish(kind::delete_object, true, std::string(), self->meta.dump(), std::string(), std::string());
                    });
                });
            }
        }

        void NatsObjectOp::send_next_chunk()
        {
            std::size_t start = chunk_index * chunk_size;
            std::size_t length = start < value.size() ? std::min(chunk_size, value.size() - start) : 0;
            std::string chunk = value.substr(start, length);
            auto self = shared_from_this();
            send_request(chunk_subject, chunk, std::string(), [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::put, false, std::string(), std::string(), code, message);
                    return;
                }
                ++self->chunk_index;
                if (self->chunk_index >= self->chunks_total)
                {
                    self->send_put_meta();
                }
                else
                {
                    self->send_next_chunk();
                }
            });
        }

        void NatsObjectOp::send_put_meta()
        {
            auto self = shared_from_this();
            send_request(meta_subject, meta.dump(), "NATS/1.0\r\nNats-Rollup: sub\r\n\r\n", [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::put, false, std::string(), std::string(), code, message);
                    return;
                }
                self->value.clear();
                self->value.shrink_to_fit();
                self->finish(kind::put, true, std::string(), self->meta.dump(), std::string(), std::string());
            });
        }

        void NatsObjectOp::send_get_consumer()
        {
            json consumer_config;
            consumer_config["ack_policy"] = "none";
            consumer_config["deliver_policy"] = "all";
            consumer_config["filter_subject"] = chunk_subject;
            auto self = shared_from_this();
            send_request("$JS.API.CONSUMER.CREATE." + stream, consumer_config.dump(), std::string(), [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::get, false, std::string(), std::string(), code, message);
                    return;
                }
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object() && parsed.contains("name") && parsed["name"].is_string())
                {
                    self->consumer = parsed["name"].get<std::string>();
                }
                if (self->consumer.empty())
                {
                    self->finish(kind::get, false, std::string(), std::string(), "invalid_response", "consumer response has no name");
                    return;
                }
                self->current = stage::get_pull;
                self->start_get_pull();
            });
        }

        void NatsObjectOp::start_get_pull()
        {
            std::size_t next_batch = std::min<std::size_t>(remaining_chunks, 1000);
            pull_batch = std::max<std::size_t>(next_batch, 1);
            pull = nats_start_pull(client, runtime, stream, consumer, pull_batch, timeout_ms, 0, true);
            auto self = shared_from_this();
            pull->native_completion =
                [self](const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message) {
                    self->on_get_pull(result, has_error, code, message);
                };
        }

        void NatsObjectOp::on_get_pull(
            const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message)
        {
            if (has_error)
            {
                finish(kind::get, false, std::string(), std::string(), code.empty() ? "connection_closed" : code, message);
                return;
            }
            if (result.size() < pull_batch)
            {
                finish(kind::get, false, std::string(), std::string(), "timeout", "object chunks incomplete");
                return;
            }
            for (const auto& entry : result)
            {
                value += entry.payload;
            }
            remaining_chunks -= pull_batch;
            if (remaining_chunks > 0)
            {
                start_get_pull();
                return;
            }
            auto digest = sha256_digest(reinterpret_cast<const unsigned char*>(value.data()), value.size());
            const std::string actual_digest = "SHA-256=" + base64url_encode_padded(digest.data(), digest.size());
            if (value.size() != expected_size || actual_digest != expected_digest)
            {
                finish(kind::get, false, std::string(), std::string(), "invalid_response", "object size or digest mismatch");
                return;
            }
            finish(kind::get, true, value, meta.dump(), std::string(), std::string());
        }

        void NatsObjectOp::send_list_consumer()
        {
            json consumer_config;
            consumer_config["ack_policy"] = "none";
            consumer_config["deliver_policy"] = "last_per_subject";
            consumer_config["filter_subject"] = "$O." + bucket + ".M.>";
            auto self = shared_from_this();
            send_request("$JS.API.CONSUMER.CREATE." + stream, consumer_config.dump(), std::string(), [self](const NatsCompletion& completion) {
                bool ok = false;
                std::string code;
                std::string message;
                self->check_completion(completion, ok, code, message);
                if (!ok)
                {
                    self->finish(kind::list, false, std::string(), std::string(), code, message);
                    return;
                }
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object() && parsed.contains("name") && parsed["name"].is_string())
                {
                    self->consumer = parsed["name"].get<std::string>();
                }
                if (self->consumer.empty())
                {
                    self->finish(kind::list, false, std::string(), std::string(), "invalid_response", "consumer response has no name");
                    return;
                }
                self->current = stage::list_pull;
                self->pull = nats_start_pull(self->client, self->runtime, self->stream, self->consumer, 1000, self->timeout_ms, 0, true);
                auto op = self;
                self->pull->native_completion = [op](
                                                    const std::vector<NatsPull::Message>& result, bool has_error, const std::string& pull_code,
                                                    const std::string& pull_message) {
                    if (has_error)
                    {
                        op->finish(
                            kind::list, false, std::string(), std::string(), pull_code.empty() ? "connection_closed" : pull_code, pull_message);
                        return;
                    }
                    json list = json::array();
                    for (const auto& entry : result)
                    {
                        json info = json::parse(entry.payload, nullptr, false);
                        if (info.is_discarded() || !info.is_object())
                        {
                            continue;
                        }
                        bool deleted = false;
                        auto deleted_it = info.find("deleted");
                        if (deleted_it != info.end())
                        {
                            if (!deleted_it->is_boolean())
                            {
                                continue;
                            }
                            deleted = deleted_it->get<bool>();
                        }
                        if (deleted && !op->show_deleted)
                        {
                            continue;
                        }
                        list.push_back(std::move(info));
                    }
                    op->finish(kind::list, true, std::string(), list.dump(), std::string(), std::string());
                };
            });
        }

        void NatsObjectOp::cleanup_consumer()
        {
            if (consumer.empty())
            {
                return;
            }
            std::string name = std::move(consumer);
            consumer.clear();
            if (!client || client->closed.load() || !client->connected.load() || !runtime)
            {
                return;
            }
            auto cleanup = nats_start_request(
                client, runtime, "$JS.API.CONSUMER.DELETE." + stream + "." + name, std::string(), timeout_ms, std::string());
            cleanup->internal = true;
            cleanup->native_completion = [](const NatsCompletion&) {};
        }

        void NatsObjectOp::finish(
            kind result_type, bool ok, const std::string& result_value, const std::string& result_info, const std::string& code,
            const std::string& message)
        {
            if (finished.exchange(true))
            {
                return;
            }
            cleanup_consumer();
            std::shared_ptr<Runtime> rt = runtime;
            if (!rt || rt->closed.load())
            {
                return;
            }
            NatsObjectResultEvent event;
            event.target = make_event_target(*this);
            event.type = result_type == kind::put    ? NatsObjectResultEvent::kind::put
                : result_type == kind::get           ? NatsObjectResultEvent::kind::get
                : result_type == kind::info          ? NatsObjectResultEvent::kind::info
                : result_type == kind::delete_object ? NatsObjectResultEvent::kind::delete_object
                : result_type == kind::list          ? NatsObjectResultEvent::kind::list
                : result_type == kind::create        ? NatsObjectResultEvent::kind::create
                                                     : NatsObjectResultEvent::kind::error;
            event.ok = ok;
            event.value = result_value;
            event.info_json = result_info;
            event.error_code = code;
            event.error_message = message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void NatsObjectOp::release(lua_State* L)
        {
            finished.store(true);
            if (runtime)
            {
                if (auto self = weak_from_this().lock())
                {
                    runtime->retire_event_target(self);
                }
            }
            else
            {
                closed.store(true);
            }
            unref_ref(L, resume_ref);
            unref_self_reference(L, self_ref);
        }

        bool NatsObjectOp::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<NatsObjectResultEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<NatsObjectOp> op = std::static_pointer_cast<NatsObjectOp>(self);
            int resume = op->resume_ref;
            op->resume_ref = LUA_NOREF;
            if (resume != LUA_NOREF && resume != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, resume);
                int nargs = 0;
                if (event->ok)
                {
                    json parsed = json::parse(event->info_json, nullptr, false);
                    if (event->type == NatsObjectResultEvent::kind::get)
                    {
                        push_string(L, event->value);
                        std::string error;
                        if (parsed.is_discarded() || !json_to_lua_value(L, parsed, 0, error))
                        {
                            lua_pop(L, 1);
                            lua_pushnil(L);
                            push_nats_error(L, "invalid_response", error.empty() ? "invalid object metadata" : error, 0);
                            nargs = 2;
                        }
                        else
                        {
                            nargs = 2;
                        }
                    }
                    else
                    {
                        std::string error;
                        if (parsed.is_discarded() || !json_to_lua_value(L, parsed, 0, error))
                        {
                            lua_pushnil(L);
                            push_nats_error(L, "invalid_response", error.empty() ? "invalid object response" : error, 0);
                            nargs = 2;
                        }
                        else if (event->type == NatsObjectResultEvent::kind::list && !parsed.is_array())
                        {
                            lua_pop(L, 1);
                            lua_createtable(L, 0, 0);
                            nargs = 1;
                        }
                        else
                        {
                            nargs = 1;
                        }
                    }
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, event->error_code, event->error_message, 0);
                    nargs = 2;
                }
                pcall_callback(L, nargs, 0, "nats object store");
                lua_settop(L, top);
                luaL_unref(L, LUA_REGISTRYINDEX, resume);
            }
            op->value.clear();
            op->value.shrink_to_fit();
            unref_self_reference(L, op->self_ref);
            if (auto rt = op->runtime)
            {
                rt->retire_event_target(op);
            }
            return true;
        }

        void NatsKvOp::start()
        {
            auto c = client;
            if (!c || c->closed.load() || c->io_closed.load())
            {
                finish_error("closed", "client is closed");
                return;
            }
            json config;
            config["ack_policy"] = "none";
            if (type == kind::keys)
            {
                config["deliver_policy"] = "last_per_subject";
                std::string pattern = filter.empty() ? std::string(">") : filter;
                config["filter_subject"] = "$KV." + bucket + "." + pattern;
            }
            else
            {
                config["deliver_policy"] = "all";
                config["filter_subject"] = "$KV." + bucket + "." + key;
            }
            create_request = nats_start_request(c, runtime, "$JS.API.CONSUMER.CREATE." + stream, config.dump(), timeout_ms, std::string());
            create_request->internal = true;
            auto self = shared_from_this();
            create_request->native_completion = [self](const NatsCompletion& completion) { self->on_consumer(completion); };
        }

        void NatsKvOp::on_consumer(const NatsCompletion& completion)
        {
            if (completion.type != NatsCompletion::kind::response)
            {
                finish_error(completion.error_code.empty() ? "connection_closed" : completion.error_code, completion.error_message);
                return;
            }
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_object())
            {
                auto error = parsed.find("error");
                if (error != parsed.end() && !error->is_null())
                {
                    std::string description = "jetstream api error";
                    if (error->is_object())
                    {
                        auto found = error->find("description");
                        if (found != error->end() && found->is_string())
                        {
                            description = found->get<std::string>();
                        }
                    }
                    finish_error("api_error", description);
                    return;
                }
            }
            if (completion.status >= 300)
            {
                finish_error("api_error", "jetstream api status " + std::to_string(completion.status));
                return;
            }
            std::string name;
            if (parsed.is_object())
            {
                auto found = parsed.find("name");
                if (found != parsed.end() && found->is_string())
                {
                    name = found->get<std::string>();
                }
            }
            if (name.empty())
            {
                finish_error("invalid_response", "consumer response has no name");
                return;
            }
            consumer = name;
            start_pull();
        }

        void NatsKvOp::start_pull()
        {
            auto c = client;
            if (!c || c->closed.load() || c->io_closed.load())
            {
                finish_error("closed", "client is closed");
                return;
            }
            pull = nats_start_pull(c, runtime, stream, consumer, 1000, timeout_ms, 0, true);
            auto self = shared_from_this();
            pull->native_completion =
                [self](const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message) {
                    self->on_pull(result, has_error, code, message);
                };
        }

        void NatsKvOp::on_pull(const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message)
        {
            if (has_error)
            {
                finish_error(code.empty() ? "connection_closed" : code, message);
                return;
            }
            messages = result;
            delete_consumer();
            if (type == kind::keys)
            {
                finish_keys();
            }
            else
            {
                finish_history();
            }
        }

        void NatsKvOp::delete_consumer()
        {
            auto c = client;
            if (!c || c->closed.load() || consumer.empty())
            {
                return;
            }
            auto request = nats_start_request(
                c, runtime, "$JS.API.CONSUMER.DELETE." + stream + "." + consumer, std::string(), timeout_ms, std::string());
            request->internal = true;
            request->native_completion = [](const NatsCompletion&) {};
        }

        void NatsKvOp::finish_keys()
        {
            std::string prefix = "$KV." + bucket + ".";
            std::vector<std::string> keys;
            keys.reserve(messages.size());
            for (const auto& message : messages)
            {
                if (message.subject.size() <= prefix.size() || message.subject.compare(0, prefix.size(), prefix) != 0)
                {
                    continue;
                }
                std::string op = ascii_lower(header_value(message.headers, "KV-Operation"));
                if (op == "del" || op == "purge")
                {
                    continue;
                }
                keys.push_back(message.subject.substr(prefix.size()));
            }
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
            NatsKvResultEvent event;
            event.type = NatsKvResultEvent::kind::keys;
            event.keys = std::move(keys);
            finish(std::move(event));
        }

        void NatsKvOp::finish_history()
        {
            if (messages.empty())
            {
                finish_error("not_found", "key not found");
                return;
            }
            NatsKvResultEvent event;
            event.type = NatsKvResultEvent::kind::history;
            finish(std::move(event));
        }

        void NatsKvOp::finish_error(const std::string& code, const std::string& message)
        {
            NatsKvResultEvent event;
            event.type = NatsKvResultEvent::kind::error;
            event.error_code = code;
            event.error_message = message;
            finish(std::move(event));
        }

        void NatsKvOp::finish(NatsKvResultEvent event)
        {
            if (finished.exchange(true))
            {
                return;
            }
            std::shared_ptr<Runtime> rt = runtime;
            if (!rt || rt->closed.load())
            {
                return;
            }
            event.target = make_event_target(*this);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        bool NatsKvOp::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            auto* event = std::get_if<NatsKvResultEvent>(&payload);
            if (!event)
            {
                return false;
            }
            std::shared_ptr<NatsKvOp> op = std::static_pointer_cast<NatsKvOp>(self);
            int resume = op->resume_ref;
            op->resume_ref = LUA_NOREF;
            int keep = op->self_ref;
            op->self_ref = LUA_NOREF;
            if (resume != LUA_NOREF && resume != LUA_REFNIL)
            {
                int top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, resume);
                int nargs = 0;
                if (event->type == NatsKvResultEvent::kind::keys)
                {
                    lua_createtable(L, static_cast<int>(event->keys.size()), 0);
                    int position = 1;
                    for (const auto& key : event->keys)
                    {
                        push_string(L, key);
                        lua_rawseti(L, -2, position++);
                    }
                    nargs = 1;
                }
                else if (event->type == NatsKvResultEvent::kind::history)
                {
                    std::string prefix = "$KV." + op->bucket + ".";
                    lua_createtable(L, static_cast<int>(op->messages.size()), 0);
                    int position = 1;
                    for (const auto& message : op->messages)
                    {
                        std::string entry_key = message.subject;
                        if (entry_key.size() > prefix.size() && entry_key.compare(0, prefix.size(), prefix) == 0)
                        {
                            entry_key = entry_key.substr(prefix.size());
                        }
                        lua_createtable(L, 0, 4);
                        push_string(L, entry_key);
                        lua_setfield(L, -2, "key");
                        push_string(L, message.payload);
                        lua_setfield(L, -2, "value");
                        long long revision = std::strtoll(header_value(message.headers, "Nats-Sequence").c_str(), nullptr, 10);
                        push_lua_integer(L, static_cast<long long>(revision));
                        lua_setfield(L, -2, "revision");
                        std::string operation = header_value(message.headers, "KV-Operation");
                        if (operation.empty())
                        {
                            operation = "PUT";
                        }
                        push_string(L, operation);
                        lua_setfield(L, -2, "operation");
                        lua_rawseti(L, -2, position++);
                    }
                    nargs = 1;
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, event->error_code, event->error_message, 0);
                    nargs = 2;
                }
                pcall_callback(L, nargs, 0, "nats kv operation");
                lua_settop(L, top);
                luaL_unref(L, LUA_REGISTRYINDEX, resume);
            }
            if (keep != LUA_NOREF && keep != LUA_REFNIL)
            {
                int token = keep;
                unref_self_reference(L, token);
            }
            if (auto rt = op->runtime)
            {
                rt->retire_event_target(op);
            }
            return true;
        }

        void NatsKvOp::release(lua_State* L)
        {
            finished.store(true);
            if (runtime)
            {
                if (auto self = weak_from_this().lock())
                {
                    runtime->retire_event_target(self);
                }
            }
            else
            {
                closed.store(true);
            }
            unref_ref(L, resume_ref);
            unref_self_reference(L, self_ref);
        }

        int nats_subscription_set_on_message(lua_State* L)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.nats.subscription"));
            if (!box->sub || !box->sub->active)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, box->sub->on_message_ref);
            box->sub->on_message_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int nats_subscription_unsubscribe(lua_State* L)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.nats.subscription"));
            if (!box->sub || !box->sub->active)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            long max_msgs = 0;
            if (lua_gettop(L) >= 2 && lua_type(L, 2) == LUA_TNUMBER)
            {
                long long parsed = 0;
                if (lua_to_int64(L, 2, parsed))
                {
                    max_msgs = static_cast<long>(parsed);
                }
            }
            auto client = box->sub->client.lock();
            if (!client || client->closed.load())
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            if (max_msgs > 0)
            {
                client->post_unsubscribe(box->sub->sid, max_msgs);
                lua_pushboolean(L, 1);
                return 1;
            }
            box->sub->active = false;
            client->subscriptions_by_sid.erase(box->sub->sid);
            client->post_unsubscribe(box->sub->sid, 0);
            unref_ref(L, box->sub->on_message_ref);
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_subscription_close(lua_State* L)
        {
            return nats_subscription_unsubscribe(L);
        }

        int nats_subscription_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_message") == 0)
                {
                    fn = &nats_subscription_set_on_message;
                }
                else if (std::strcmp(key, "unsubscribe") == 0)
                {
                    fn = &nats_subscription_unsubscribe;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &nats_subscription_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.nats.subscription"));
                        push_lua_unsigned(L, box->sub ? static_cast<unsigned long long>(box->sub->id) : 0ULL);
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

        int nats_subscription_gc(lua_State* L)
        {
            NatsSubscriptionBox* box = static_cast<NatsSubscriptionBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<NatsSubscription> sub = box->sub;
                if (sub && sub->active)
                {
                    sub->active = false;
                    if (auto client = sub->client.lock())
                    {
                        client->subscriptions_by_sid.erase(sub->sid);
                        client->post_unsubscribe(sub->sid, 0);
                    }
                    unref_ref(L, sub->on_message_ref);
                    unref_self_reference(L, sub->self_ref);
                }
                box->~NatsSubscriptionBox();
            }
            return 0;
        }

        int nats_request_set_handler(lua_State* L, int NatsRequest::* slot)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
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

        int nats_request_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.request"))->state;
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

        int nats_request_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.request"))->state;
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

        int nats_request_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.request"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_request_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_request_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->completion.type != NatsCompletion::kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.type == NatsCompletion::kind::response;
                    completion = state->completion;
                }
            }
            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    push_nats_response(L, completion);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, completion.error_code, completion.error_message, state->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int nats_request_await(lua_State* L)
        {
            bool completed = false;
            bool is_response = false;
            bool closed = false;
            NatsCompletion completion;
            {
                auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
                if (state->closed.load())
                {
                    closed = true;
                }
                else
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->completion.type != NatsCompletion::kind::none)
                    {
                        completed = true;
                        is_response = state->completion.type == NatsCompletion::kind::response;
                        completion = state->completion;
                    }
                }
            }

            if (closed)
            {
                lua_pushnil(L);
                push_nats_error(L, "closed", "request is closed", 0);
                return 2;
            }
            if (completed)
            {
                if (is_response)
                {
                    push_nats_response(L, completion);
                    return 1;
                }
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, 0);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &nats_request_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int nats_request_cancel(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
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

        int nats_request_gc(lua_State* L)
        {
            return state_gc<NatsRequest>(L);
        }

        int nats_request_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return nats_request_set_handler(L, &NatsRequest::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return nats_request_set_handler(L, &NatsRequest::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &nats_request_await;
                }
                else if (std::strcmp(key, "cancel") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &nats_request_cancel;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsRequest>*>(luaL_checkudata(L, 1, "selenite.nats.request"))->state;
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

        int nats_flush_set_handler(lua_State* L, int NatsFlush::* slot)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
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

        int nats_flush_await_forward_response(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.flush"))->state;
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

        int nats_flush_await_forward_error(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, lua_upvalueindex(2), "selenite.nats.flush"))->state;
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

        int nats_flush_await_thunk(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.flush"))->state;
            luaL_checktype(L, 1, LUA_TFUNCTION);

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_flush_await_forward_response, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_response_ref);
            state->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &nats_flush_await_forward_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, state->on_error_ref);
            state->on_error_ref = error_ref;

            bool ready = false;
            bool is_response = false;
            NatsCompletion completion;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->completion.type != NatsCompletion::kind::none && !state->completion.resumed)
                {
                    state->completion.resumed = true;
                    ready = true;
                    is_response = state->completion.type == NatsCompletion::kind::response;
                    completion = state->completion;
                }
            }
            if (ready)
            {
                lua_pushvalue(L, 1);
                if (is_response)
                {
                    lua_pushboolean(L, 1);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_pushnil(L);
                    push_nats_error(L, completion.error_code, completion.error_message, state->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int nats_flush_await(lua_State* L)
        {
            bool completed = false;
            bool is_response = false;
            bool closed = false;
            NatsCompletion completion;
            {
                auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
                if (state->closed.load())
                {
                    closed = true;
                }
                else
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (state->completion.type != NatsCompletion::kind::none)
                    {
                        completed = true;
                        is_response = state->completion.type == NatsCompletion::kind::response;
                        completion = state->completion;
                    }
                }
            }

            if (closed)
            {
                lua_pushnil(L);
                push_nats_error(L, "closed", "flush is closed", 0);
                return 2;
            }
            if (completed)
            {
                if (is_response)
                {
                    lua_pushboolean(L, 1);
                    return 1;
                }
                lua_pushnil(L);
                push_nats_error(L, completion.error_code, completion.error_message, 0);
                return 2;
            }

            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &nats_flush_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int nats_flush_close(lua_State* L)
        {
            auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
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

        int nats_flush_gc(lua_State* L)
        {
            return state_gc<NatsFlush>(L);
        }

        int nats_flush_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return nats_flush_set_handler(L, &NatsFlush::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return nats_flush_set_handler(L, &NatsFlush::on_error_ref); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &nats_flush_await;
                }
                else if (std::strcmp(key, "close") == 0 || std::strcmp(key, "cancel") == 0)
                {
                    fn = &nats_flush_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<NatsFlush>*>(luaL_checkudata(L, 1, "selenite.nats.flush"))->state;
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
    } // namespace nats_detail

} // namespace selenite
