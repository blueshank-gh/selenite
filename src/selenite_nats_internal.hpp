#pragma once

#include "selenite_nats.hpp"
#include "selenite_lua_util.hpp"
#include "selenite_socket_stream.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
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

namespace selenite
{
    namespace nats_detail
    {
        using json = nlohmann::json;

        constexpr std::size_t k_nats_read_buffer = 65536;
        constexpr std::size_t k_nats_max_line = 65536;
        constexpr std::size_t k_nats_default_max_incoming_bytes = 8 * 1024 * 1024;
        constexpr std::size_t k_nats_max_headers = 64;
        constexpr std::size_t k_nats_max_header_block = 65536;
        constexpr long k_nats_default_connect_timeout_ms = 30000;
        constexpr long k_nats_default_request_timeout_ms = 5000;
        constexpr unsigned char k_nkey_seed_prefix = 18 << 3;
        constexpr unsigned char k_nkey_user_prefix = 20 << 3;

        struct NatsClientState;
        struct NatsSubscription;
        struct NatsRequest;
        struct NatsFlush;
        struct NatsPull;
        struct NatsJsState;
        struct NatsKvState;
        struct NatsJsMessage;

        struct NatsSubscriptionBox
        {
            std::shared_ptr<NatsSubscription> sub;
            std::weak_ptr<Runtime> runtime;
        };

        struct NatsUrlParts
        {
            std::string scheme;
            std::string host;
            int port = 0;
        };

        struct NatsCompletion
        {
            enum class kind
            {
                none,
                response,
                error
            };

            kind type = kind::none;
            bool resumed = false;
            std::string subject;
            std::string reply;
            std::string payload;
            std::vector<std::pair<std::string, std::string>> headers;
            int status = 0;
            std::string error_code;
            std::string error_message;
        };

        void secure_zero_memory(void* data, std::size_t length);
        void secure_zero_string(std::string& value);

        struct SecretWipe
        {
            std::string* values[6] = {};

            ~SecretWipe()
            {
                for (std::string* value : values)
                {
                    if (value != nullptr)
                    {
                        secure_zero_string(*value);
                    }
                }
            }
        };

        struct SecureVectorWipe
        {
            std::vector<unsigned char>& data;

            ~SecureVectorWipe()
            {
                if (!data.empty())
                {
                    secure_zero_memory(data.data(), data.size());
                }
            }
        };

        struct NatsSubscription
        {
            std::uint64_t id = 0;
            std::uint64_t sid = 0;
            std::string subject;
            std::string queue;
            int on_message_ref = LUA_NOREF;
            int self_ref = LUA_NOREF;
            bool active = true;
            bool jetstream = false;
            std::string kv_prefix;
            std::weak_ptr<NatsClientState> client;
        };

        struct NatsIoRoute
        {
            bool is_request = false;
            std::weak_ptr<NatsRequest> request;
            std::weak_ptr<NatsPull> pull;
        };

        void dispatch_request_completion(lua_State* L, const std::shared_ptr<NatsRequest>& request);
        void dispatch_flush_completion(lua_State* L, const std::shared_ptr<NatsFlush>& flush);
        void dispatch_pull_completion(lua_State* L, const std::shared_ptr<NatsPull>& pull);

        struct NatsRequest : AuxHandle, std::enable_shared_from_this<NatsRequest>
        {
            std::uint64_t sid = 0;
            std::string inbox;
            std::weak_ptr<NatsClientState> client;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            bool internal = false;
            std::mutex mutex;
            NatsCompletion completion;
            std::function<void(const NatsCompletion&)> native_completion;
            std::atomic<bool> finished{ false };
            std::shared_ptr<asio::steady_timer> timer;

