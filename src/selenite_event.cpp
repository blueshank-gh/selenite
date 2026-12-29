#include "selenite_event.hpp"

#include "selenite_http_server.hpp"
#include "selenite_runtime.hpp"

namespace selenite
{
    namespace
    {
        void push_event_endpoint(lua_State* L, const std::string& host, std::uint16_t port)
        {
            lua_createtable(L, 0, 2);
            lua_pushlstring(L, host.data(), host.size());
            lua_setfield(L, -2, "host");
            lua_pushinteger(L, static_cast<lua_Integer>(port));
            lua_setfield(L, -2, "port");
        }

        void cleanup_stale_accept_child(Runtime& runtime, const EventTarget& target, lua_State* L)
        {
            std::shared_ptr<Handle> child = resolve_handle_event(runtime, target);
            if (!child || child->closed.exchange(true))
            {
                return;
            }
            unref_all(L, *child);
            runtime.remove_handle(child->id, L);
            if (!child->transport_io_stopped() && runtime.io_pool.owns_io(child->owning_io) && runtime.io_pool.started())
            {
                child->post_transport([child]() { child->close_transport(); });
            }
        }

        void cleanup_stale_aux_child(Runtime& runtime, const EventTarget& target, lua_State* L)
        {
            std::shared_ptr<AuxHandle> child = resolve_aux_event(runtime, target);
            if (!child || child->closed.exchange(true))
            {
                return;
            }
            child->stop_transport();
            child->release_refs(L);
            runtime.remove_aux_handle(child->id, L);
        }

        void dispatch_socket_accept(Runtime& runtime, const SocketAcceptEvent& event, lua_State* L)
        {
            std::shared_ptr<Handle> parent = resolve_handle_event(runtime, event.target);
            if (!parent)
            {
                cleanup_stale_accept_child(runtime, event.child, L);
                return;
            }
            std::shared_ptr<Handle> child = resolve_handle_event(runtime, event.child);
            if (!child)
            {
                return;
            }

            int base = lua_gettop(L);
            push_handle_userdata(L, child, false);
            int child_index = lua_gettop(L);

            if (parent->on_accept_ref != LUA_NOREF && parent->on_accept_ref != LUA_REFNIL && parent->self_ref != LUA_NOREF)
            {
                int call_top = lua_gettop(L);
                lua_rawgeti(L, LUA_REGISTRYINDEX, parent->on_accept_ref);
                if (push_self_reference(L, parent->self_ref))
                {
                    lua_pushvalue(L, child_index);
                    pcall_callback(L, 2, 0, "on_accept");
                }
                lua_settop(L, call_top);
            }
            lua_settop(L, base);

            if (!child->closed.load())
            {
                child->start_read();
            }
        }
    } // namespace

    EventTarget event_target(const EventPayload& payload)
    {
        return std::visit([](const auto& event) { return event.target; }, payload);
    }

    EventTarget& event_target(EventPayload& payload)
    {
        return std::visit([](auto& event) -> EventTarget& { return event.target; }, payload);
    }

