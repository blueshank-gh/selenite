#include "selenite_mq.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

namespace selenite
{
    namespace
    {
        constexpr std::size_t k_mq_read_buffer = 65536;
        constexpr std::uint32_t k_mq_max_remaining = 268435455;
        constexpr std::size_t k_mq_default_max_packet_bytes = 1024 * 1024;
        constexpr long k_mq_default_keep_alive_s = 60;
        constexpr long k_mq_default_connect_timeout_ms = 30000;
        constexpr long k_mq_default_reconnect_delay_ms = 250;
        constexpr long k_mq_max_reconnect_delay_ms = 30000;

        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        struct MqClientState;
        struct MqSubscription;

        struct MqSubscriptionBox
        {
            std::shared_ptr<MqSubscription> sub;
        };

        struct MqUrlParts
        {
            std::string scheme;
            std::string host;
            int port = 0;
        };

        std::string ascii_lower(std::string value)
        {
            for (char& c : value)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            return value;
        }

        bool parse_mq_url(const std::string& url, MqUrlParts& out)
        {
            auto sep = url.find("://");
            if (sep == std::string::npos)
            {
                return false;
            }
            out.scheme = ascii_lower(url.substr(0, sep));
            if (out.scheme != "mqtt" && out.scheme != "mqtts")
            {
                return false;
            }
            std::size_t pos = sep + 3;
            std::size_t authority_end = url.find_first_of("/?#", pos);
            std::string authority = url.substr(pos, authority_end == std::string::npos ? std::string::npos : authority_end - pos);
            if (authority.empty())
            {
                return false;
            }

            if (authority[0] == '[')
            {
                auto close = authority.find(']');
                if (close == std::string::npos)
                {
                    return false;
                }
                out.host = authority.substr(1, close - 1);
                if (close + 1 < authority.size() && authority[close + 1] == ':')
                {
                    out.port = std::atoi(authority.c_str() + close + 2);
                }
            }
            else
            {
                auto colon = authority.find(':');
                if (colon != std::string::npos && authority.find(':', colon + 1) == std::string::npos)
                {
                    out.host = authority.substr(0, colon);
                    out.port = std::atoi(authority.c_str() + colon + 1);
                }
                else
                {
                    out.host = authority;
                }
            }

            if (out.host.empty())
            {
                return false;
            }
            if (out.port <= 0 || out.port > 65535)
            {
                out.port = out.scheme == "mqtts" ? 8883 : 1883;
            }
            return true;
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

        void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        void push_mq_error_table(
            lua_State* L, const std::string& code, const std::string& message, std::uint64_t handle, int mqtt_code, bool has_mqtt_code,
            int reason_code = -1)
        {
            lua_createtable(L, 0, (has_mqtt_code ? 5 : 4) + (reason_code >= 0 ? 1 : 0));
            push_string(L, code);
            lua_setfield(L, -2, "code");
            push_string(L, message);
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "mq");
            lua_setfield(L, -2, "module");
            lua_pushinteger(L, static_cast<lua_Integer>(handle));
            lua_setfield(L, -2, "handle");
            if (has_mqtt_code)
            {
                lua_pushinteger(L, static_cast<lua_Integer>(mqtt_code));
                lua_setfield(L, -2, "mqtt_code");
            }
            if (reason_code >= 0)
            {
                lua_pushinteger(L, static_cast<lua_Integer>(reason_code));
                lua_setfield(L, -2, "reason_code");
            }
        }

        void append_u16(std::string& out, std::uint16_t value)
        {
            out.push_back(static_cast<char>((value >> 8) & 0xff));
            out.push_back(static_cast<char>(value & 0xff));
        }

        void append_varint(std::string& out, std::uint32_t value)
        {
            do
            {
                std::uint8_t digit = static_cast<std::uint8_t>(value % 128);
                value /= 128;
                if (value > 0)
                {
                    digit = static_cast<std::uint8_t>(digit | 0x80);
                }
                out.push_back(static_cast<char>(digit));
            } while (value > 0);
        }

        bool read_varint_at(const std::string& data, std::size_t& pos, std::uint32_t& out)
        {
            std::uint32_t value = 0;
            std::uint32_t multiplier = 1;
            for (int bytes = 0; bytes < 4; ++bytes)
            {
                if (pos >= data.size())
                {
                    return false;
                }
                std::uint8_t digit = static_cast<std::uint8_t>(data[pos++]);
                value += static_cast<std::uint32_t>(digit & 0x7f) * multiplier;
                if ((digit & 0x80) == 0)
                {
                    out = value;
                    return true;
                }
                multiplier *= 128;
            }
            return false;
        }

        bool skip_mq_properties(const std::string& data, std::size_t& pos)
        {
            std::uint32_t length = 0;
            if (!read_varint_at(data, pos, length))
            {
                return false;
            }
            if (pos + length > data.size())
            {
                return false;
            }
            pos += length;
            return true;
        }

        void append_mq_string(std::string& out, const std::string& value)
        {
            append_u16(out, static_cast<std::uint16_t>(value.size()));
            out.append(value);
        }

        std::string build_packet(std::uint8_t first, const std::string& body)
        {
            if (body.size() > k_mq_max_remaining)
            {
                return std::string();
            }
            std::string out;
            out.reserve(body.size() + 5);
            out.push_back(static_cast<char>(first));
            std::uint32_t remaining = static_cast<std::uint32_t>(body.size());
            do
            {
                std::uint8_t digit = static_cast<std::uint8_t>(remaining % 128);
                remaining /= 128;
                if (remaining > 0)
                {
                    digit = static_cast<std::uint8_t>(digit | 0x80);
                }
                out.push_back(static_cast<char>(digit));
            } while (remaining > 0);
            out.append(body);
            return out;
        }

        bool read_u16_at(const std::string& data, std::size_t& pos, std::uint16_t& out)
        {
            if (pos + 2 > data.size())
            {
                return false;
            }
            out = static_cast<std::uint16_t>((static_cast<std::uint8_t>(data[pos]) << 8) | static_cast<std::uint8_t>(data[pos + 1]));
            pos += 2;
            return true;
        }

        bool read_mq_string(const std::string& data, std::size_t& pos, std::string& out)
        {
            std::uint16_t length = 0;
            if (!read_u16_at(data, pos, length))
            {
                return false;
            }
            if (pos + length > data.size())
            {
                return false;
            }
            out.assign(data.data() + pos, length);
            pos += length;
            return true;
        }

        std::vector<std::string> split_topic(const std::string& value)
        {
            std::vector<std::string> parts;
            std::size_t start = 0;
            while (true)
            {
                std::size_t slash = value.find('/', start);
                if (slash == std::string::npos)
                {
                    parts.push_back(value.substr(start));
                    break;
                }
                parts.push_back(value.substr(start, slash - start));
                start = slash + 1;
            }
            return parts;
        }

        bool mq_valid_topic_name(const std::string& topic)
        {
            if (topic.empty() || topic.size() > 65535)
            {
                return false;
            }
            return topic.find('#') == std::string::npos && topic.find('+') == std::string::npos;
        }

        bool mq_valid_topic_filter(const std::string& filter)
        {
            if (filter.empty() || filter.size() > 65535)
            {
                return false;
            }
            std::vector<std::string> parts = split_topic(filter);
            for (std::size_t i = 0; i < parts.size(); ++i)
            {
                if (parts[i].find('#') != std::string::npos)
                {
                    if (parts[i] != "#" || i + 1 != parts.size())
                    {
                        return false;
                    }
                }
                if (parts[i].find('+') != std::string::npos && parts[i] != "+")
                {
                    return false;
                }
            }
            return true;
        }

