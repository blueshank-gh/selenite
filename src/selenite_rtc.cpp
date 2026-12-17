#include "selenite_rtc.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_RTC
    #include <rtc/rtc.h>
    #include <rtc/version.h>

    #if (RTC_VERSION_MAJOR > 0) || (RTC_VERSION_MINOR >= 25)
        #define SELENITE_RTC_FINGERPRINT_TOGGLE 1
    #else
        #define SELENITE_RTC_FINGERPRINT_TOGGLE 0
    #endif
#endif

namespace selenite
{
#if SELENITE_ENABLE_RTC
    namespace
    {
        constexpr std::size_t k_rtc_buffer_start = 4096;
        constexpr std::size_t k_rtc_buffer_limit = 4 * 1024 * 1024;

        struct RtcPeerState;
        struct RtcDataChannelState;

        struct RtcControl
        {
            std::atomic<bool> alive{ true };
            std::weak_ptr<Runtime> runtime;
            std::uint64_t handle_id = 0;
            std::uint64_t generation = 0;
            int rtc_id = -1;
        };

        struct RtcPeerControl : RtcControl
        {
            std::weak_ptr<RtcPeerState> state;
        };

        struct RtcChannelControl : RtcControl
        {
            std::weak_ptr<RtcDataChannelState> state;
        };

