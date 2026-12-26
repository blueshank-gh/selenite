#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

struct lua_State;

namespace selenite
{
    struct Runtime;
    struct Handle;
    struct AuxHandle;
    struct EventTargetBase;
    class HttpExchange;
    struct RpcCompletionData;

    enum class EventTargetKind
    {
        handle,
        aux_handle,
        lifetime
    };

    struct EventTarget
    {
        std::uint64_t id = 0;
        std::uint64_t generation = 0;
        EventTargetKind kind = EventTargetKind::handle;

        bool operator==(const EventTarget&) const = default;
    };

    using EventHeaders = std::vector<std::pair<std::string, std::string>>;

    struct HttpRequestData
    {
        std::string method;
        std::string path;
        std::string body;
        std::string content_encoding;
        std::string version;
        std::string protocol;
        std::string remote_addr;
        int remote_port = 0;
        bool secure = false;
        EventHeaders headers;
        EventHeaders query;
        EventHeaders path_params;
        EventHeaders cookies;
    };

    struct SocketDataEvent
    {
        EventTarget target;
        std::string data;
        bool has_peer = false;
        std::string peer_host;
        std::uint16_t peer_port = 0;
    };

    struct SocketConnectEvent
    {
        EventTarget target;
    };

    struct SocketAcceptEvent
    {
        EventTarget target;
        EventTarget child;
    };

    struct SocketCloseEvent
    {
        EventTarget target;
    };

    struct SocketErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct SocketTimeoutEvent
    {
        EventTarget target;
        std::string message;
    };

    struct HttpRequestEvent
    {
        EventTarget target;
        std::shared_ptr<HttpExchange> exchange;
        std::shared_ptr<HttpRequestData> data;
    };

    struct HttpResponseEvent
    {
        EventTarget target;
        bool ok = true;
        int status = 0;
        std::string reason;
        std::string body;
        std::string url;
        std::string http_version;
        EventHeaders headers;
        std::string error_code;
        std::string error_message;
    };

    struct StreamChunkEvent
    {
        EventTarget target;
        std::string chunk;
        bool done = false;
        int status = 0;
        std::string reason;
        std::string url;
        std::string http_version;
        EventHeaders headers;
    };

    struct StreamDrainEvent
    {
        EventTarget target;
    };

    struct WebSocketMessageEvent
    {
        EventTarget target;
        std::string payload;
        bool binary = false;
    };

    struct WebSocketOpenEvent
    {
        EventTarget target;
    };

    struct WebSocketErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct WebSocketCloseEvent
    {
        EventTarget target;
    };

    struct WebSocketDisconnectEvent
    {
        EventTarget target;
    };

    struct WebSocketReconnectEvent
    {
        EventTarget target;
    };

    struct RpcCompletionEvent
    {
        EventTarget target;
        std::shared_ptr<RpcCompletionData> completion;
    };

    struct RpcNotifyCleanupEvent
    {
        EventTarget target;
    };

    struct RpcRequestDispatchEvent
    {
        EventTarget target;
    };

    struct RpcRequestCancelEvent
    {
        EventTarget target;
    };

    struct PromiseDeliveryEvent
    {
        EventTarget target;
    };

    struct PromiseTimeoutEvent
    {
        EventTarget target;
    };

    struct HttpChainCancelEvent
    {
        EventTarget target;
    };

    struct WsHandshakeTimeoutEvent
    {
        EventTarget target;
    };