        bool mq_topic_matches(const std::string& filter, const std::string& topic)
        {
            std::vector<std::string> filter_parts = split_topic(filter);
            std::vector<std::string> topic_parts = split_topic(topic);
            std::size_t index = 0;
            for (; index < filter_parts.size(); ++index)
            {
                if (filter_parts[index] == "#")
                {
                    return true;
                }
                if (index >= topic_parts.size())
                {
                    return false;
                }
                if (filter_parts[index] != "+" && filter_parts[index] != topic_parts[index])
                {
                    return false;
                }
            }
            return index == topic_parts.size();
        }

        std::string mqtt_connack_message(int code)
        {
            switch (code)
            {
                case 1:
                    return "unacceptable protocol version";
                case 2:
                    return "identifier rejected";
                case 3:
                    return "server unavailable";
                case 4:
                    return "bad user name or password";
                case 5:
                    return "not authorized";
                case 0x80:
                    return "unspecified error";
                case 0x81:
                    return "malformed packet";
                case 0x82:
                    return "protocol error";
                case 0x83:
                    return "implementation specific error";
                case 0x84:
                    return "unsupported protocol version";
                case 0x85:
                    return "client identifier not valid";
                case 0x86:
                    return "bad user name or password";
                case 0x87:
                    return "not authorized";
                case 0x88:
                    return "server unavailable";
                case 0x89:
                    return "server busy";
                case 0x8a:
                    return "banned";
                default:
                    return "connection refused";
            }
        }

        struct MqSubscription
        {
            std::uint64_t id = 0;
            std::string filter;
            int qos = 0;
            int on_message_ref = LUA_NOREF;
            int self_ref = LUA_NOREF;
            bool active = true;
            std::weak_ptr<MqClientState> client;
        };

        struct MqOutgoing
        {
            int on_ack_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int qos = 0;
            bool await_pubcomp = false;
        };

        struct MqIoSubscription
        {
            std::uint64_t sub_id = 0;
            std::string filter;
            int qos = 0;
        };

        struct MqPendingCompletion
        {
            MqOutgoing outgoing;
            bool success = false;
            int reason_code = -1;
            std::string code;
            std::string message;
        };

        struct MqClientState : AuxHandle, std::enable_shared_from_this<MqClientState>
        {
            explicit MqClientState(asio::io_context& io)
                : tcp_socket(io)
                , keepalive_timer(io)
                , connect_timer(io)
                , reconnect_timer(io)
            {
            }

            std::string host;
            int port = 0;
            bool tls = false;
            std::string server_name;
            bool verify_tls = true;
            std::string client_id;
            std::string username;
            bool has_username = false;
            std::string password;
            bool has_password = false;
            std::size_t max_packet_bytes = k_mq_default_max_packet_bytes;
            bool clean_session = true;
            std::uint16_t keep_alive_s = 60;
            bool has_will = false;
            std::string will_topic;
            std::string will_payload;
            int will_qos = 0;
            bool will_retain = false;
            long connect_timeout_ms = k_mq_default_connect_timeout_ms;
            int protocol_version = 4;
            bool reconnect_enabled = true;
            long reconnect_delay_ms = k_mq_default_reconnect_delay_ms;
            long max_reconnect_attempts = 0;
            long reconnect_jitter_ms = 0;
            long reconnect_attempts = 0;
            bool reconnecting = false;
            bool ever_connected = false;
            bool session_present = false;

            int on_connect_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            std::vector<std::shared_ptr<MqSubscription>> subscriptions;

            std::atomic<bool> connected{ false };
            std::atomic<bool> io_closed{ false };
            std::atomic<bool> terminating{ false };
            std::atomic<std::uint64_t> connect_generation{ 0 };
            std::atomic<int> link_status{ 0 };

            std::mutex pending_mutex;
            std::uint16_t next_packet_id = 1;
            std::uint64_t next_completion_id = 1;
            std::unordered_map<std::uint16_t, MqOutgoing> pending_acks;
            std::unordered_map<std::uint64_t, MqPendingCompletion> pending_completions;
            std::unordered_map<std::uint16_t, std::uint64_t> pending_subacks;
            std::unordered_map<std::uint16_t, std::uint64_t> pending_unsubacks;
            std::unordered_set<std::uint16_t> inbound_qos2;

            std::mutex subs_mutex;
            std::vector<MqIoSubscription> io_subscriptions;

            asio::ip::tcp::socket tcp_socket;
            asio::steady_timer keepalive_timer;
            asio::steady_timer connect_timer;
            asio::steady_timer reconnect_timer;
            std::array<char, k_mq_read_buffer> read_buffer{};
            std::string incoming;
            std::deque<std::shared_ptr<std::string>> write_queue;
            bool writing = false;
            bool awaiting_pingresp = false;
            bool close_after_flush = false;
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream;
#endif

            void start_connect();
            void after_tcp_connect();
            void begin_mqtt();
            void start_read();
            void do_read();
            void process_incoming();
            bool handle_packet(std::uint8_t header, const std::string& body);
            void queue_packet(std::shared_ptr<std::string> packet);
            void do_write();
            void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            void async_write_all(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            void close_socket();
            void shutdown_on_io();
            void schedule_keepalive();
            void terminate(const char* code, const std::string& message, bool notify_disconnect, bool retryable = true, int reason_code = -1);
            std::uint16_t allocate_packet_id_locked();
            std::uint16_t allocate_packet_id();
            void post_error(const char* code, const std::string& message, int mqtt_code, bool has_mqtt_code, int reason_code = -1);
            void post_disconnect(const char* code, const std::string& message, int reason_code);
            void post_connect();
            void post_reconnect();
            bool schedule_reconnect(const char* code);
            void start_reconnect();
            void resubscribe_all_on_io();
            void settle_publish(std::uint16_t packet_id, bool success, int reason_code, const char* code, const std::string& message);
            void fail_pending_publishes(const std::string& message);
            void deliver_publish(const std::string& topic, const std::string& payload, int qos, bool retain, bool dup);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
            ~MqClientState() override;
        };

        void invoke_mq_self(lua_State* L, const std::shared_ptr<MqClientState>& state, int ref, const std::function<int(lua_State*)>& push_args)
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
            if (lua_pcall(L, nargs, 0, 0) != 0)
            {
                const char* message = lua_tolstring(L, -1, nullptr);
                report_callback_error(L, "callback", message);
                lua_pop(L, 1);
            }
            lua_settop(L, top);
        }

        template<typename T> void push_state_userdata(lua_State* L, const std::shared_ptr<T>& state, const char* metatable)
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