        std::mutex g_rtc_mutex;
        std::unordered_map<int, std::shared_ptr<RtcPeerControl>> g_rtc_peers;
        std::unordered_map<int, std::shared_ptr<RtcChannelControl>> g_rtc_channels;
        std::atomic<std::uint64_t> g_rtc_generation{ 0 };

        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        struct RtcDataChannelState : AuxHandle, std::enable_shared_from_this<RtcDataChannelState>
        {
            int rtc_id = -1;
            std::atomic<bool> open{ false };
            std::atomic<bool> close_requested{ false };
            std::atomic<bool> stopped{ false };
            std::atomic<bool> cleaned{ false };
            std::shared_ptr<RtcChannelControl> control;
            int on_open_ref = LUA_NOREF;
            int on_message_ref = LUA_NOREF;
            int on_close_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct RtcPeerState : AuxHandle, std::enable_shared_from_this<RtcPeerState>
        {
            int rtc_id = -1;
            std::atomic<int> state{ RTC_NEW };
            std::atomic<bool> close_requested{ false };
            std::atomic<bool> stopped{ false };
            std::atomic<bool> cleaned{ false };
            std::shared_ptr<RtcPeerControl> control;
            int on_state_ref = LUA_NOREF;
            int on_ice_state_ref = LUA_NOREF;
            int on_gathering_state_ref = LUA_NOREF;
            int on_local_description_ref = LUA_NOREF;
            int on_local_candidate_ref = LUA_NOREF;
            int on_data_channel_ref = LUA_NOREF;

            std::mutex channels_mutex;
            std::vector<std::weak_ptr<RtcDataChannelState>> channels;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
            void add_channel(const std::shared_ptr<RtcDataChannelState>& channel);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        std::size_t table_array_length(lua_State* L, int index)
        {
    #if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            return static_cast<std::size_t>(lua_rawlen(L, index));
    #else
            return static_cast<std::size_t>(lua_objlen(L, index));
    #endif
        }

        void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        const char* rtc_state_name(int value)
        {
            switch (static_cast<rtcState>(value))
            {
                case RTC_NEW:
                    return "new";
                case RTC_CONNECTING:
                    return "connecting";
                case RTC_CONNECTED:
                    return "connected";
                case RTC_DISCONNECTED:
                    return "disconnected";
                case RTC_FAILED:
                    return "failed";
                case RTC_CLOSED:
                    return "closed";
                default:
                    return "unknown";
            }
        }

        const char* rtc_ice_state_name(rtcIceState value)
        {
            switch (value)
            {
                case RTC_ICE_NEW:
                    return "new";
                case RTC_ICE_CHECKING:
                    return "connecting";
                case RTC_ICE_CONNECTED:
                    return "connected";
                case RTC_ICE_COMPLETED:
                    return "connected";
                case RTC_ICE_DISCONNECTED:
                    return "disconnected";
                case RTC_ICE_FAILED:
                    return "failed";
                case RTC_ICE_CLOSED:
                    return "closed";
                default:
                    return "unknown";
            }
        }

        const char* rtc_gathering_state_name(rtcGatheringState value)
        {
            switch (value)
            {
                case RTC_GATHERING_NEW:
                    return "new";
                case RTC_GATHERING_INPROGRESS:
                    return "connecting";
                case RTC_GATHERING_COMPLETE:
                    return "connected";
                default:
                    return "unknown";
            }
        }

        template<typename Fn> int fill_rtc_buffer(Fn fn, std::string& out)
        {
            std::size_t size = k_rtc_buffer_start;
            while (size <= k_rtc_buffer_limit)
            {
                out.resize(size);
                int result = fn(out.data(), static_cast<int>(size));
                if (result == RTC_ERR_TOO_SMALL)
                {
                    size *= 2;
                    continue;
                }
                if (result < 0)
                {
                    out.clear();
                    return result;
                }
                if (result == 0)
                {
                    out.clear();
                }
                else
                {
                    out.resize(static_cast<std::size_t>(result - 1));
                }
                return RTC_ERR_SUCCESS;
            }
            out.clear();
            return RTC_ERR_TOO_SMALL;
        }

        std::shared_ptr<RtcPeerControl> find_peer_control(int rtc_id, void* ptr)
        {
            std::lock_guard<std::mutex> lock(g_rtc_mutex);
            auto it = g_rtc_peers.find(rtc_id);
            if (it == g_rtc_peers.end())
            {
                return nullptr;
            }
            if (ptr != nullptr && ptr != it->second.get())
            {
                return nullptr;
            }
            if (!it->second->alive.load())
            {
                return nullptr;
            }
            return it->second;
        }

        std::shared_ptr<RtcChannelControl> find_channel_control(int rtc_id, void* ptr)
        {
            std::lock_guard<std::mutex> lock(g_rtc_mutex);
            auto it = g_rtc_channels.find(rtc_id);
            if (it == g_rtc_channels.end())
            {
                return nullptr;
            }
            if (ptr != nullptr && ptr != it->second.get())
            {
                return nullptr;
            }
            if (!it->second->alive.load())
            {
                return nullptr;
            }
            return it->second;
        }

        std::shared_ptr<RtcPeerControl> register_peer_control(
            int rtc_id, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<RtcPeerState>& state)
        {
            auto control = std::make_shared<RtcPeerControl>();
            control->runtime = rt;
            control->state = state;
            control->handle_id = state->id;
            control->generation = g_rtc_generation.fetch_add(1) + 1;
            control->rtc_id = rtc_id;
            {
                std::lock_guard<std::mutex> lock(g_rtc_mutex);
                g_rtc_peers[rtc_id] = control;
            }
            state->control = control;
            return control;
        }

        std::shared_ptr<RtcChannelControl> register_channel_control(
            int rtc_id, const std::shared_ptr<Runtime>& rt, const std::shared_ptr<RtcDataChannelState>& state)
        {
            auto control = std::make_shared<RtcChannelControl>();
            control->runtime = rt;
            control->state = state;
            control->handle_id = state->id;
            control->generation = g_rtc_generation.fetch_add(1) + 1;
            control->rtc_id = rtc_id;
            {
                std::lock_guard<std::mutex> lock(g_rtc_mutex);
                g_rtc_channels[rtc_id] = control;
            }
            state->control = control;
            return control;
        }

        void unregister_peer_control(const std::shared_ptr<RtcPeerControl>& control)
        {
            if (!control)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(g_rtc_mutex);
            control->alive.store(false);
            auto it = g_rtc_peers.find(control->rtc_id);
            if (it != g_rtc_peers.end() && it->second.get() == control.get())
            {
                g_rtc_peers.erase(it);
            }
        }

        void unregister_channel_control(const std::shared_ptr<RtcChannelControl>& control)
        {
            if (!control)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(g_rtc_mutex);
            control->alive.store(false);
            auto it = g_rtc_channels.find(control->rtc_id);
            if (it != g_rtc_channels.end() && it->second.get() == control.get())
            {
                g_rtc_channels.erase(it);
            }
        }

        void invoke_peer_callback(lua_State* L, const std::shared_ptr<RtcPeerState>& peer, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (peer->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || peer->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!push_self_reference(L, peer->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            int nargs = 1 + (push_args ? push_args(L) : 0);
            if (lua_pcall(L, nargs, 0, 0) != 0)
            {
                const char* message = lua_tolstring(L, -1, nullptr);
                report_callback_error(L, "rtc callback", message);
                lua_pop(L, 1);
            }
            lua_settop(L, top);
        }

        void invoke_channel_callback(
            lua_State* L, const std::shared_ptr<RtcDataChannelState>& channel, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (channel->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || channel->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!push_self_reference(L, channel->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            int nargs = 1 + (push_args ? push_args(L) : 0);
            if (lua_pcall(L, nargs, 0, 0) != 0)
            {
                const char* message = lua_tolstring(L, -1, nullptr);
                report_callback_error(L, "rtc callback", message);
                lua_pop(L, 1);
            }
            lua_settop(L, top);
        }

        template<typename T> void push_rtc_userdata(lua_State* L, const std::shared_ptr<T>& state, const char* metatable)
        {
    #if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(StateBox<T>), 0);
    #else
            void* memory = lua_newuserdata(L, sizeof(StateBox<T>));
    #endif
            new (memory) StateBox<T>{ state };
            lua_getfield(L, LUA_REGISTRYINDEX, metatable);
            lua_setmetatable(L, -2);
            state->self_ref = register_self_reference(L, -1, true);
        }

        void rtc_channel_open_cb(int rtc_id, void* ptr)
        {
            std::shared_ptr<RtcChannelControl> control = find_channel_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcDataChannelState> channel = control->state.lock();
            if (!rt || !channel || channel->closed.load())
            {
                return;
            }
            channel->open.store(true);
            RtcChannelOpenEvent event;
            event.target = make_event_target(*channel);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_channel_message_cb(int rtc_id, const char* message, int size, void* ptr)
        {
            std::shared_ptr<RtcChannelControl> control = find_channel_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcDataChannelState> channel = control->state.lock();
            if (!rt || !channel || channel->closed.load())
            {
                return;
            }
            int length = size < 0 ? -size - 1 : size;
            RtcChannelMessageEvent event;
            event.target = make_event_target(*channel);
            if (message != nullptr && length > 0)
            {
                event.data.assign(message, static_cast<std::size_t>(length));
            }
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_channel_closed_cb(int rtc_id, void* ptr)
        {
            std::shared_ptr<RtcChannelControl> control = find_channel_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcDataChannelState> channel = control->state.lock();
            if (!rt || !channel || channel->closed.load())
            {
                return;
            }
            channel->open.store(false);
            RtcChannelCloseEvent event;
            event.target = make_event_target(*channel);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_channel_error_cb(int rtc_id, const char* error, void* ptr)
        {
            std::shared_ptr<RtcChannelControl> control = find_channel_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcDataChannelState> channel = control->state.lock();
            if (!rt || !channel || channel->closed.load())
            {
                return;
            }
            RtcChannelErrorEvent event;
            event.target = make_event_target(*channel);
            event.message = error != nullptr ? std::string(error) : std::string("data channel error");
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        std::shared_ptr<RtcDataChannelState> create_channel_state(
            const std::shared_ptr<Runtime>& rt, const std::shared_ptr<RtcPeerState>& peer, int rtc_id)
        {
            auto channel = std::make_shared<RtcDataChannelState>();
            channel->id = rt->next_id.fetch_add(1);
            channel->runtime = rt;
            channel->rtc_id = rtc_id;
            std::shared_ptr<RtcChannelControl> control = register_channel_control(rtc_id, rt, channel);
            rtcSetUserPointer(rtc_id, control.get());
            rtcSetOpenCallback(rtc_id, &rtc_channel_open_cb);
            rtcSetMessageCallback(rtc_id, &rtc_channel_message_cb);
            rtcSetClosedCallback(rtc_id, &rtc_channel_closed_cb);
            rtcSetErrorCallback(rtc_id, &rtc_channel_error_cb);
            rt->add_aux_handle(channel);
            if (peer)
            {
                peer->add_channel(channel);
            }
            return channel;
        }

        bool RtcDataChannelState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<RtcDataChannelState> channel = std::static_pointer_cast<RtcDataChannelState>(self);
            if (std::holds_alternative<RtcChannelOpenEvent>(payload))
            {
                invoke_channel_callback(L, channel, channel->on_open_ref, nullptr);
                return true;
            }
            if (auto* event = std::get_if<RtcChannelMessageEvent>(&payload))
            {
                invoke_channel_callback(L, channel, channel->on_message_ref, [&](lua_State* L) {
                    push_string(L, event->data);
                    return 1;
                });
                return true;
            }
            if (std::holds_alternative<RtcChannelCloseEvent>(payload))
            {
                invoke_channel_callback(L, channel, channel->on_close_ref, nullptr);
                return true;
            }
            if (auto* event = std::get_if<RtcChannelErrorEvent>(&payload))
            {
                invoke_channel_callback(L, channel, channel->on_error_ref, [&](lua_State* L) {
                    push_string(L, event->message);
                    return 1;
                });
                return true;
            }
            return false;
        }

        bool RtcPeerState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<RtcPeerState> peer = std::static_pointer_cast<RtcPeerState>(self);
            if (auto* event = std::get_if<RtcPeerLocalDescriptionEvent>(&payload))
            {
                invoke_peer_callback(L, peer, peer->on_local_description_ref, [&](lua_State* L) {
                    push_string(L, event->sdp);
                    push_string(L, event->type);
                    return 2;
                });
                return true;
            }
            if (auto* event = std::get_if<RtcPeerLocalCandidateEvent>(&payload))
            {
                invoke_peer_callback(L, peer, peer->on_local_candidate_ref, [&](lua_State* L) {
                    push_string(L, event->candidate);
                    push_string(L, event->mid);
                    return 2;
                });
                return true;
            }
            if (auto* event = std::get_if<RtcPeerStateEvent>(&payload))
            {
                invoke_peer_callback(L, peer, peer->on_state_ref, [&](lua_State* L) {
                    push_string(L, event->name);
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<RtcPeerIceStateEvent>(&payload))
            {
                invoke_peer_callback(L, peer, peer->on_ice_state_ref, [&](lua_State* L) {
                    push_string(L, event->name);
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<RtcPeerGatheringStateEvent>(&payload))
            {
                invoke_peer_callback(L, peer, peer->on_gathering_state_ref, [&](lua_State* L) {
                    push_string(L, event->name);
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<RtcPeerDataChannelEvent>(&payload))
            {
                std::shared_ptr<AuxHandle> aux = resolve_aux_event(runtime, event->child);
                if (!aux)
                {
                    return true;
                }
                std::shared_ptr<RtcDataChannelState> channel = std::static_pointer_cast<RtcDataChannelState>(aux);
                if (peer->closed.load())
                {
                    if (!channel->cleaned.exchange(true))
                    {
                        channel->closed.store(true);
                        channel->stop_transport();
                        channel->release_refs(L);
                        if (auto owner = channel->runtime.lock())
                        {
                            owner->remove_aux_handle(channel->id, L);
                        }
                    }
                    return true;
                }
                int top = lua_gettop(L);
                if (peer->on_data_channel_ref != LUA_NOREF && peer->on_data_channel_ref != LUA_REFNIL && peer->self_ref != LUA_NOREF)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, peer->on_data_channel_ref);
                    if (push_self_reference(L, peer->self_ref))
                    {
                        push_rtc_userdata(L, channel, "selenite.rtc.data_channel");
                        if (lua_pcall(L, 2, 0, 0) != 0)
                        {
                            const char* message = lua_tolstring(L, -1, nullptr);
                            report_callback_error(L, "rtc callback", message);
                            lua_pop(L, 1);
                        }
                    }
                }
                else
                {
                    push_rtc_userdata(L, channel, "selenite.rtc.data_channel");
                }
                lua_settop(L, top);
                return true;
            }
            return false;
        }

        void rtc_peer_local_description_cb(int rtc_id, const char* sdp, const char* type, void* ptr)
        {
            std::shared_ptr<RtcPeerControl> control = find_peer_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcPeerState> peer = control->state.lock();
            if (!rt || !peer || peer->closed.load())
            {
                return;
            }
            RtcPeerLocalDescriptionEvent event;
            event.target = make_event_target(*peer);
            event.sdp = sdp != nullptr ? std::string(sdp) : std::string();
            event.type = type != nullptr ? std::string(type) : std::string();
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_peer_local_candidate_cb(int rtc_id, const char* cand, const char* mid, void* ptr)
        {
            std::shared_ptr<RtcPeerControl> control = find_peer_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcPeerState> peer = control->state.lock();
            if (!rt || !peer || peer->closed.load())
            {
                return;
            }
            RtcPeerLocalCandidateEvent event;
            event.target = make_event_target(*peer);
            event.candidate = cand != nullptr ? std::string(cand) : std::string();
            event.mid = mid != nullptr ? std::string(mid) : std::string();
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_peer_state_cb(int rtc_id, rtcState state, void* ptr)
        {
            std::shared_ptr<RtcPeerControl> control = find_peer_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcPeerState> peer = control->state.lock();
            if (!rt || !peer || peer->closed.load())
            {
                return;
            }
            peer->state.store(static_cast<int>(state));
            RtcPeerStateEvent event;
            event.target = make_event_target(*peer);
            event.name = rtc_state_name(static_cast<int>(state));
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_peer_ice_state_cb(int rtc_id, rtcIceState state, void* ptr)
        {
            std::shared_ptr<RtcPeerControl> control = find_peer_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcPeerState> peer = control->state.lock();
            if (!rt || !peer || peer->closed.load())
            {
                return;
            }
            RtcPeerIceStateEvent event;
            event.target = make_event_target(*peer);
            event.name = rtc_ice_state_name(state);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_peer_gathering_state_cb(int rtc_id, rtcGatheringState state, void* ptr)
        {
            std::shared_ptr<RtcPeerControl> control = find_peer_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcPeerState> peer = control->state.lock();
            if (!rt || !peer || peer->closed.load())
            {
                return;
            }
            RtcPeerGatheringStateEvent event;
            event.target = make_event_target(*peer);
            event.name = rtc_gathering_state_name(state);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void rtc_peer_data_channel_cb(int rtc_id, int dc, void* ptr)
        {
            std::shared_ptr<RtcPeerControl> control = find_peer_control(rtc_id, ptr);
            if (!control)
            {
                return;
            }
            std::shared_ptr<Runtime> rt = control->runtime.lock();
            std::shared_ptr<RtcPeerState> peer = control->state.lock();
            if (!rt || !peer || peer->closed.load())
            {
                if (dc >= 0)
                {
                    rtcDeleteDataChannel(dc);
                }
                return;
            }
            std::shared_ptr<RtcDataChannelState> channel = create_channel_state(rt, peer, dc);
            RtcPeerDataChannelEvent event;
            event.target = make_event_target(*peer);
            event.child = make_event_target(*channel);
            if (!rt->post_event(make_stabilized_event(std::move(event))))
            {
                channel->closed.store(true);
                channel->stop_transport();
                rt->remove_aux_handle(channel->id);
            }
        }

        void RtcPeerState::add_channel(const std::shared_ptr<RtcDataChannelState>& channel)
        {
            std::lock_guard<std::mutex> lock(channels_mutex);
            channels.push_back(channel);
        }

        void RtcPeerState::stop_transport()
        {
            if (stopped.exchange(true))
            {
                return;
            }
            unregister_peer_control(control);
            std::vector<std::shared_ptr<RtcDataChannelState>> children;
            {
                std::lock_guard<std::mutex> lock(channels_mutex);
                for (auto& weak : channels)
                {
                    if (auto child = weak.lock())
                    {
                        children.push_back(child);
                    }
                }
                channels.clear();
            }
            for (auto& child : children)
            {
                child->closed.store(true);
                child->stop_transport();
            }
            if (rtc_id >= 0)
            {
                rtcDeletePeerConnection(rtc_id);
                rtc_id = -1;
            }
        }

        void RtcPeerState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_state_ref);
            unref_ref(L, on_ice_state_ref);
            unref_ref(L, on_gathering_state_ref);
            unref_ref(L, on_local_description_ref);
            unref_ref(L, on_local_candidate_ref);
            unref_ref(L, on_data_channel_ref);
        }

        void RtcDataChannelState::stop_transport()
        {
            if (stopped.exchange(true))
            {
                return;
            }
            unregister_channel_control(control);
            if (rtc_id >= 0)
            {
                rtcDeleteDataChannel(rtc_id);
                rtc_id = -1;
            }
        }

        void RtcDataChannelState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_open_ref);
            unref_ref(L, on_message_ref);
            unref_ref(L, on_close_ref);
            unref_ref(L, on_error_ref);
        }

        std::shared_ptr<RtcPeerState> check_peer_state(lua_State* L, int index)
        {
            StateBox<RtcPeerState>* box = static_cast<StateBox<RtcPeerState>*>(luaL_checkudata(L, index, "selenite.rtc.peer"));
            return box->state;
        }

        std::shared_ptr<RtcDataChannelState> check_channel_state(lua_State* L, int index)
        {
            StateBox<RtcDataChannelState>* box = static_cast<StateBox<RtcDataChannelState>*>(luaL_checkudata(L, index, "selenite.rtc.data_channel"));
            return box->state;
        }

        template<typename T> int rtc_state_gc(lua_State* L)
        {
            StateBox<T>* box = static_cast<StateBox<T>*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<T> state = box->state;
                if (state && !state->cleaned.exchange(true))
                {
                    state->closed.store(true);
                    state->stop_transport();
                    state->release_refs(L);
                    if (auto rt = state->runtime.lock())
                    {
                        rt->remove_aux_handle(state->id, L);
                    }
                }
                box->~StateBox<T>();
            }
            return 0;
        }

        int rtc_peer_gc(lua_State* L)
        {
            return rtc_state_gc<RtcPeerState>(L);
        }

        int rtc_channel_gc(lua_State* L)
        {
            return rtc_state_gc<RtcDataChannelState>(L);
        }

        bool table_bool(lua_State* L, int index, const char* name, bool fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            bool value = fallback;
            if (lua_type(L, -1) == LUA_TBOOLEAN)
            {
                value = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);
            return value;
        }

        bool table_string(lua_State* L, int index, const char* name, std::string& out)
        {
            if (!lua_istable(L, index))
            {
                return false;
            }
            lua_getfield(L, index, name);
            bool ok = false;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                out.assign(value, len);
                ok = true;
            }
            lua_pop(L, 1);
            return ok;
        }

        long table_integer(lua_State* L, int index, const char* name, long fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            long value = fallback;
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                value = static_cast<long>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);
            return value;
        }

        int take_handler(lua_State* L, int index, const char* name)
        {
            if (!lua_istable(L, index))
            {
                return LUA_NOREF;
            }
            lua_getfield(L, index, name);
            if (lua_isfunction(L, -1))
            {
                return luaL_ref(L, LUA_REGISTRYINDEX);
            }
            lua_pop(L, 1);
            return LUA_NOREF;
        }

        bool valid_description_type(const char* type)
        {
            return std::strcmp(type, "offer") == 0 || std::strcmp(type, "answer") == 0 || std::strcmp(type, "pranswer") == 0
                || std::strcmp(type, "rollback") == 0;
        }

        bool parse_certificate_type(lua_State* L, int index, rtcCertificateType& out)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            lua_getfield(L, index, "certificate_type");
            bool ok = true;
            if (!lua_isnil(L, -1))
            {
                ok = false;
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    const char* value = lua_tostring(L, -1);
                    if (std::strcmp(value, "default") == 0)
                    {
                        out = RTC_CERTIFICATE_DEFAULT;
                        ok = true;
                    }
                    else if (std::strcmp(value, "ecdsa") == 0)
                    {
                        out = RTC_CERTIFICATE_ECDSA;
                        ok = true;
                    }
                    else if (std::strcmp(value, "rsa") == 0)
                    {
                        out = RTC_CERTIFICATE_RSA;
                        ok = true;
                    }
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        bool parse_transport_policy(lua_State* L, int index, rtcTransportPolicy& out)
        {
            if (!lua_istable(L, index))
            {
                return true;
            }
            lua_getfield(L, index, "transport_policy");
            bool ok = true;
            if (!lua_isnil(L, -1))
            {
                ok = false;
                if (lua_type(L, -1) == LUA_TSTRING)
                {
                    const char* value = lua_tostring(L, -1);
                    if (std::strcmp(value, "all") == 0)
                    {
                        out = RTC_TRANSPORT_POLICY_ALL;
                        ok = true;
                    }
                    else if (std::strcmp(value, "relay") == 0)
                    {
                        out = RTC_TRANSPORT_POLICY_RELAY;
                        ok = true;
                    }
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        int push_rtc_error(lua_State* L, int result)
        {
            lua_pushnil(L);
            lua_pushstring(L, result == RTC_ERR_INVALID ? "invalid_argument" : "rtc_error");
            return 2;
        }

        int rtc_peer_create_data_channel(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t label_len = 0;
            const char* label = luaL_checklstring(L, 2, &label_len);
            int options_index = lua_istable(L, 3) ? 3 : 0;

            rtcDataChannelInit init = {};
            std::string protocol;
            if (options_index > 0)
            {
                bool unreliable = table_bool(L, options_index, "unreliable", false);
                long life = table_integer(L, options_index, "max_packet_life_time", 0);
                long retransmits = table_integer(L, options_index, "max_retransmits", 0);
                long stream = table_integer(L, options_index, "stream", 0);
                if (life < 0 || retransmits < 0 || stream < 0 || stream > 65534
                    || static_cast<unsigned long long>(life) > std::numeric_limits<unsigned int>::max()
                    || static_cast<unsigned long long>(retransmits) > std::numeric_limits<unsigned int>::max())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                init.reliability.unordered = table_bool(L, options_index, "unordered", false);
                init.reliability.unreliable = unreliable || life > 0 || retransmits > 0;
                init.reliability.maxPacketLifeTime = static_cast<unsigned int>(life);
                init.reliability.maxRetransmits = static_cast<unsigned int>(retransmits);
                table_string(L, options_index, "protocol", protocol);
                init.protocol = protocol.empty() ? nullptr : protocol.c_str();
                init.negotiated = table_bool(L, options_index, "negotiated", false);
                init.manualStream = table_bool(L, options_index, "manual_stream", false);
                init.stream = static_cast<std::uint16_t>(stream);
            }

            int dc_id = rtcCreateDataChannelEx(peer->rtc_id, label, &init);
            if (dc_id < 0)
            {
                return push_rtc_error(L, dc_id);
            }
            std::shared_ptr<Runtime> rt = peer->runtime.lock();
            if (!rt)
            {
                rtcDeleteDataChannel(dc_id);
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::shared_ptr<RtcDataChannelState> channel = create_channel_state(rt, peer, dc_id);
            push_rtc_userdata(L, channel, "selenite.rtc.data_channel");
            return 1;
        }

        int rtc_peer_set_local_description(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            const char* type = nullptr;
            if (!lua_isnoneornil(L, 2))
            {
                type = luaL_checkstring(L, 2);
                if (!valid_description_type(type))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            int result = rtcSetLocalDescription(peer->rtc_id, type);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int rtc_peer_set_remote_description(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            const char* sdp = luaL_checkstring(L, 2);
            const char* type = luaL_checkstring(L, 3);
            if (!valid_description_type(type))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            int result = rtcSetRemoteDescription(peer->rtc_id, sdp, type);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int rtc_peer_add_remote_candidate(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            const char* cand = luaL_checkstring(L, 2);
            const char* mid = nullptr;
            if (!lua_isnoneornil(L, 3))
            {
                mid = luaL_checkstring(L, 3);
            }
            int result = rtcAddRemoteCandidate(peer->rtc_id, cand, mid);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int rtc_peer_local_description(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!lua_isnoneornil(L, 2))
            {
                const char* type = luaL_checkstring(L, 2);
                if (!valid_description_type(type))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::string actual;
                int type_result = fill_rtc_buffer(
                    [peer](char* buffer, int size) { return rtcGetLocalDescriptionType(peer->rtc_id, buffer, size); }, actual);
                if (type_result != RTC_ERR_SUCCESS)
                {
                    return push_rtc_error(L, type_result);
                }
                if (actual != type)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "rtc_error");
                    return 2;
                }
            }
            std::string sdp;
            int result = fill_rtc_buffer([peer](char* buffer, int size) { return rtcGetLocalDescription(peer->rtc_id, buffer, size); }, sdp);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            push_string(L, sdp);
            return 1;
        }

        int rtc_peer_remote_description(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!lua_isnoneornil(L, 2))
            {
                const char* type = luaL_checkstring(L, 2);
                if (!valid_description_type(type))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::string actual;
                int type_result = fill_rtc_buffer(
                    [peer](char* buffer, int size) { return rtcGetRemoteDescriptionType(peer->rtc_id, buffer, size); }, actual);
                if (type_result != RTC_ERR_SUCCESS)
                {
                    return push_rtc_error(L, type_result);
                }
                if (actual != type)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "rtc_error");
                    return 2;
                }
            }
            std::string sdp;
            int result = fill_rtc_buffer([peer](char* buffer, int size) { return rtcGetRemoteDescription(peer->rtc_id, buffer, size); }, sdp);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            push_string(L, sdp);
            return 1;
        }

        int rtc_peer_close(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load() || peer->rtc_id < 0)
            {
                lua_pushboolean(L, 1);
                return 1;
            }
            peer->close_requested.store(true);
            rtcClosePeerConnection(peer->rtc_id);
            lua_pushboolean(L, 1);
            return 1;
        }

        int rtc_peer_is_closed(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            bool closed = !peer || peer->closed.load() || peer->close_requested.load() || peer->state.load() == RTC_CLOSED;
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int rtc_peer_state_value(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushstring(L, "closed");
                return 1;
            }
            lua_pushstring(L, rtc_state_name(peer->state.load()));
            return 1;
        }

        int rtc_peer_set_on_state(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, peer->on_state_ref);
            peer->on_state_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_peer_set_on_ice_state(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, peer->on_ice_state_ref);
            peer->on_ice_state_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_peer_set_on_gathering_state(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, peer->on_gathering_state_ref);
            peer->on_gathering_state_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_peer_set_on_local_description(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, peer->on_local_description_ref);
            peer->on_local_description_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_peer_set_on_local_candidate(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, peer->on_local_candidate_ref);
            peer->on_local_candidate_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_peer_set_on_data_channel(lua_State* L)
        {
            std::shared_ptr<RtcPeerState> peer = check_peer_state(L, 1);
            if (!peer || peer->closed.load() || peer->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, peer->on_data_channel_ref);
            peer->on_data_channel_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_peer_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "create_data_channel") == 0)
                {
                    fn = &rtc_peer_create_data_channel;
                }
                else if (std::strcmp(key, "set_local_description") == 0)
                {
                    fn = &rtc_peer_set_local_description;
                }
                else if (std::strcmp(key, "set_remote_description") == 0)
                {
                    fn = &rtc_peer_set_remote_description;
                }
                else if (std::strcmp(key, "add_remote_candidate") == 0)
                {
                    fn = &rtc_peer_add_remote_candidate;
                }
                else if (std::strcmp(key, "local_description") == 0)
                {
                    fn = &rtc_peer_local_description;
                }
                else if (std::strcmp(key, "remote_description") == 0)
                {
                    fn = &rtc_peer_remote_description;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &rtc_peer_close;
                }
                else if (std::strcmp(key, "is_closed") == 0)
                {
                    fn = &rtc_peer_is_closed;
                }
                else if (std::strcmp(key, "state") == 0)
                {
                    fn = &rtc_peer_state_value;
                }
                else if (std::strcmp(key, "on_state") == 0)
                {
                    fn = &rtc_peer_set_on_state;
                }
                else if (std::strcmp(key, "on_ice_state") == 0)
                {
                    fn = &rtc_peer_set_on_ice_state;
                }
                else if (std::strcmp(key, "on_gathering_state") == 0)
                {
                    fn = &rtc_peer_set_on_gathering_state;
                }
                else if (std::strcmp(key, "on_local_description") == 0)
                {
                    fn = &rtc_peer_set_on_local_description;
                }
                else if (std::strcmp(key, "on_local_candidate") == 0)
                {
                    fn = &rtc_peer_set_on_local_candidate;
                }
                else if (std::strcmp(key, "on_data_channel") == 0)
                {
                    fn = &rtc_peer_set_on_data_channel;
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

        int rtc_channel_send(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::size_t length = 0;
            const char* data = luaL_checklstring(L, 2, &length);
            if (length > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            int result = rtcSendMessage(channel->rtc_id, data, static_cast<int>(length));
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int rtc_channel_close(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushboolean(L, 1);
                return 1;
            }
            channel->close_requested.store(true);
            rtcClose(channel->rtc_id);
            lua_pushboolean(L, 1);
            return 1;
        }

        int rtc_channel_is_open(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            bool open = channel && !channel->closed.load() && !channel->close_requested.load() && channel->rtc_id >= 0
                && (channel->open.load() || rtcIsOpen(channel->rtc_id));
            lua_pushboolean(L, open ? 1 : 0);
            return 1;
        }

        int rtc_channel_is_closed(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            bool closed = !channel || channel->closed.load() || channel->close_requested.load();
            if (!closed && channel->rtc_id >= 0)
            {
                closed = rtcIsClosed(channel->rtc_id);
            }
            lua_pushboolean(L, closed ? 1 : 0);
            return 1;
        }

        int rtc_channel_label(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::string label;
            int result = fill_rtc_buffer([channel](char* buffer, int size) { return rtcGetDataChannelLabel(channel->rtc_id, buffer, size); }, label);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            push_string(L, label);
            return 1;
        }

        int rtc_channel_protocol(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            std::string protocol;
            int result = fill_rtc_buffer(
                [channel](char* buffer, int size) { return rtcGetDataChannelProtocol(channel->rtc_id, buffer, size); }, protocol);
            if (result != RTC_ERR_SUCCESS)
            {
                return push_rtc_error(L, result);
            }
            push_string(L, protocol);
            return 1;
        }

        int rtc_channel_stream(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int stream = rtcGetDataChannelStream(channel->rtc_id);
            if (stream < 0)
            {
                return push_rtc_error(L, stream);
            }
            lua_pushinteger(L, static_cast<lua_Integer>(stream));
            return 1;
        }

        int rtc_channel_buffered_amount(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int amount = rtcGetBufferedAmount(channel->rtc_id);
            if (amount < 0)
            {
                return push_rtc_error(L, amount);
            }
            lua_pushinteger(L, static_cast<lua_Integer>(amount));
            return 1;
        }

        int rtc_channel_max_message_size(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load() || channel->rtc_id < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            int size = rtcMaxMessageSize(channel->rtc_id);
            if (size < 0)
            {
                return push_rtc_error(L, size);
            }
            lua_pushinteger(L, static_cast<lua_Integer>(size));
            return 1;
        }

        int rtc_channel_set_on_open(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, channel->on_open_ref);
            channel->on_open_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_channel_set_on_message(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, channel->on_message_ref);
            channel->on_message_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_channel_set_on_close(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, channel->on_close_ref);
            channel->on_close_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_channel_set_on_error(lua_State* L)
        {
            std::shared_ptr<RtcDataChannelState> channel = check_channel_state(L, 1);
            if (!channel || channel->closed.load() || channel->close_requested.load())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, channel->on_error_ref);
            channel->on_error_ref = ref;
            lua_pushvalue(L, 1);
            return 1;
        }

        int rtc_channel_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "send") == 0)
                {
                    fn = &rtc_channel_send;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &rtc_channel_close;
                }
                else if (std::strcmp(key, "is_open") == 0)
                {
                    fn = &rtc_channel_is_open;
                }
                else if (std::strcmp(key, "is_closed") == 0)
                {
                    fn = &rtc_channel_is_closed;
                }
                else if (std::strcmp(key, "label") == 0)
                {
                    fn = &rtc_channel_label;
                }
                else if (std::strcmp(key, "protocol") == 0)
                {
                    fn = &rtc_channel_protocol;
                }
                else if (std::strcmp(key, "stream") == 0)
                {
                    fn = &rtc_channel_stream;
                }
                else if (std::strcmp(key, "buffered_amount") == 0)
                {
                    fn = &rtc_channel_buffered_amount;
                }
                else if (std::strcmp(key, "max_message_size") == 0)
                {
                    fn = &rtc_channel_max_message_size;
                }
                else if (std::strcmp(key, "on_open") == 0)
                {
                    fn = &rtc_channel_set_on_open;
                }
                else if (std::strcmp(key, "on_message") == 0)
                {
                    fn = &rtc_channel_set_on_message;
                }
                else if (std::strcmp(key, "on_close") == 0)
                {
                    fn = &rtc_channel_set_on_close;
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = &rtc_channel_set_on_error;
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
    } // namespace

    void rtc_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.rtc.peer") != 0)
        {
            lua_pushcclosure(L, &rtc_peer_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rtc_peer_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.rtc.data_channel") != 0)
        {
            lua_pushcclosure(L, &rtc_channel_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &rtc_channel_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int rtc_peer(lua_State* L)
    {
        int options_index = lua_istable(L, 1) ? 1 : 0;

        rtcConfiguration config = {};
        config.certificateType = RTC_CERTIFICATE_DEFAULT;
        config.iceTransportPolicy = RTC_TRANSPORT_POLICY_ALL;

        std::vector<std::string> ice_server_strings;
        std::vector<const char*> ice_server_ptrs;
        std::string bind_address;

        if (options_index > 0)
        {
            lua_getfield(L, options_index, "ice_servers");
            if (lua_istable(L, -1))
            {
                std::size_t count = table_array_length(L, -1);
                for (std::size_t i = 1; i <= count; ++i)
                {
                    lua_rawgeti(L, -1, static_cast<lua_Integer>(i));
                    if (lua_type(L, -1) != LUA_TSTRING)
                    {
                        lua_pop(L, 2);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, -1, &length);
                    ice_server_strings.emplace_back(value, length);
                    lua_pop(L, 1);
                }
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            lua_pop(L, 1);

            if (!parse_certificate_type(L, options_index, config.certificateType))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!parse_transport_policy(L, options_index, config.iceTransportPolicy))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            table_string(L, options_index, "bind_address", bind_address);
            config.enableIceTcp = table_bool(L, options_index, "enable_ice_tcp", false);
            config.enableIceUdpMux = table_bool(L, options_index, "enable_ice_udp_mux", false);
            config.disableAutoNegotiation = table_bool(L, options_index, "disable_auto_negotiation", false);
            bool disable_fingerprint = table_bool(L, options_index, "disable_fingerprint_verification", false);
    #if SELENITE_RTC_FINGERPRINT_TOGGLE
            config.disableFingerprintVerification = disable_fingerprint;
    #else
            if (disable_fingerprint)
            {
                lua_pushnil(L);
                lua_pushstring(L, "unsupported");
                return 2;
            }
    #endif

            long port_begin = table_integer(L, options_index, "port_range_begin", 0);
            long port_end = table_integer(L, options_index, "port_range_end", 0);
            if (port_begin < 0 || port_begin > 65535 || port_end < 0 || port_end > 65535)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (port_begin > 0 && port_end > 0 && port_begin > port_end)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            config.portRangeBegin = static_cast<std::uint16_t>(port_begin);
            config.portRangeEnd = static_cast<std::uint16_t>(port_end);

            long mtu = table_integer(L, options_index, "mtu", 0);
            long max_message_size = table_integer(L, options_index, "max_message_size", 0);
            if (mtu < 0 || max_message_size < 0 || mtu > std::numeric_limits<int>::max() || max_message_size > std::numeric_limits<int>::max())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            config.mtu = static_cast<int>(mtu);
            config.maxMessageSize = static_cast<int>(max_message_size);
        }

        for (auto& server : ice_server_strings)
        {
            ice_server_ptrs.push_back(server.c_str());
        }
        config.iceServers = ice_server_ptrs.empty() ? nullptr : ice_server_ptrs.data();
        config.iceServersCount = static_cast<int>(ice_server_ptrs.size());
        config.bindAddress = bind_address.empty() ? nullptr : bind_address.c_str();

        std::shared_ptr<Runtime> rt = get_runtime(L);
        if (!rt)
        {
            lua_pushnil(L);
            lua_pushstring(L, "rtc_error");
            return 2;
        }

        int rtc_id = rtcCreatePeerConnection(&config);
        if (rtc_id < 0)
        {
            lua_pushnil(L);
            lua_pushstring(L, "rtc_error");
            return 2;
        }

        auto peer = std::make_shared<RtcPeerState>();
        peer->id = rt->next_id.fetch_add(1);
        peer->runtime = rt;
        peer->rtc_id = rtc_id;

        std::shared_ptr<RtcPeerControl> control = register_peer_control(rtc_id, rt, peer);
        rtcSetUserPointer(rtc_id, control.get());

        bool callbacks_ok = rtcSetLocalDescriptionCallback(rtc_id, &rtc_peer_local_description_cb) == RTC_ERR_SUCCESS
            && rtcSetLocalCandidateCallback(rtc_id, &rtc_peer_local_candidate_cb) == RTC_ERR_SUCCESS
            && rtcSetStateChangeCallback(rtc_id, &rtc_peer_state_cb) == RTC_ERR_SUCCESS
            && rtcSetIceStateChangeCallback(rtc_id, &rtc_peer_ice_state_cb) == RTC_ERR_SUCCESS
            && rtcSetGatheringStateChangeCallback(rtc_id, &rtc_peer_gathering_state_cb) == RTC_ERR_SUCCESS
            && rtcSetDataChannelCallback(rtc_id, &rtc_peer_data_channel_cb) == RTC_ERR_SUCCESS;
        if (!callbacks_ok)
        {
            unregister_peer_control(control);
            rtcDeletePeerConnection(rtc_id);
            lua_pushnil(L);
            lua_pushstring(L, "rtc_error");
            return 2;
        }

        rt->add_aux_handle(peer);
        push_rtc_userdata(L, peer, "selenite.rtc.peer");

        if (options_index > 0)
        {
            peer->on_local_description_ref = take_handler(L, options_index, "on_local_description");
            peer->on_local_candidate_ref = take_handler(L, options_index, "on_local_candidate");
            peer->on_state_ref = take_handler(L, options_index, "on_state");
            peer->on_ice_state_ref = take_handler(L, options_index, "on_ice_state");
            peer->on_gathering_state_ref = take_handler(L, options_index, "on_gathering_state");
            peer->on_data_channel_ref = take_handler(L, options_index, "on_data_channel");
        }

        return 1;
    }

    void rtc_cleanup_if_idle()
    {
        bool idle = false;
        {
            std::lock_guard<std::mutex> lock(g_rtc_mutex);
            idle = g_rtc_peers.empty() && g_rtc_channels.empty();
        }
        if (idle)
        {
            rtcCleanup();
        }
    }
#else
    void rtc_setup_metatables(lua_State*)
    {
    }

    int rtc_peer(lua_State* L)
    {
        lua_pushnil(L);
        lua_pushstring(L, "rtc_unavailable");
        return 2;
    }

    void rtc_cleanup_if_idle()
    {
    }
#endif
} // namespace selenite