    std::shared_ptr<Handle> resolve_handle_event(Runtime& runtime, const EventTarget& target)
    {
        if (target.id == 0 || target.generation == 0 || target.kind != EventTargetKind::handle)
        {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(runtime.handles_mutex);
        auto it = runtime.handles.find(target.id);
        if (it == runtime.handles.end())
        {
            return nullptr;
        }
        const std::shared_ptr<Handle>& handle = it->second;
        if (!handle || handle->generation != target.generation || handle->closed.load())
        {
            return nullptr;
        }
        return handle;
    }

    std::shared_ptr<AuxHandle> resolve_aux_event(Runtime& runtime, const EventTarget& target)
    {
        if (target.id == 0 || target.generation == 0 || target.kind != EventTargetKind::aux_handle)
        {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(runtime.aux_mutex);
        auto it = runtime.aux_handles.find(target.id);
        if (it == runtime.aux_handles.end())
        {
            return nullptr;
        }
        const std::shared_ptr<AuxHandle>& handle = it->second;
        if (!handle || handle->generation != target.generation || handle->closed.load())
        {
            return nullptr;
        }
        return handle;
    }

    std::shared_ptr<EventTargetBase> resolve_lifetime_event(Runtime& runtime, const EventTarget& target)
    {
        if (target.id == 0 || target.generation == 0 || target.kind != EventTargetKind::lifetime)
        {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(runtime.event_targets_mutex);
        auto it = runtime.event_targets.find(target.id);
        if (it == runtime.event_targets.end())
        {
            return nullptr;
        }
        const std::shared_ptr<EventTargetBase>& entry = it->second;
        if (!entry || entry->generation != target.generation || entry->closed.load())
        {
            return nullptr;
        }
        return entry;
    }

    void dispatch_stabilized_event(Runtime& runtime, StabilizedEvent& event, lua_State* L)
    {
        runtime.assert_owner_thread();
        std::visit(
            [&](auto& payload) {
                using event_type = std::decay_t<decltype(payload)>;
                if constexpr (std::is_same_v<event_type, SocketDataEvent>)
                {
                    std::shared_ptr<Handle> handle = resolve_handle_event(runtime, payload.target);
                    if (!handle)
                    {
                        return;
                    }
                    invoke_self(L, handle, handle->on_data_ref, [&](lua_State* state) {
                        lua_pushlstring(state, payload.data.data(), payload.data.size());
                        if (payload.has_peer)
                        {
                            push_event_endpoint(state, payload.peer_host, payload.peer_port);
                            return 2;
                        }
                        return 1;
                    });
                }
                else if constexpr (std::is_same_v<event_type, SocketConnectEvent>)
                {
                    std::shared_ptr<Handle> handle = resolve_handle_event(runtime, payload.target);
                    if (!handle)
                    {
                        return;
                    }
                    if (!handle->closed.load())
                    {
                        handle->link_status.store(k_handle_link_connected);
                    }
                    invoke_self(L, handle, handle->on_connect_ref, nullptr);
                    if (!handle->closed.load() && handle->link_status.load() == k_handle_link_connected)
                    {
                        handle->start_read();
                    }
                }
                else if constexpr (std::is_same_v<event_type, SocketAcceptEvent>)
                {
                    dispatch_socket_accept(runtime, payload, L);
                }
                else if constexpr (std::is_same_v<event_type, SocketCloseEvent>)
                {
                    std::shared_ptr<Handle> handle = resolve_handle_event(runtime, payload.target);
                    if (!handle)
                    {
                        return;
                    }
                    invoke_self(L, handle, handle->on_close_ref, nullptr);
                    if (!handle->closed.load()
                        && ((handle->kind == handle_kind::tcp_socket && handle->tcp_client)
                            || (handle->kind == handle_kind::unix_socket && handle->unix_client)))
                    {
                        handle->link_status.store(k_handle_link_disconnected);
                        handle->attempt_generation.fetch_add(1, std::memory_order_relaxed);
                        handle->post_transport([handle]() {
                            handle->outbound.reset_generation();
                            handle->close_transport();
                        });
                        return;
                    }
                    if (!handle->closed.exchange(true))
                    {
                        handle->link_status.store(k_handle_link_closed);
                        unref_all(L, *handle);
                        if (std::shared_ptr<Runtime> locked = handle->runtime.lock())
                        {
                            locked->remove_handle(handle->id, L);
                        }
                    }
                }
                else if constexpr (std::is_same_v<event_type, SocketErrorEvent>)
                {
                    std::shared_ptr<Handle> handle = resolve_handle_event(runtime, payload.target);
                    if (!handle)
                    {
                        return;
                    }
                    invoke_self(L, handle, handle->on_error_ref, [&](lua_State* state) {
                        push_error_table(state, payload.code.c_str(), payload.message);
                        return 1;
                    });
                }
                else if constexpr (std::is_same_v<event_type, SocketTimeoutEvent>)
                {
                    std::shared_ptr<Handle> handle = resolve_handle_event(runtime, payload.target);
                    if (!handle)
                    {
                        return;
                    }
                    invoke_self(L, handle, handle->on_error_ref, [&](lua_State* state) {
                        push_error_table(state, "timeout", payload.message);
                        return 1;
                    });
                }
                else
                {
                    const EventTarget& target = payload.target;
                    if (target.kind == EventTargetKind::aux_handle)
                    {
                        std::shared_ptr<AuxHandle> aux = resolve_aux_event(runtime, target);
                        if (!aux)
                        {
                            if constexpr (std::is_same_v<event_type, RtcPeerDataChannelEvent>)
                            {
                                cleanup_stale_aux_child(runtime, payload.child, L);
                            }
                            else if constexpr (std::is_same_v<event_type, HttpRequestEvent>)
                            {
                                if (payload.exchange && !payload.exchange->is_closed() && !payload.exchange->is_finished())
                                {
                                    payload.exchange->send(503, {}, "server closed");
                                }
                            }
                            return;
                        }
                        aux->dispatch_event(runtime, aux, event.payload, L);
                    }
                    else if (target.kind == EventTargetKind::lifetime)
                    {
                        std::shared_ptr<EventTargetBase> lifetime = resolve_lifetime_event(runtime, target);
                        if (!lifetime)
                        {
                            return;
                        }
                        lifetime->dispatch_event(runtime, lifetime, event.payload, L);
                    }
                }
            },
            event.payload);
    }
} // namespace selenite