            void settle_response(
                std::string subject, std::string reply, std::string payload, std::vector<std::pair<std::string, std::string>> headers, int status);
            void settle_error(const std::string& code, const std::string& message);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsFlush : AuxHandle, std::enable_shared_from_this<NatsFlush>
        {
            std::weak_ptr<NatsClientState> client;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            std::mutex mutex;
            NatsCompletion completion;
            std::atomic<bool> finished{ false };

            void settle_ok();
            void settle_error(const std::string& code, const std::string& message);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsPull : AuxHandle, std::enable_shared_from_this<NatsPull>
        {
            struct Message
            {
                std::string subject;
                std::string reply;
                std::string payload;
                std::vector<std::pair<std::string, std::string>> headers;
                int status = 0;
            };

            std::uint64_t sid = 0;
            std::string inbox;
            std::weak_ptr<NatsClientState> client;
            std::size_t batch = 1;
            int on_done_ref = LUA_NOREF;
            std::mutex mutex;
            std::vector<Message> messages;
            std::string error_code;
            std::string error_message;
            bool has_error = false;
            bool timed_out = false;
            std::function<void(const std::vector<Message>&, bool, const std::string&, const std::string&)> native_completion;
            std::atomic<bool> finished{ false };
            std::shared_ptr<asio::steady_timer> timer;

            void add_message(Message message);
            void settle_done(bool from_timeout);
            void settle_error(const std::string& code, const std::string& message);
            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsJsState : AuxHandle, std::enable_shared_from_this<NatsJsState>
        {
            std::weak_ptr<NatsClientState> client;
            long timeout_ms = k_nats_default_request_timeout_ms;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
        };

        struct NatsKvState : AuxHandle, std::enable_shared_from_this<NatsKvState>
        {
            std::weak_ptr<NatsClientState> client;
            std::string bucket;
            std::string stream;
            long timeout_ms = k_nats_default_request_timeout_ms;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
        };

        struct NatsObjectState : AuxHandle, std::enable_shared_from_this<NatsObjectState>
        {
            std::weak_ptr<NatsClientState> client;
            std::string bucket;
            std::string stream;
            long timeout_ms = k_nats_default_request_timeout_ms;
            std::size_t chunk_size = 128 * 1024;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
        };

        struct NatsJsMessage
        {
            std::string subject;
            std::string reply;
            std::string payload;
            std::vector<std::pair<std::string, std::string>> headers;
            std::weak_ptr<NatsClientState> client;
        };

        struct NatsJsMessageBox
        {
            std::shared_ptr<NatsJsMessage> message;
        };

        struct NatsKvOp : std::enable_shared_from_this<NatsKvOp>, EventTargetBase
        {
            enum class kind
            {
                keys,
                history
            };

            kind type = kind::keys;
            std::shared_ptr<NatsClientState> client;
            std::shared_ptr<Runtime> runtime;
            std::string bucket;
            std::string stream;
            std::string filter;
            std::string key;
            long timeout_ms = k_nats_default_request_timeout_ms;
            std::string consumer;
            std::vector<NatsPull::Message> messages;
            std::shared_ptr<NatsRequest> create_request;
            std::shared_ptr<NatsPull> pull;
            int self_ref = LUA_NOREF;
            int resume_ref = LUA_NOREF;
            std::atomic<bool> finished{ false };

            void start();
            void start_pull();
            void on_consumer(const NatsCompletion& completion);
            void on_pull(const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message);
            void delete_consumer();
            void finish_keys();
            void finish_history();
            void finish_error(const std::string& code, const std::string& message);
            void finish(NatsKvResultEvent event);
            void release(lua_State* L);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsKvOpBox
        {
            std::shared_ptr<NatsKvOp> op;
        };

        struct NatsConsumeOp : std::enable_shared_from_this<NatsConsumeOp>, EventTargetBase
        {
            std::shared_ptr<NatsClientState> client;
            std::shared_ptr<Runtime> runtime;
            std::string stream;
            std::string consumer;
            std::string queue;
            std::string deliver_subject;
            long timeout_ms = k_nats_default_request_timeout_ms;
            bool create_consumer = false;
            json config;
            int on_message_ref = LUA_NOREF;
            int self_ref = LUA_NOREF;
            int resume_ref = LUA_NOREF;
            std::shared_ptr<NatsRequest> request;
            std::atomic<bool> finished{ false };

            void start();
            void on_request(const NatsCompletion& completion);
            void finish(bool ok, const std::string& subject, const std::string& code, const std::string& message);
            void release(lua_State* L);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsConsumeOpBox
        {
            std::shared_ptr<NatsConsumeOp> op;
        };

        struct NatsObjectOp : std::enable_shared_from_this<NatsObjectOp>, EventTargetBase
        {
            enum class kind
            {
                create,
                put,
                get,
                info,
                delete_object,
                list
            };

            enum class stage
            {
                none,
                create,
                put_chunk,
                put_meta,
                meta_get_info,
                meta_get_get,
                meta_get_delete,
                delete_meta,
                delete_purge,
                get_consumer,
                get_pull,
                list_consumer,
                list_pull
            };

            std::shared_ptr<NatsClientState> client;
            std::shared_ptr<Runtime> runtime;
            kind type = kind::info;
            stage current = stage::none;
            std::string bucket;
            std::string stream;
            std::string name;
            std::string meta_subject;
            std::string chunk_subject;
            std::string nuid;
            std::string value;
            std::string consumer;
            long timeout_ms = k_nats_default_request_timeout_ms;
            std::size_t chunk_size = 128 * 1024;
            bool show_deleted = false;
            json config;
            json meta;
            std::size_t chunk_index = 0;
            std::size_t chunks_total = 0;
            std::size_t remaining_chunks = 0;
            std::size_t pull_batch = 0;
            std::size_t expected_size = 0;
            std::string expected_digest;
            std::shared_ptr<NatsRequest> request;
            std::shared_ptr<NatsPull> pull;
            int self_ref = LUA_NOREF;
            int resume_ref = LUA_NOREF;
            std::atomic<bool> finished{ false };

            void start();
            void send_request(
                const std::string& subject, const std::string& payload, const std::string& headers,
                std::function<void(const NatsCompletion&)> callback);
            void check_completion(const NatsCompletion& completion, bool& ok, std::string& code, std::string& message);
            void begin_meta_fetch(stage next_stage);
            void handle_meta_response(const NatsCompletion& completion);
            void cleanup_consumer();
            void send_next_chunk();
            void send_put_meta();
            void send_get_consumer();
            void start_get_pull();
            void on_get_pull(const std::vector<NatsPull::Message>& result, bool has_error, const std::string& code, const std::string& message);
            void send_list_consumer();
            void finish(
                kind result_type, bool ok, const std::string& value, const std::string& info_json, const std::string& code,
                const std::string& message);
            void release(lua_State* L);
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        struct NatsObjectOpBox
        {
            std::shared_ptr<NatsObjectOp> op;
        };

        constexpr int k_nats_link_connecting = 0;
        constexpr int k_nats_link_connected = 1;
        constexpr int k_nats_link_closed = 2;
        constexpr int k_nats_link_disconnected = 3;

        struct NatsClientState : AuxHandle, std::enable_shared_from_this<NatsClientState>
        {
            explicit NatsClientState(RuntimeIoBinding io_binding)
                : binding(std::move(io_binding))
                , tcp_socket(binding.io())
                , connect_timer(binding.io())
                , reconnect_timer(binding.io())
            {
            }

            std::string host;
            int port = 4222;
            bool tls = false;
            bool verify_tls = true;
            std::string server_name;

            std::string name;
            bool has_name = false;
            std::string user;
            bool has_user = false;
            std::string pass;
            bool has_pass = false;
            std::string token;
            bool has_token = false;
            std::array<unsigned char, 32> auth_seed{};
            bool has_auth_seed = false;
            std::string auth_public_key;
            std::string auth_jwt;
            bool has_auth_jwt = false;
            std::string info_nonce;
            std::string inbox_prefix = "_INBOX";
            long connect_timeout_ms = k_nats_default_connect_timeout_ms;
            bool reconnect_enabled = true;
            long reconnect_delay_ms = 250;
            long max_reconnect_attempts = 0;
            long reconnect_jitter_ms = 0;
            long reconnect_attempts = 0;
            bool reconnecting = false;
            bool ever_connected = false;
            std::atomic<std::size_t> max_payload{ 1048576 };
            std::size_t max_incoming_bytes = k_nats_default_max_incoming_bytes;

            std::size_t inbound_payload_limit() const
            {
                std::size_t server = max_payload.load();
                if (server == 0)
                {
                    return max_incoming_bytes;
                }
                return server < max_incoming_bytes ? server : max_incoming_bytes;
            }

            int on_connect_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::atomic<std::uint64_t> next_sid{ 1 };
            std::atomic<bool> connected{ false };
            std::atomic<int> link_status{ 0 };
            std::atomic<bool> io_closed{ false };
            std::atomic<bool> terminating{ false };
            std::atomic<std::uint64_t> connect_generation{ 0 };
            bool connect_sent = false;

            std::unordered_map<std::uint64_t, std::shared_ptr<NatsSubscription>> subscriptions_by_sid;
            std::unordered_map<std::uint64_t, std::shared_ptr<NatsRequest>> requests_by_sid;

            RuntimeIoBinding binding;
            asio::ip::tcp::socket tcp_socket;
            asio::steady_timer connect_timer;
            asio::steady_timer reconnect_timer;
            std::array<char, k_nats_read_buffer> read_buffer{};
            InboundBuffer inbound;
            OutboundBuffer outbound;

            enum class PingKind
            {
                connect,
                flush,
                noop
            };

            struct PingMarker
            {
                PingKind kind = PingKind::noop;
                std::weak_ptr<NatsFlush> flush;
            };

            std::deque<PingMarker> ping_markers;
            std::unordered_map<std::uint64_t, NatsIoRoute> routes;

            bool has_pending_msg = false;
            bool pending_has_headers = false;
            std::uint64_t pending_sid = 0;
            std::string pending_subject;
            std::string pending_reply;
            std::size_t pending_size = 0;
            std::size_t pending_header_size = 0;

#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            std::shared_ptr<ClientTlsSession> tls_session = std::make_shared<ClientTlsSession>();
            std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_stream;
#endif

            void start_connect();
            void after_tcp_connect();
            void begin_protocol();
            void start_read();
            void do_read();
            void process_incoming();
            bool handle_line(std::string_view line);
            bool parse_msg_line(std::string_view line);
            bool parse_hmsg_line(std::string_view line);
            void handle_info(const std::string& body);
            void send_connect();
            void on_pong();
            void deliver_message(
                std::uint64_t sid, std::string subject, std::string reply, std::string payload,
                std::vector<std::pair<std::string, std::string>> headers, int status);
            void dispatch_subscription_message(
                lua_State* L, std::uint64_t sid, const std::string& subject, const std::string& reply, const std::string& payload,
                const std::vector<std::pair<std::string, std::string>>& headers, int status);
            void queue_raw(std::string data);
            void do_write();
            void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            void async_write_all(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler);
            void close_socket();
            void shutdown_on_io();
            void manual_disconnect();
            void start_manual_connect();
            bool request_connect();
            bool request_disconnect();
            void terminate(const char* code, const std::string& message, bool notify_disconnect);
            bool schedule_reconnect(const char* code);
            void start_reconnect();
            void post_reconnect();
            void fail_all_requests(const std::string& code, const std::string& message);
            void post_error(const std::string& code, const std::string& message);
            void post_disconnect(const std::string& code, const std::string& message);
            void post_connect();
            void cancel_request(const std::shared_ptr<NatsRequest>& request);
            void post_unsubscribe(std::uint64_t sid, long max_msgs);
            void forget_request(std::uint64_t sid, const std::shared_ptr<NatsRequest>& request);

            void stop_transport() override;
            void release_refs(lua_State* L) override;
            void clear_secrets();
            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
            ~NatsClientState() override;
        };

        struct NatsAuxGuard
        {
            std::weak_ptr<Runtime> runtime;
            std::uint64_t id = 0;

            ~NatsAuxGuard()
            {
                if (auto rt = runtime.lock())
                {
                    rt->remove_aux_handle(id);
                }
            }
        };

        std::string ascii_lower(std::string value);
        bool parse_nats_url(const std::string& url, NatsUrlParts& out);
        void push_nats_error(lua_State* L, const std::string& code, const std::string& message, std::uint64_t handle);
        void push_nats_response(lua_State* L, const NatsCompletion& completion);
        std::string header_value(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name);
        bool header_present(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name);
        void push_header_table(lua_State* L, const std::vector<std::pair<std::string, std::string>>& headers);
        bool valid_header_name(const char* name, std::size_t length);
        bool valid_header_value(const char* value, std::size_t length);
        bool parse_raw_headers(std::string_view raw, std::vector<std::pair<std::string, std::string>>& headers, int& status);
        std::string build_header_block(lua_State* L, int index, bool& ok);
        bool json_lua_to_json(lua_State* L, int index, json& out, int depth, std::string& error);
        bool json_to_lua_value(lua_State* L, const json& value, int depth, std::string& error);
        void push_api_error(lua_State* L, const json& error);
        std::vector<std::string> split_spaces(const std::string& line);
        bool has_control_or_space(const std::string& value);
        bool valid_subject_token(const std::string& subject);
        bool valid_literal_token(const std::string& token);
        bool valid_literal_subject(const std::string& subject);
        bool fill_secure_random(unsigned char* out, std::size_t length);
        std::string random_token();

        std::uint16_t nkeys_crc16(const unsigned char* data, std::size_t length);
        int nkeys_base32_value(char c);
        bool nkeys_base32_decode(const std::string& text, std::vector<unsigned char>& out);
        std::string nkeys_base32_encode(const unsigned char* data, std::size_t length);
        std::string nkeys_encode_public(unsigned char prefix, const std::array<unsigned char, 32>& key);
        bool nkeys_validate_public(const std::string& text);
        bool ed25519_public_from_seed(const std::array<unsigned char, 32>& seed, std::array<unsigned char, 32>& public_key);
        bool ed25519_sign(const std::array<unsigned char, 32>& seed, const std::string& message, std::array<unsigned char, 64>& signature);
        std::string base64url_encode_nopad(const unsigned char* data, std::size_t length);
        std::string base64url_encode_padded(const unsigned char* data, std::size_t length);
        int base64_any_value(char c);
        bool base64_decode_any(const std::string& text, std::string& out);
        std::array<unsigned char, 32> sha256_digest(const unsigned char* data, std::size_t length);
        std::string trim_ascii(const std::string& value);
        bool creds_marker_line(const std::string& line, const std::string& marker);
        bool extract_creds_block(const std::string& text, const std::string& begin_marker, const std::string& end_marker, std::string& out);
        bool parse_nats_creds(const std::string& creds, std::string& jwt_out, std::string& seed_out);
        bool nkeys_decode_seed(const std::string& text, std::array<unsigned char, 32>& seed, std::string& public_key);
        bool ed25519_available();

        void push_subscription_userdata(lua_State* L, const std::shared_ptr<NatsSubscription>& sub);
        void push_js_message_userdata(lua_State* L, const std::shared_ptr<NatsJsMessage>& message);
        std::shared_ptr<NatsJsState> check_js(lua_State* L, int index);
        std::shared_ptr<NatsKvState> check_kv(lua_State* L, int index);
        std::shared_ptr<NatsPull> check_pull(lua_State* L, int index);
        std::shared_ptr<NatsRequest> request_from_upvalue(lua_State* L, int index);
        bool client_ready(lua_State* L, const std::shared_ptr<NatsClientState>& client);
        bool claim_completion(NatsRequest& request, NatsCompletion& completion);
        std::shared_ptr<NatsSubscription> nats_subscribe_internal(
            const std::shared_ptr<NatsClientState>& state, const std::shared_ptr<Runtime>& rt, const std::string& subject, const std::string& queue,
            int on_message_ref, bool jetstream, const std::string& kv_prefix = std::string());
        std::shared_ptr<NatsRequest> nats_start_request(
            const std::shared_ptr<NatsClientState>& state, const std::shared_ptr<Runtime>& rt, const std::string& subject, const std::string& payload,
            long timeout_ms, const std::string& header_block);
        bool nats_publish_raw(const std::shared_ptr<NatsClientState>& state, const std::string& subject, const std::string& payload);
        std::shared_ptr<NatsPull> nats_start_pull(
            const std::shared_ptr<NatsClientState>& client, const std::shared_ptr<Runtime>& rt, const std::string& stream,
            const std::string& consumer, std::size_t batch, long timeout_ms, long expires_ms, bool no_wait);
        int js_queue_request(
            lua_State* L, const std::shared_ptr<NatsJsState>& js, const std::string& subject, const std::string& payload, long timeout_ms, int mode,
            const std::string& header_block);
        int js_await_thunk(lua_State* L);
        int kv_queue_request(
            lua_State* L, const std::shared_ptr<NatsKvState>& kv, const std::string& subject, const std::string& payload, int mode,
            const std::string& header_block);
        bool read_table_json(lua_State* L, int index, json& out);
        void push_kvop_userdata(lua_State* L, const std::shared_ptr<NatsKvOp>& op);
        int nats_kvop_gc(lua_State* L);
        int nats_kvop_await_thunk(lua_State* L);
        void push_consumeop_userdata(lua_State* L, const std::shared_ptr<NatsConsumeOp>& op);
        int nats_consumeop_gc(lua_State* L);
        int nats_consumeop_await_thunk(lua_State* L);
        std::shared_ptr<NatsObjectState> check_object(lua_State* L, int index);
        void push_objectop_userdata(lua_State* L, const std::shared_ptr<NatsObjectOp>& op);
        int nats_objectop_gc(lua_State* L);
        int nats_objectop_await_thunk(lua_State* L);
        int object_yield(lua_State* L, const std::shared_ptr<NatsObjectOp>& op);
        bool valid_bucket_name(const std::string& bucket);
        int js_handle_new(lua_State* L);
        int kv_handle_new(lua_State* L);
        int object_handle_new(lua_State* L);
        int js_stream_names_response(lua_State* L);
        int js_consumer_names_response(lua_State* L);
        int kv_get_response(lua_State* L);
        int kv_revision_response(lua_State* L);
        int kv_revision_only_response(lua_State* L);

        int nats_client_index(lua_State* L);
        int nats_client_gc(lua_State* L);
        int nats_subscription_index(lua_State* L);
        int nats_subscription_gc(lua_State* L);
        int nats_request_index(lua_State* L);
        int nats_request_gc(lua_State* L);
        int nats_flush_index(lua_State* L);
        int nats_flush_gc(lua_State* L);
        int nats_js_index(lua_State* L);
        int nats_js_gc(lua_State* L);
        int nats_kv_index(lua_State* L);
        int nats_kv_gc(lua_State* L);
        int nats_pull_index(lua_State* L);
        int nats_pull_gc(lua_State* L);
        int nats_js_message_index(lua_State* L);
        int nats_js_message_gc(lua_State* L);
        int nats_object_index(lua_State* L);
        int nats_object_gc(lua_State* L);
        int nats_objectop_gc(lua_State* L);
    } // namespace nats_detail
} // namespace selenite