        void push_subscription_userdata(lua_State* L, const std::shared_ptr<MqSubscription>& sub)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(MqSubscriptionBox), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(MqSubscriptionBox));
#endif
            new (memory) MqSubscriptionBox{ sub };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.mq.subscription");
            lua_setmetatable(L, -2);
            sub->self_ref = register_self_reference(L, -1, true);
        }

        template<typename T> int state_gc(lua_State* L)
        {
            StateBox<T>* box = static_cast<StateBox<T>*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<T> state = box->state;
                if (state && !state->closed.exchange(true))
                {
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

        std::uint16_t MqClientState::allocate_packet_id_locked()
        {
            for (int tries = 0; tries < 65535; ++tries)
            {
                std::uint16_t id = next_packet_id++;
                if (next_packet_id == 0)
                {
                    next_packet_id = 1;
                }
                if (id == 0)
                {
                    continue;
                }
                if (pending_acks.count(id) != 0 || pending_subacks.count(id) != 0 || pending_unsubacks.count(id) != 0)
                {
                    continue;
                }
                return id;
            }
            return 0;
        }

        std::uint16_t MqClientState::allocate_packet_id()
        {
            std::lock_guard<std::mutex> lock(pending_mutex);
            return allocate_packet_id_locked();
        }

        void MqClientState::async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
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

        void MqClientState::async_write_all(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler)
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

        void MqClientState::close_socket()
        {
            connect_generation.fetch_add(1, std::memory_order_relaxed);
            keepalive_timer.cancel();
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

        bool MqClientState::dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            std::shared_ptr<MqClientState> client = std::static_pointer_cast<MqClientState>(self);
            if (auto* event = std::get_if<MqErrorEvent>(&payload))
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
                push_mq_error_table(L, event->code, event->message, client->id, event->mqtt_code, event->has_mqtt_code, event->reason_code);
                if (lua_pcall(L, 2, 0, 0) != 0)
                {
                    const char* text = lua_tolstring(L, -1, nullptr);
                    report_callback_error(L, "mq error callback", text);
                    lua_pop(L, 1);
                }
                lua_settop(L, top);
                return true;
            }
            if (std::holds_alternative<MqConnectEvent>(payload))
            {
                invoke_mq_self(L, client, client->on_connect_ref, nullptr);
                return true;
            }
            if (std::holds_alternative<MqReconnectEvent>(payload))
            {
                invoke_mq_self(L, client, client->on_reconnect_ref, nullptr);
                return true;
            }
            if (auto* event = std::get_if<MqDisconnectEvent>(&payload))
            {
                invoke_mq_self(L, client, client->on_disconnect_ref, [&](lua_State* L) {
                    push_mq_error_table(L, event->code, event->message, client->id, 0, false, event->reason_code);
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<MqPublishCompletionEvent>(&payload))
            {
                MqPendingCompletion completion;
                bool found = false;
                {
                    std::lock_guard<std::mutex> lock(client->pending_mutex);
                    auto it = client->pending_completions.find(event->completion_id);
                    if (it != client->pending_completions.end())
                    {
                        completion = std::move(it->second);
                        client->pending_completions.erase(it);
                        found = true;
                    }
                }
                if (!found)
                {
                    return true;
                }
                if (!client->closed.load())
                {
                    if (completion.success)
                    {
                        if (completion.outgoing.on_ack_ref != LUA_NOREF && completion.outgoing.on_ack_ref != LUA_REFNIL)
                        {
                            invoke_mq_self(L, client, completion.outgoing.on_ack_ref, nullptr);
                        }
                    }
                    else if (completion.outgoing.on_error_ref != LUA_NOREF && completion.outgoing.on_error_ref != LUA_REFNIL)
                    {
                        invoke_mq_self(L, client, completion.outgoing.on_error_ref, [&](lua_State* L) {
                            push_mq_error_table(L, completion.code, completion.message, client->id, 0, false, completion.reason_code);
                            return 1;
                        });
                    }
                }
                int ack_ref = completion.outgoing.on_ack_ref;
                int error_ref = completion.outgoing.on_error_ref;
                unref_ref(L, ack_ref);
                unref_ref(L, error_ref);
                return true;
            }
            if (auto* event = std::get_if<MqMessageEvent>(&payload))
            {
                std::vector<std::shared_ptr<MqSubscription>> snapshot = client->subscriptions;
                for (auto& sub : snapshot)
                {
                    if (!sub || !sub->active || sub->self_ref == LUA_NOREF)
                    {
                        continue;
                    }
                    if (sub->on_message_ref == LUA_NOREF || sub->on_message_ref == LUA_REFNIL)
                    {
                        continue;
                    }
                    if (!mq_topic_matches(sub->filter, event->topic))
                    {
                        continue;
                    }
                    int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, sub->on_message_ref);
                    if (!push_self_reference(L, sub->self_ref))
                    {
                        lua_settop(L, top);
                        return true;
                    }
                    push_string(L, event->topic);
                    push_string(L, event->payload);
                    lua_createtable(L, 0, 3);
                    lua_pushinteger(L, static_cast<lua_Integer>(event->qos));
                    lua_setfield(L, -2, "qos");
                    lua_pushboolean(L, event->retain ? 1 : 0);
                    lua_setfield(L, -2, "retain");
                    lua_pushboolean(L, event->dup ? 1 : 0);
                    lua_setfield(L, -2, "dup");
                    if (lua_pcall(L, 4, 0, 0) != 0)
                    {
                        const char* message = lua_tolstring(L, -1, nullptr);
                        report_callback_error(L, "mq on_message", message);
                        lua_pop(L, 1);
                    }
                    lua_settop(L, top);
                }
                return true;
            }
            return false;
        }

        void MqClientState::post_error(const char* code, const std::string& message, int mqtt_code, bool has_mqtt_code, int reason_code)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            MqErrorEvent event;
            event.target = make_event_target(*this);
            event.code = code != nullptr ? code : "mqtt_error";
            event.message = message;
            event.mqtt_code = mqtt_code;
            event.has_mqtt_code = has_mqtt_code;
            event.reason_code = reason_code;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void MqClientState::post_connect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            MqConnectEvent event;
            event.target = make_event_target(*this);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void MqClientState::post_reconnect()
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            MqReconnectEvent event;
            event.target = make_event_target(*this);
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void MqClientState::post_disconnect(const char* code, const std::string& message, int reason_code)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            MqDisconnectEvent event;
            event.target = make_event_target(*this);
            event.code = code != nullptr ? code : "connection_closed";
            event.message = message;
            event.reason_code = reason_code;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void MqClientState::settle_publish(std::uint16_t packet_id, bool success, int reason_code, const char* code, const std::string& message)
        {
            std::uint64_t completion_id = 0;
            {
                std::lock_guard<std::mutex> lock(pending_mutex);
                auto it = pending_acks.find(packet_id);
                if (it == pending_acks.end())
                {
                    return;
                }
                MqPendingCompletion completion;
                completion.outgoing = it->second;
                completion.success = success;
                completion.reason_code = reason_code;
                completion.code = code != nullptr ? code : "mqtt_error";
                completion.message = message;
                pending_acks.erase(it);
                completion_id = next_completion_id++;
                pending_completions.emplace(completion_id, std::move(completion));
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            MqPublishCompletionEvent event;
            event.target = make_event_target(*this);
            event.completion_id = completion_id;
            rt->post_completion_event(make_stabilized_event(std::move(event)));
        }

        void MqClientState::fail_pending_publishes(const std::string& message)
        {
            std::vector<std::uint64_t> completion_ids;
            {
                std::lock_guard<std::mutex> lock(pending_mutex);
                completion_ids.reserve(pending_acks.size());
                std::string text = message.empty() ? "connection closed" : message;
                for (auto& entry : pending_acks)
                {
                    MqPendingCompletion completion;
                    completion.outgoing = entry.second;
                    completion.success = false;
                    completion.reason_code = -1;
                    completion.code = "connection_closed";
                    completion.message = text;
                    std::uint64_t id = next_completion_id++;
                    pending_completions.emplace(id, std::move(completion));
                    completion_ids.push_back(id);
                }
                pending_acks.clear();
            }
            if (completion_ids.empty())
            {
                return;
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            for (std::uint64_t completion_id : completion_ids)
            {
                MqPublishCompletionEvent event;
                event.target = make_event_target(*this);
                event.completion_id = completion_id;
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            }
        }

        void MqClientState::terminate(const char* code, const std::string& message, bool notify_disconnect, bool retryable, int reason_code)
        {
            bool expected = false;
            if (!terminating.compare_exchange_strong(expected, true))
            {
                return;
            }
            bool was_connected = connected.exchange(false);
            if (was_connected)
            {
                ever_connected = true;
            }
            io_closed.store(true);
            close_socket();
            fail_pending_publishes(message);
            if (closed.load())
            {
                link_status.store(2);
                return;
            }
            if (code != nullptr)
            {
                post_error(code, message, 0, false, reason_code);
            }
            if (notify_disconnect && was_connected)
            {
                post_disconnect(code != nullptr ? code : "connection_closed", message, reason_code);
            }
            if (!retryable || !schedule_reconnect(code))
            {
                link_status.store(2);
            }
            else
            {
                link_status.store(0);
            }
        }

        bool MqClientState::schedule_reconnect(const char* code)
        {
            if (!reconnect_enabled || closed.load() || !ever_connected)
            {
                return false;
            }
            if (code != nullptr)
            {
                const std::string name(code);
                if (name == "tls_unavailable" || name == "tls_config" || name == "tls_error" || name == "protocol_error" || name == "internal"
                    || name == "mqtt_refused")
                {
                    return false;
                }
            }
            if (max_reconnect_attempts > 0 && reconnect_attempts >= max_reconnect_attempts)
            {
                post_error("reconnect_exhausted", "reconnect attempts exhausted", 0, false);
                return false;
            }
            long base = reconnect_delay_ms > 0 ? reconnect_delay_ms : 1;
            long shift = reconnect_attempts > 20 ? 20 : reconnect_attempts;
            long long delay = static_cast<long long>(base) << shift;
            if (delay > k_mq_max_reconnect_delay_ms)
            {
                delay = k_mq_max_reconnect_delay_ms;
            }
            if (reconnect_jitter_ms > 0)
            {
                std::random_device random;
                std::uniform_int_distribution<long> distribution(0, reconnect_jitter_ms);
                delay += distribution(random);
            }
            ++reconnect_attempts;
            reconnecting = true;
            link_status.store(0);
            auto self = shared_from_this();
            reconnect_timer.expires_after(std::chrono::milliseconds(delay));
            reconnect_timer.async_wait([self](const asio::error_code& ec) {
                if (ec || self->closed.load())
                {
                    return;
                }
                self->start_reconnect();
            });
            return true;
        }

        void MqClientState::start_reconnect()
        {
            if (closed.load())
            {
                link_status.store(2);
                return;
            }
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt)
            {
                link_status.store(2);
                return;
            }
            terminating.store(false);
            io_closed.store(false);
            connected.store(false);
            close_after_flush = false;
            awaiting_pingresp = false;
            connect_timer.cancel();
            keepalive_timer.cancel();
            write_queue.clear();
            writing = false;
            incoming.clear();
            {
                std::lock_guard<std::mutex> lock(pending_mutex);
                pending_subacks.clear();
                pending_unsubacks.clear();
                if (clean_session)
                {
                    inbound_qos2.clear();
                }
            }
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
            tcp_socket = asio::ip::tcp::socket(rt->io);
            start_connect();
        }

        void MqClientState::resubscribe_all_on_io()
        {
            std::vector<MqIoSubscription> snapshot;
            {
                std::lock_guard<std::mutex> lock(subs_mutex);
                snapshot = io_subscriptions;
            }
            for (const MqIoSubscription& entry : snapshot)
            {
                std::uint16_t packet_id = allocate_packet_id();
                if (packet_id == 0)
                {
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(pending_mutex);
                    pending_subacks[packet_id] = entry.sub_id;
                }
                std::string body;
                append_u16(body, packet_id);
                if (protocol_version == 5)
                {
                    append_varint(body, 0);
                }
                append_mq_string(body, entry.filter);
                body.push_back(static_cast<char>(entry.qos));
                queue_packet(std::make_shared<std::string>(build_packet(0x82, body)));
            }
        }

        void MqClientState::queue_packet(std::shared_ptr<std::string> packet)
        {
            if (io_closed.load() || !packet || packet->empty())
            {
                return;
            }
            bool idle = !writing;
            writing = true;
            write_queue.push_back(std::move(packet));
            if (idle)
            {
                do_write();
            }
        }

        void MqClientState::do_write()
        {
            if (write_queue.empty())
            {
                writing = false;
                if (close_after_flush)
                {
                    io_closed.store(true);
                    close_socket();
                }
                return;
            }
            auto self = shared_from_this();
            auto buffer = write_queue.front();
            async_write_all(asio::buffer(*buffer), [self, buffer](const asio::error_code& ec, std::size_t) {
                if (ec)
                {
                    if (ec == asio::error::operation_aborted)
                    {
                        return;
                    }
                    self->terminate("io_error", ec.message(), self->connected.load());
                    return;
                }
                if (!self->write_queue.empty())
                {
                    self->write_queue.pop_front();
                }
                if (self->write_queue.empty())
                {
                    self->writing = false;
                    if (self->close_after_flush)
                    {
                        self->io_closed.store(true);
                        self->close_socket();
                    }
                    return;
                }
                self->do_write();
            });
        }

        void MqClientState::shutdown_on_io()
        {
            close_after_flush = true;
            if (connected.load() && !io_closed.load())
            {
                std::string body;
                if (protocol_version == 5)
                {
                    body.push_back(static_cast<char>(0x00));
                    append_varint(body, 0);
                }
                queue_packet(std::make_shared<std::string>(build_packet(0xE0, body)));
            }
            else
            {
                io_closed.store(true);
                connected.store(false);
                link_status.store(2);
                close_socket();
                fail_pending_publishes("client closed");
            }
        }

        void MqClientState::start_read()
        {
            do_read();
        }

        void MqClientState::do_read()
        {
            if (io_closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            async_read_some(asio::buffer(read_buffer), [self](const asio::error_code& ec, std::size_t n) {
                if (ec)
                {
                    if (ec == asio::error::operation_aborted || self->io_closed.load())
                    {
                        return;
                    }
                    bool was_connected = self->connected.load();
                    self->terminate(was_connected ? "connection_closed" : "connect_error", ec.message(), was_connected);
                    return;
                }
                if (n > 0)
                {
                    self->incoming.append(self->read_buffer.data(), n);
                    self->process_incoming();
                }
                if (!self->io_closed.load())
                {
                    self->do_read();
                }
            });
        }

        bool MqClientState::handle_packet(std::uint8_t header, const std::string& body)
        {
            std::uint8_t type = static_cast<std::uint8_t>(header >> 4);
            std::uint8_t flags = static_cast<std::uint8_t>(header & 0x0f);
            switch (type)
            {
                case 2:
                {
                    if (body.size() < 2)
                    {
                        terminate("protocol_error", "malformed CONNACK", connected.load());
                        return false;
                    }
                    bool session = (static_cast<std::uint8_t>(body[0]) & 0x01) != 0;
                    std::uint8_t return_code = static_cast<std::uint8_t>(body[1]);
                    if (protocol_version == 5)
                    {
                        std::size_t props_pos = 2;
                        if (props_pos < body.size() && !skip_mq_properties(body, props_pos))
                        {
                            terminate("protocol_error", "malformed CONNACK properties", connected.load());
                            return false;
                        }
                    }
                    if (return_code != 0)
                    {
                        std::string message = mqtt_connack_message(static_cast<int>(return_code));
                        post_error("mqtt_refused", message, static_cast<int>(return_code), true, static_cast<int>(return_code));
                        terminate(nullptr, std::string(), false, false);
                        return false;
                    }
                    connect_timer.cancel();
                    bool was_reconnect = reconnecting && ever_connected;
                    if (connected.exchange(true))
                    {
                        return true;
                    }
                    session_present = session;
                    reconnect_attempts = 0;
                    reconnecting = false;
                    terminating.store(false);
                    link_status.store(1);
                    if (was_reconnect)
                    {
                        if (!session_present)
                        {
                            resubscribe_all_on_io();
                        }
                        post_reconnect();
                    }
                    else
                    {
                        ever_connected = true;
                        post_connect();
                    }
                    schedule_keepalive();
                    return true;
                }
                case 3:
                {
                    if (!connected.load())
                    {
                        terminate("protocol_error", "PUBLISH before CONNACK", false);
                        return false;
                    }
                    bool dup = (flags & 0x08) != 0;
                    int qos = (flags >> 1) & 0x03;
                    bool retain = (flags & 0x01) != 0;
                    if (qos > 2)
                    {
                        terminate("protocol_error", "unsupported qos", true);
                        return false;
                    }
                    std::size_t pos = 0;
                    std::string topic;
                    if (!read_mq_string(body, pos, topic))
                    {
                        terminate("protocol_error", "malformed PUBLISH", true);
                        return false;
                    }
                    std::uint16_t packet_id = 0;
                    if (qos > 0 && !read_u16_at(body, pos, packet_id))
                    {
                        terminate("protocol_error", "malformed PUBLISH", true);
                        return false;
                    }
                    if (protocol_version == 5 && !skip_mq_properties(body, pos))
                    {
                        terminate("protocol_error", "malformed PUBLISH properties", true);
                        return false;
                    }
                    std::string payload = body.substr(pos);
                    if (qos == 1)
                    {
                        std::string ack_body;
                        append_u16(ack_body, packet_id);
                        if (protocol_version == 5)
                        {
                            ack_body.push_back(static_cast<char>(0x00));
                            append_varint(ack_body, 0);
                        }
                        queue_packet(std::make_shared<std::string>(build_packet(0x40, ack_body)));
                        deliver_publish(topic, payload, qos, retain, dup);
                    }
                    else if (qos == 2)
                    {
                        bool duplicate = false;
                        {
                            std::lock_guard<std::mutex> lock(pending_mutex);
                            duplicate = !inbound_qos2.insert(packet_id).second;
                        }
                        if (!duplicate)
                        {
                            deliver_publish(topic, payload, qos, retain, dup);
                        }
                        std::string rec_body;
                        append_u16(rec_body, packet_id);
                        if (protocol_version == 5)
                        {
                            rec_body.push_back(static_cast<char>(0x00));
                            append_varint(rec_body, 0);
                        }
                        queue_packet(std::make_shared<std::string>(build_packet(0x50, rec_body)));
                    }
                    else
                    {
                        deliver_publish(topic, payload, qos, retain, dup);
                    }
                    return true;
                }
                case 4:
                {
                    if (body.size() < 2)
                    {
                        return true;
                    }
                    std::size_t pos = 0;
                    std::uint16_t packet_id = 0;
                    if (!read_u16_at(body, pos, packet_id))
                    {
                        return true;
                    }
                    int reason = 0;
                    if (protocol_version == 5 && pos < body.size())
                    {
                        reason = static_cast<std::uint8_t>(body[pos++]);
                        if (!skip_mq_properties(body, pos))
                        {
                            terminate("protocol_error", "malformed PUBACK", connected.load());
                            return false;
                        }
                    }
                    if (reason >= 0x80)
                    {
                        settle_publish(packet_id, false, reason, "mqtt_error", "publish rejected");
                    }
                    else
                    {
                        settle_publish(packet_id, true, reason, nullptr, std::string());
                    }
                    return true;
                }
                case 5:
                {
                    if (body.size() < 2)
                    {
                        return true;
                    }
                    std::size_t pos = 0;
                    std::uint16_t packet_id = 0;
                    if (!read_u16_at(body, pos, packet_id))
                    {
                        return true;
                    }
                    int reason = 0;
                    if (protocol_version == 5 && pos < body.size())
                    {
                        reason = static_cast<std::uint8_t>(body[pos++]);
                        if (!skip_mq_properties(body, pos))
                        {
                            terminate("protocol_error", "malformed PUBREC", connected.load());
                            return false;
                        }
                    }
                    if (reason >= 0x80)
                    {
                        settle_publish(packet_id, false, reason, "mqtt_error", "publish not received");
                        return true;
                    }
                    bool found = false;
                    {
                        std::lock_guard<std::mutex> lock(pending_mutex);
                        auto it = pending_acks.find(packet_id);
                        if (it != pending_acks.end())
                        {
                            found = true;
                            it->second.await_pubcomp = true;
                        }
                    }
                    if (!found)
                    {
                        return true;
                    }
                    std::string rel_body;
                    append_u16(rel_body, packet_id);
                    if (protocol_version == 5)
                    {
                        rel_body.push_back(static_cast<char>(0x00));
                        append_varint(rel_body, 0);
                    }
                    queue_packet(std::make_shared<std::string>(build_packet(0x62, rel_body)));
                    return true;
                }
                case 6:
                {
                    if (body.size() < 2)
                    {
                        return true;
                    }
                    std::size_t pos = 0;
                    std::uint16_t packet_id = 0;
                    if (!read_u16_at(body, pos, packet_id))
                    {
                        return true;
                    }
                    if (protocol_version == 5 && pos < body.size())
                    {
                        ++pos;
                        if (!skip_mq_properties(body, pos))
                        {
                            terminate("protocol_error", "malformed PUBREL", connected.load());
                            return false;
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(pending_mutex);
                        inbound_qos2.erase(packet_id);
                    }
                    std::string comp_body;
                    append_u16(comp_body, packet_id);
                    if (protocol_version == 5)
                    {
                        comp_body.push_back(static_cast<char>(0x00));
                        append_varint(comp_body, 0);
                    }
                    queue_packet(std::make_shared<std::string>(build_packet(0x70, comp_body)));
                    return true;
                }
                case 7:
                {
                    if (body.size() < 2)
                    {
                        return true;
                    }
                    std::size_t pos = 0;
                    std::uint16_t packet_id = 0;
                    if (!read_u16_at(body, pos, packet_id))
                    {
                        return true;
                    }
                    int reason = 0;
                    if (protocol_version == 5 && pos < body.size())
                    {
                        reason = static_cast<std::uint8_t>(body[pos++]);
                        if (!skip_mq_properties(body, pos))
                        {
                            terminate("protocol_error", "malformed PUBCOMP", connected.load());
                            return false;
                        }
                    }
                    if (reason >= 0x80)
                    {
                        settle_publish(packet_id, false, reason, "mqtt_error", "publish not completed");
                    }
                    else
                    {
                        settle_publish(packet_id, true, reason, nullptr, std::string());
                    }
                    return true;
                }
                case 9:
                {
                    if (body.size() < 2)
                    {
                        return true;
                    }
                    std::size_t pos = 0;
                    std::uint16_t packet_id = 0;
                    if (!read_u16_at(body, pos, packet_id))
                    {
                        return true;
                    }
                    if (protocol_version == 5 && !skip_mq_properties(body, pos))
                    {
                        terminate("protocol_error", "malformed SUBACK", connected.load());
                        return false;
                    }
                    bool refused = false;
                    for (std::size_t index = pos; index < body.size(); ++index)
                    {
                        if (static_cast<std::uint8_t>(body[index]) >= 0x80)
                        {
                            refused = true;
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(pending_mutex);
                        pending_subacks.erase(packet_id);
                    }
                    if (refused)
                    {
                        post_error("mqtt_error", "subscription refused", 0, false);
                    }
                    return true;
                }
                case 11:
                {
                    if (body.size() >= 2)
                    {
                        std::size_t pos = 0;
                        std::uint16_t packet_id = 0;
                        if (read_u16_at(body, pos, packet_id))
                        {
                            if (protocol_version == 5 && pos < body.size() && !skip_mq_properties(body, pos))
                            {
                                terminate("protocol_error", "malformed UNSUBACK", connected.load());
                                return false;
                            }
                            std::lock_guard<std::mutex> lock(pending_mutex);
                            pending_unsubacks.erase(packet_id);
                        }
                    }
                    return true;
                }
                case 12:
                {
                    queue_packet(std::make_shared<std::string>(build_packet(0xD0, std::string())));
                    return true;
                }
                case 13:
                {
                    awaiting_pingresp = false;
                    return true;
                }
                case 14:
                {
                    int reason = 0;
                    if (protocol_version == 5 && !body.empty())
                    {
                        reason = static_cast<std::uint8_t>(body[0]);
                        std::size_t pos = 1;
                        if (pos < body.size() && !skip_mq_properties(body, pos))
                        {
                            reason = 0;
                        }
                    }
                    terminate("connection_closed", "broker disconnected", true, true, reason);
                    return false;
                }
                default:
                    return true;
            }
        }

        void MqClientState::process_incoming()
        {
            std::size_t offset = 0;
            const std::size_t size = incoming.size();
            while (offset < size)
            {
                if (size - offset < 2)
                {
                    break;
                }
                std::uint8_t first = static_cast<std::uint8_t>(incoming[offset]);
                std::size_t pos = offset + 1;
                std::uint32_t remaining = 0;
                std::uint32_t multiplier = 1;
                int bytes_read = 0;
                bool complete = false;
                while (true)
                {
                    if (pos >= size)
                    {
                        break;
                    }
                    std::uint8_t digit = static_cast<std::uint8_t>(incoming[pos++]);
                    remaining += static_cast<std::uint32_t>(digit & 0x7f) * multiplier;
                    ++bytes_read;
                    if ((digit & 0x80) == 0)
                    {
                        complete = true;
                        break;
                    }
                    multiplier *= 128;
                    if (bytes_read >= 4)
                    {
                        terminate("protocol_error", "malformed remaining length", connected.load());
                        return;
                    }
                }
                if (!complete)
                {
                    break;
                }
                if (remaining > k_mq_max_remaining || remaining > max_packet_bytes)
                {
                    terminate("protocol_error", "packet too large", connected.load());
                    return;
                }
                if (size - pos < remaining)
                {
                    break;
                }
                std::string body = incoming.substr(pos, remaining);
                offset = pos + remaining;
                if (!handle_packet(first, body))
                {
                    return;
                }
            }
            if (offset > 0)
            {
                incoming.erase(0, offset);
            }
        }

        void MqClientState::deliver_publish(const std::string& topic, const std::string& payload, int qos, bool retain, bool dup)
        {
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            MqMessageEvent event;
            event.target = make_event_target(*this);
            event.topic = topic;
            event.payload = payload;
            event.qos = qos;
            event.retain = retain;
            event.dup = dup;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void MqClientState::schedule_keepalive()
        {
            if (keep_alive_s == 0 || io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            keepalive_timer.expires_after(std::chrono::seconds(keep_alive_s));
            keepalive_timer.async_wait([self](const asio::error_code& ec) {
                if (ec || self->io_closed.load() || self->closed.load() || !self->connected.load())
                {
                    return;
                }
                if (self->awaiting_pingresp)
                {
                    self->terminate("timeout", "PINGRESP not received", true);
                    return;
                }
                self->awaiting_pingresp = true;
                self->queue_packet(std::make_shared<std::string>(build_packet(0xC0, std::string())));
                self->schedule_keepalive();
            });
        }

        void MqClientState::after_tcp_connect()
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
                    tls_stream = std::move(stream);
                    auto self = shared_from_this();
                    tls_stream->async_handshake(asio::ssl::stream_base::client, [self](const asio::error_code& ec) {
                        if (ec)
                        {
                            self->terminate("tls_error", ec.message(), false);
                            return;
                        }
                        self->begin_mqtt();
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
                terminate("tls_unavailable", "mqtts requires a build with TLS support", false);
                return;
            }
#endif
            begin_mqtt();
        }

        void MqClientState::begin_mqtt()
        {
            if (io_closed.load())
            {
                return;
            }
            std::string body;
            append_mq_string(body, "MQTT");
            body.push_back(static_cast<char>(protocol_version == 5 ? 0x05 : 0x04));
            std::uint8_t flags = 0;
            if (clean_session)
            {
                flags = static_cast<std::uint8_t>(flags | 0x02);
            }
            if (has_will)
            {
                flags = static_cast<std::uint8_t>(flags | 0x04);
                flags = static_cast<std::uint8_t>(flags | ((will_qos & 0x03) << 3));
                if (will_retain)
                {
                    flags = static_cast<std::uint8_t>(flags | 0x20);
                }
            }
            if (has_password)
            {
                flags = static_cast<std::uint8_t>(flags | 0x40);
            }
            if (has_username)
            {
                flags = static_cast<std::uint8_t>(flags | 0x80);
            }
            body.push_back(static_cast<char>(flags));
            append_u16(body, keep_alive_s);
            if (protocol_version == 5)
            {
                append_varint(body, 0);
            }
            append_mq_string(body, client_id);
            if (has_will)
            {
                if (protocol_version == 5)
                {
                    append_varint(body, 0);
                }
                append_mq_string(body, will_topic);
                append_mq_string(body, will_payload);
            }
            if (has_username)
            {
                append_mq_string(body, username);
            }
            if (has_password)
            {
                append_mq_string(body, password);
            }
            queue_packet(std::make_shared<std::string>(build_packet(0x10, body)));
            start_read();
        }

        void MqClientState::start_connect()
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
                    self->terminate("timeout", "CONNACK timeout", false);
                });
            }
            auto resolver = std::make_shared<asio::ip::tcp::resolver>(rt->io);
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
                            self->after_tcp_connect();
                        });
                });
        }

        void MqClientState::stop_transport()
        {
            auto self = shared_from_this();
            std::shared_ptr<Runtime> rt = runtime.lock();
            if (rt)
            {
                if (rt->io.stopped())
                {
                    io_closed.store(true);
                    connected.store(false);
                    link_status.store(2);
                    close_socket();
                    fail_pending_publishes("client closed");
                    return;
                }
                asio::post(rt->io, [self]() { self->shutdown_on_io(); });
                return;
            }
            io_closed.store(true);
            close_socket();
        }

        void MqClientState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_connect_ref);
            unref_ref(L, on_disconnect_ref);
            unref_ref(L, on_error_ref);
            unref_ref(L, on_reconnect_ref);
            for (auto& sub : subscriptions)
            {
                if (sub)
                {
                    sub->active = false;
                    unref_ref(L, sub->on_message_ref);
                    unref_self_reference(L, sub->self_ref);
                }
            }
            subscriptions.clear();
            {
                std::lock_guard<std::mutex> lock(subs_mutex);
                io_subscriptions.clear();
            }
            std::vector<MqOutgoing> pending;
            {
                std::lock_guard<std::mutex> lock(pending_mutex);
                for (auto& entry : pending_acks)
                {
                    pending.push_back(entry.second);
                }
                for (auto& entry : pending_completions)
                {
                    pending.push_back(entry.second.outgoing);
                }
                pending_acks.clear();
                pending_completions.clear();
                pending_subacks.clear();
                pending_unsubacks.clear();
                inbound_qos2.clear();
            }
            for (const MqOutgoing& outgoing : pending)
            {
                int ack_ref = outgoing.on_ack_ref;
                int error_ref = outgoing.on_error_ref;
                unref_ref(L, ack_ref);
                unref_ref(L, error_ref);
            }
        }

        MqClientState::~MqClientState()
        {
            io_closed.store(true);
            close_socket();
        }

        std::shared_ptr<MqSubscription> test_subscription(lua_State* L, int index)
        {
            if (lua_type(L, index) != LUA_TUSERDATA)
            {
                return nullptr;
            }
            if (!lua_getmetatable(L, index))
            {
                return nullptr;
            }
            luaL_getmetatable(L, "selenite.mq.subscription");
            bool equal = lua_rawequal(L, -1, -2) != 0;
            lua_pop(L, 2);
            if (!equal)
            {
                return nullptr;
            }
            MqSubscriptionBox* box = static_cast<MqSubscriptionBox*>(lua_touserdata(L, index));
            return box != nullptr ? box->sub : nullptr;
        }

        bool remove_subscription(lua_State* L, const std::shared_ptr<MqClientState>& state, const std::shared_ptr<MqSubscription>& sub)
        {
            if (!sub)
            {
                return false;
            }
            sub->active = false;
            auto& list = state->subscriptions;
            list.erase(std::remove(list.begin(), list.end(), sub), list.end());
            {
                std::lock_guard<std::mutex> lock(state->subs_mutex);
                auto& mirror = state->io_subscriptions;
                mirror.erase(
                    std::remove_if(mirror.begin(), mirror.end(), [&sub](const MqIoSubscription& entry) { return entry.sub_id == sub->id; }),
                    mirror.end());
            }

            bool queued = false;
            std::uint16_t packet_id = state->allocate_packet_id();
            if (packet_id != 0)
            {
                {
                    std::lock_guard<std::mutex> lock(state->pending_mutex);
                    state->pending_unsubacks[packet_id] = sub->id;
                }
                std::string body;
                append_u16(body, packet_id);
                if (state->protocol_version == 5)
                {
                    append_varint(body, 0);
                }
                append_mq_string(body, sub->filter);
                std::string packet = build_packet(0xA2, body);
                std::shared_ptr<Runtime> rt = state->runtime.lock();
                if (rt)
                {
                    auto self = state;
                    asio::post(rt->io, [self, packet = std::move(packet)]() mutable {
                        self->queue_packet(std::make_shared<std::string>(std::move(packet)));
                    });
                    queued = true;
                }
            }
            unref_ref(L, sub->on_message_ref);
            unref_self_reference(L, sub->self_ref);
            return queued;
        }

        int mq_client_publish(lua_State* L)
        {
            auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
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

            std::size_t topic_len = 0;
            const char* topic_value = luaL_checklstring(L, 2, &topic_len);
            std::string topic(topic_value, topic_len);
            if (!mq_valid_topic_name(topic))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);

            long qos = 0;
            bool retain = false;
            int ack_ref = LUA_NOREF;
            int error_ref = LUA_NOREF;
            if (lua_istable(L, 4))
            {
                qos = table_integer(L, 4, "qos", 0);
                retain = table_bool(L, 4, "retain", false);
                ack_ref = take_handler(L, 4, "on_ack");
                error_ref = take_handler(L, 4, "on_error");
            }
            if (qos < 0 || qos > 2)
            {
                unref_ref(L, ack_ref);
                unref_ref(L, error_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string body;
            append_mq_string(body, topic);
            std::uint16_t packet_id = 0;
            if (qos > 0)
            {
                packet_id = state->allocate_packet_id();
                if (packet_id == 0)
                {
                    unref_ref(L, ack_ref);
                    unref_ref(L, error_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                append_u16(body, packet_id);
                if (state->protocol_version == 5)
                {
                    append_varint(body, 0);
                }
            }
            else if (state->protocol_version == 5)
            {
                append_varint(body, 0);
            }
            body.append(payload_value, payload_len);
            if (body.size() > k_mq_max_remaining || body.size() > state->max_packet_bytes)
            {
                unref_ref(L, ack_ref);
                unref_ref(L, error_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::uint8_t first = static_cast<std::uint8_t>(0x30 | ((qos & 0x03) << 1) | (retain ? 0x01 : 0x00));
            std::string packet = build_packet(first, body);
            if (qos > 0)
            {
                MqOutgoing outgoing;
                outgoing.on_ack_ref = ack_ref;
                outgoing.on_error_ref = error_ref;
                outgoing.qos = static_cast<int>(qos);
                std::lock_guard<std::mutex> lock(state->pending_mutex);
                state->pending_acks[packet_id] = outgoing;
            }
            else
            {
                unref_ref(L, ack_ref);
                unref_ref(L, error_ref);
            }

            std::shared_ptr<Runtime> rt = state->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto self = state;
            asio::post(
                rt->io, [self, packet = std::move(packet)]() mutable { self->queue_packet(std::make_shared<std::string>(std::move(packet))); });
            lua_pushboolean(L, 1);
            return 1;
        }

        int mq_client_subscribe(lua_State* L)
        {
            auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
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

            std::size_t topic_len = 0;
            const char* topic_value = luaL_checklstring(L, 2, &topic_len);
            std::string filter(topic_value, topic_len);
            if (!mq_valid_topic_filter(filter))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            long qos = 0;
            int on_message_ref = LUA_NOREF;
            if (lua_istable(L, 3))
            {
                qos = table_integer(L, 3, "qos", 0);
                on_message_ref = take_handler(L, 3, "on_message");
            }
            if (qos < 0 || qos > 2)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::uint16_t packet_id = state->allocate_packet_id();
            if (packet_id == 0)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "queue_full");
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

            auto sub = std::make_shared<MqSubscription>();
            sub->id = rt->next_id.fetch_add(1);
            sub->filter.assign(topic_value, topic_len);
            sub->qos = static_cast<int>(qos);
            sub->on_message_ref = on_message_ref;
            sub->client = state;
            sub->active = true;
            state->subscriptions.push_back(sub);
            {
                std::lock_guard<std::mutex> lock(state->subs_mutex);
                MqIoSubscription mirror;
                mirror.sub_id = sub->id;
                mirror.filter = sub->filter;
                mirror.qos = sub->qos;
                state->io_subscriptions.push_back(std::move(mirror));
            }

            {
                std::lock_guard<std::mutex> lock(state->pending_mutex);
                state->pending_subacks[packet_id] = sub->id;
            }

            std::string body;
            append_u16(body, packet_id);
            if (state->protocol_version == 5)
            {
                append_varint(body, 0);
            }
            append_mq_string(body, sub->filter);
            body.push_back(static_cast<char>(qos));
            std::string packet = build_packet(0x82, body);
            auto self = state;
            asio::post(
                rt->io, [self, packet = std::move(packet)]() mutable { self->queue_packet(std::make_shared<std::string>(std::move(packet))); });

            push_subscription_userdata(L, sub);
            return 1;
        }

        int mq_client_unsubscribe(lua_State* L)
        {
            auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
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

            auto sub = test_subscription(L, 2);
            if (sub)
            {
                lua_pushboolean(L, remove_subscription(L, state, sub) ? 1 : 0);
                return 1;
            }
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t topic_len = 0;
                const char* topic_value = luaL_checklstring(L, 2, &topic_len);
                std::string filter(topic_value, topic_len);
                if (!mq_valid_topic_filter(filter))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                for (auto& candidate : state->subscriptions)
                {
                    if (candidate && candidate->filter == filter)
                    {
                        lua_pushboolean(L, remove_subscription(L, state, candidate) ? 1 : 0);
                        return 1;
                    }
                }

                std::uint16_t packet_id = state->allocate_packet_id();
                if (packet_id == 0)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                {
                    std::lock_guard<std::mutex> lock(state->pending_mutex);
                    state->pending_unsubacks[packet_id] = 0;
                }
                std::string body;
                append_u16(body, packet_id);
                if (state->protocol_version == 5)
                {
                    append_varint(body, 0);
                }
                append_mq_string(body, filter);
                std::string packet = build_packet(0xA2, body);
                std::shared_ptr<Runtime> rt = state->runtime.lock();
                if (rt)
                {
                    auto self = state;
                    asio::post(rt->io, [self, packet = std::move(packet)]() mutable {
                        self->queue_packet(std::make_shared<std::string>(std::move(packet)));
                    });
                    lua_pushboolean(L, 1);
                }
                else
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "no runtime");
                    return 2;
                }
                return 1;
            }

            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        int mq_client_close(lua_State* L)
        {
            auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
            if (state->closed.exchange(true))
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            state->link_status.store(2);
            state->stop_transport();
            state->release_refs(L);
            if (auto rt = state->runtime.lock())
            {
                rt->remove_aux_handle(state->id, L);
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int mq_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "publish") == 0)
                {
                    fn = &mq_client_publish;
                }
                else if (std::strcmp(key, "subscribe") == 0)
                {
                    fn = &mq_client_subscribe;
                }
                else if (std::strcmp(key, "unsubscribe") == 0)
                {
                    fn = &mq_client_unsubscribe;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &mq_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
                        lua_pushinteger(L, static_cast<lua_Integer>(state->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_connected") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
                        lua_pushboolean(L, (!state->closed.load() && state->connected.load()) ? 1 : 0);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto state = static_cast<StateBox<MqClientState>*>(luaL_checkudata(L, 1, "selenite.mq.client"))->state;
                        int status = state->link_status.load();
                        if (state->closed.load() || status == 2)
                        {
                            lua_pushstring(L, "closed");
                        }
                        else if (status == 1 && state->connected.load())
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

        int mq_client_gc(lua_State* L)
        {
            return state_gc<MqClientState>(L);
        }

        int mq_subscription_set_on_message(lua_State* L)
        {
            MqSubscriptionBox* box = static_cast<MqSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.mq.subscription"));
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

        int mq_subscription_unsubscribe(lua_State* L)
        {
            MqSubscriptionBox* box = static_cast<MqSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.mq.subscription"));
            if (!box->sub || !box->sub->active)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            auto client = box->sub->client.lock();
            if (!client || client->closed.load() || !client->connected.load())
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            lua_pushboolean(L, remove_subscription(L, client, box->sub) ? 1 : 0);
            return 1;
        }

        int mq_subscription_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "on_message") == 0)
                {
                    fn = &mq_subscription_set_on_message;
                }
                else if (std::strcmp(key, "unsubscribe") == 0)
                {
                    fn = &mq_subscription_unsubscribe;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        MqSubscriptionBox* box = static_cast<MqSubscriptionBox*>(luaL_checkudata(L, 1, "selenite.mq.subscription"));
                        lua_pushinteger(L, box->sub ? static_cast<lua_Integer>(box->sub->id) : 0);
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

        int mq_subscription_gc(lua_State* L)
        {
            MqSubscriptionBox* box = static_cast<MqSubscriptionBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~MqSubscriptionBox();
            }
            return 0;
        }

#if SELENITE_ENABLE_TLS
        std::shared_ptr<asio::ssl::context> make_mq_client_context(const std::string& ca_pem, const std::string& cert_pem, const std::string& key_pem)
        {
            auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls_client);
            context->set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            if (cert_pem.empty() != key_pem.empty())
            {
                throw std::runtime_error("cert_pem and key_pem must be provided together");
            }
            if (!cert_pem.empty())
            {
                context->use_certificate_chain(asio::buffer(cert_pem.data(), cert_pem.size()));
                context->use_private_key(asio::buffer(key_pem.data(), key_pem.size()), asio::ssl::context::pem);
            }
            asio::error_code ec;
            if (!ca_pem.empty())
            {
                context->add_certificate_authority(asio::buffer(ca_pem.data(), ca_pem.size()), ec);
                if (ec)
                {
                    throw std::runtime_error("could not load ca_pem: " + ec.message());
                }
            }
            else
            {
                context->set_default_verify_paths(ec);
            }
            return context;
        }
#endif
    } // namespace

    void mq_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.mq.client") != 0)
        {
            lua_pushcclosure(L, &mq_client_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &mq_client_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.mq.subscription") != 0)
        {
            lua_pushcclosure(L, &mq_subscription_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &mq_subscription_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }

    int mq_connect(lua_State* L)
    {
        std::size_t url_len = 0;
        const char* url_value = luaL_checklstring(L, 1, &url_len);
        std::string url(url_value, url_len);

        MqUrlParts parts;
        if (!parse_mq_url(url, parts))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool tls = parts.scheme == "mqtts";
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

        auto state = std::make_shared<MqClientState>(rt->io);
        state->id = rt->next_id.fetch_add(1);
        state->runtime = rt;
        state->host = parts.host;
        state->port = parts.port;
        state->tls = tls;

        int options_index = lua_istable(L, 2) ? 2 : 0;
        std::string ca_pem;
        std::string cert_pem;
        std::string key_pem;
        if (options_index > 0)
        {
            table_string(L, options_index, "client_id", state->client_id);
            state->clean_session = table_bool(L, options_index, "clean_session", true);
            long keep_alive = table_integer(L, options_index, "keep_alive", -1);
            if (keep_alive < 0)
            {
                keep_alive = table_integer(L, options_index, "keepalive_s", k_mq_default_keep_alive_s);
            }
            if (keep_alive < 0)
            {
                keep_alive = 0;
            }
            if (keep_alive > 65535)
            {
                keep_alive = 65535;
            }
            state->keep_alive_s = static_cast<std::uint16_t>(keep_alive);
            state->has_username = table_string(L, options_index, "username", state->username);
            state->has_password = table_string(L, options_index, "password", state->password);
            state->verify_tls = table_bool(L, options_index, "verify_tls", true);
            table_string(L, options_index, "server_name", state->server_name);
            table_string(L, options_index, "ca_pem", ca_pem);
            table_string(L, options_index, "cert_pem", cert_pem);
            table_string(L, options_index, "key_pem", key_pem);
            long max_packet = table_integer(L, options_index, "max_packet_bytes", static_cast<long>(k_mq_default_max_packet_bytes));
            state->max_packet_bytes = max_packet > 0 ? static_cast<std::size_t>(max_packet) : k_mq_default_max_packet_bytes;
            state->connect_timeout_ms = table_integer(L, options_index, "connect_timeout_ms", k_mq_default_connect_timeout_ms);
            long protocol_version = table_integer(L, options_index, "protocol_version", 4);
            if (protocol_version != 4 && protocol_version != 5)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            state->protocol_version = static_cast<int>(protocol_version);
            state->reconnect_enabled = table_bool(L, options_index, "reconnect", true);
            long reconnect_delay = table_integer(L, options_index, "reconnect_delay_ms", k_mq_default_reconnect_delay_ms);
            state->reconnect_delay_ms = reconnect_delay > 0 ? reconnect_delay : 1;
            long max_reconnect = table_integer(L, options_index, "max_reconnect_attempts", 0);
            state->max_reconnect_attempts = max_reconnect > 0 ? max_reconnect : 0;
            long reconnect_jitter = table_integer(L, options_index, "reconnect_jitter_ms", 0);
            state->reconnect_jitter_ms = reconnect_jitter > 0 ? reconnect_jitter : 0;
        }
        else
        {
            state->keep_alive_s = static_cast<std::uint16_t>(k_mq_default_keep_alive_s);
        }

        if (state->has_password && !state->has_username)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (state->username.size() > 65535 || state->password.size() > 65535 || state->client_id.size() > 65535)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        bool invalid_will = false;
        if (options_index > 0)
        {
            lua_getfield(L, options_index, "will");
            if (lua_istable(L, -1))
            {
                int will_index = lua_gettop(L);
                std::string will_topic;
                if (!table_string(L, will_index, "topic", will_topic) || !mq_valid_topic_name(will_topic))
                {
                    invalid_will = true;
                }
                else
                {
                    state->has_will = true;
                    state->will_topic = will_topic;
                    std::string will_payload;
                    table_string(L, will_index, "payload", will_payload);
                    if (will_payload.size() > 65535)
                    {
                        invalid_will = true;
                    }
                    else
                    {
                        state->will_payload = will_payload;
                    }
                    long will_qos = table_integer(L, will_index, "qos", 0);
                    if (will_qos < 0 || will_qos > 1)
                    {
                        invalid_will = true;
                    }
                    else
                    {
                        state->will_qos = static_cast<int>(will_qos);
                    }
                    state->will_retain = table_bool(L, will_index, "retain", false);
                }
            }
            lua_pop(L, 1);
        }
        if (invalid_will)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        if (state->client_id.empty())
        {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "luacomm%08llx", static_cast<unsigned long long>(state->id & 0xffffffffull));
            state->client_id = buffer;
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
            try
            {
                state->tls_context = make_mq_client_context(ca_pem, cert_pem, key_pem);
            }
            catch (const std::exception&)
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
            state->on_error_ref = take_handler(L, options_index, "on_error");
            state->on_reconnect_ref = take_handler(L, options_index, "on_reconnect");
        }

        rt->add_aux_handle(state);
        push_state_userdata(L, state, "selenite.mq.client");
        asio::post(rt->io, [state]() { state->start_connect(); });
        return 1;
    }
} // namespace selenite