    struct MqErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
        int mqtt_code = 0;
        bool has_mqtt_code = false;
        int reason_code = -1;
    };

    struct MqConnectEvent
    {
        EventTarget target;
    };

    struct MqReconnectEvent
    {
        EventTarget target;
    };

    struct MqDisconnectEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
        int reason_code = -1;
    };

    struct MqPublishCompletionEvent
    {
        EventTarget target;
        std::uint64_t completion_id = 0;
    };

    struct MqMessageEvent
    {
        EventTarget target;
        std::string topic;
        std::string payload;
        int qos = 0;
        bool retain = false;
        bool dup = false;
    };

    struct RedisClientConnectEvent
    {
        EventTarget target;
        bool reconnect = false;
    };

    struct RedisClientDisconnectEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct RedisClientErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct RedisRequestCompletionEvent
    {
        EventTarget target;
    };

    struct RedisSubscriptionMessageEvent
    {
        EventTarget target;
        std::string channel;
        std::string payload;
        std::string pattern;
        bool has_pattern = false;
    };

    struct RedisSubscriptionErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct SqlClientConnectEvent
    {
        EventTarget target;
        bool reconnect = false;
    };

    struct SqlClientDisconnectEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct SqlClientErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct SqlRequestCompletionEvent
    {
        EventTarget target;
    };

    struct NatsRequestCompletionEvent
    {
        EventTarget target;
    };

    struct NatsFlushCompletionEvent
    {
        EventTarget target;
    };

    struct NatsPullCompletionEvent
    {
        EventTarget target;
    };

    struct NatsClientErrorEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct NatsClientDisconnectEvent
    {
        EventTarget target;
        std::string code;
        std::string message;
    };

    struct NatsClientConnectEvent
    {
        EventTarget target;
        bool reconnect = false;
    };

    struct NatsMessageEvent
    {
        EventTarget target;
        std::uint64_t sid = 0;
        std::string subject;
        std::string reply;
        std::string payload;
        EventHeaders headers;
        int status = 0;
    };

    struct NatsKvResultEvent
    {
        enum class kind
        {
            keys,
            history,
            error
        };

        EventTarget target;
        kind type = kind::keys;
        std::vector<std::string> keys;
        std::string error_code;
        std::string error_message;
    };

    struct NatsConsumeResultEvent
    {
        EventTarget target;
        bool ok = false;
        std::string deliver_subject;
        std::string error_code;
        std::string error_message;
    };

    struct NatsObjectResultEvent
    {
        enum class kind
        {
            put,
            get,
            info,
            delete_object,
            list,
            create,
            error
        };

        EventTarget target;
        kind type = kind::error;
        bool ok = false;
        std::string value;
        std::string info_json;
        std::string error_code;
        std::string error_message;
    };

    struct RtcChannelOpenEvent
    {
        EventTarget target;
    };

    struct RtcChannelMessageEvent
    {
        EventTarget target;
        std::string data;
    };

    struct RtcChannelCloseEvent
    {
        EventTarget target;
    };

    struct RtcChannelErrorEvent
    {
        EventTarget target;
        std::string message;
    };

    struct RtcPeerLocalDescriptionEvent
    {
        EventTarget target;
        std::string sdp;
        std::string type;
    };

    struct RtcPeerLocalCandidateEvent
    {
        EventTarget target;
        std::string candidate;
        std::string mid;
    };

    struct RtcPeerStateEvent
    {
        EventTarget target;
        std::string name;
    };

    struct RtcPeerIceStateEvent
    {
        EventTarget target;
        std::string name;
    };

    struct RtcPeerGatheringStateEvent
    {
        EventTarget target;
        std::string name;
    };

    struct RtcPeerDataChannelEvent
    {
        EventTarget target;
        EventTarget child;
    };

    struct GenericEvent
    {
        EventTarget target;
        std::string name;
        std::string payload;
    };

    using EventPayload = std::variant<
        SocketDataEvent, SocketConnectEvent, SocketAcceptEvent, SocketCloseEvent, SocketErrorEvent, SocketTimeoutEvent, HttpRequestEvent,
        HttpResponseEvent, StreamChunkEvent, StreamDrainEvent, WebSocketMessageEvent, WebSocketOpenEvent, WebSocketErrorEvent, WebSocketCloseEvent,
        WebSocketDisconnectEvent, WebSocketReconnectEvent, RpcCompletionEvent, RpcNotifyCleanupEvent, RpcRequestDispatchEvent, RpcRequestCancelEvent,
        PromiseDeliveryEvent, PromiseTimeoutEvent, HttpChainCancelEvent, WsHandshakeTimeoutEvent, MqErrorEvent, MqConnectEvent, MqReconnectEvent,
        MqDisconnectEvent, MqPublishCompletionEvent, MqMessageEvent, RedisClientConnectEvent, RedisClientDisconnectEvent, RedisClientErrorEvent,
        RedisRequestCompletionEvent, RedisSubscriptionMessageEvent, RedisSubscriptionErrorEvent, SqlClientConnectEvent, SqlClientDisconnectEvent,
        SqlClientErrorEvent, SqlRequestCompletionEvent, NatsRequestCompletionEvent, NatsFlushCompletionEvent, NatsPullCompletionEvent,
        NatsClientErrorEvent, NatsClientDisconnectEvent, NatsClientConnectEvent, NatsMessageEvent, NatsKvResultEvent, NatsConsumeResultEvent,
        NatsObjectResultEvent, RtcChannelOpenEvent, RtcChannelMessageEvent, RtcChannelCloseEvent, RtcChannelErrorEvent, RtcPeerLocalDescriptionEvent,
        RtcPeerLocalCandidateEvent, RtcPeerStateEvent, RtcPeerIceStateEvent, RtcPeerGatheringStateEvent, RtcPeerDataChannelEvent, GenericEvent>;

    struct EventTargetBase
    {
        std::uint64_t id = 0;
        std::uint64_t generation = 0;
        std::atomic<bool> closed{ false };

        virtual ~EventTargetBase() = default;
        virtual bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) = 0;
    };

    struct StabilizedEvent
    {
        EventPayload payload;

        StabilizedEvent() = default;

        template<
            typename T, typename = std::enable_if_t<!std::is_same_v<std::decay_t<T>, StabilizedEvent> && std::is_constructible_v<EventPayload, T>>>
        explicit StabilizedEvent(T&& value)
            : payload(std::forward<T>(value))
        {
        }

        StabilizedEvent(const StabilizedEvent&) = delete;
        StabilizedEvent& operator=(const StabilizedEvent&) = delete;
        StabilizedEvent(StabilizedEvent&&) noexcept = default;
        StabilizedEvent& operator=(StabilizedEvent&&) noexcept = default;
    };

    template<typename T> StabilizedEvent make_stabilized_event(T&& payload)
    {
        return StabilizedEvent(EventPayload(std::in_place_type<std::decay_t<T>>, std::forward<T>(payload)));
    }

    EventTarget event_target(const EventPayload& payload);
    EventTarget& event_target(EventPayload& payload);

    std::shared_ptr<Handle> resolve_handle_event(Runtime& runtime, const EventTarget& target);
    std::shared_ptr<AuxHandle> resolve_aux_event(Runtime& runtime, const EventTarget& target);
    std::shared_ptr<EventTargetBase> resolve_lifetime_event(Runtime& runtime, const EventTarget& target);
    void dispatch_stabilized_event(Runtime& runtime, StabilizedEvent& event, lua_State* L);
} // namespace selenite
