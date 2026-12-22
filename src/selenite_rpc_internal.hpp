#pragma once

#include "selenite_rpc.hpp"
#include "selenite_http.hpp"
#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"
#include "selenite_lua_util.hpp"
#include "selenite_runtime.hpp"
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
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace selenite
{
    struct RpcCompletionData
    {
        enum class kind
        {
            none,
            result,
            rpc_error,
            transport_error
        };

        kind type = kind::none;
        nlohmann::json result;
        long rpc_code = 0;
        std::string message;
        bool has_data = false;
        nlohmann::json data;
        std::string cause;
    };

    namespace rpc_detail
    {
        using json = nlohmann::json;
        using RpcCompletion = RpcCompletionData;

        constexpr long k_default_timeout_ms = 30000;
        constexpr long k_handler_wait_ms = 30000;
        constexpr long k_default_max_body_bytes = 1048576;
        constexpr long k_default_response_bytes = 8 * 1024 * 1024;
        constexpr const char* k_loopback_host = "127.0.0.1";

        struct RpcClientConfig
        {
            std::string url;
            std::shared_ptr<const ParsedHttpUrl> parsed_url;
            std::string canonical_url;
            std::vector<std::pair<std::string, std::string>> headers;
            std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> default_headers;
            long timeout_ms = k_default_timeout_ms;
            bool verify_tls = true;
            long max_response_bytes = k_default_response_bytes;
            std::string http_version;
            std::string proxy;
            std::string ca_pem;
        };

        struct RpcCallState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;
            std::shared_ptr<const RpcClientConfig> config;

            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;

            std::string method;
            json params;
            bool has_params = false;
            bool batch = false;
            json batch_requests;
            std::vector<std::pair<std::string, std::string>> headers;
            bool has_header_overrides = false;
            long timeout_ms = k_default_timeout_ms;
            long max_response_bytes = k_default_response_bytes;
            std::uint64_t rpc_id = 0;

            std::mutex completion_mutex;
            std::shared_ptr<RpcCompletion> completion;
            bool completion_resumed = false;

            void stop_transport() override
            {
                if (http_client)
                {
                    http_client->cancel(id);
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
                unref_ref(L, on_response_ref);
                unref_ref(L, on_error_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct RpcClientState : AuxHandle
        {
            std::shared_ptr<const RpcClientConfig> config;

            void stop_transport() override
            {
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
            }
        };

        struct RpcNotifyState : AuxHandle
        {
            std::shared_ptr<HttpClient> http_client;
            std::shared_ptr<const RpcClientConfig> config;
            std::string body;
            long timeout_ms = k_default_timeout_ms;
            std::vector<std::pair<std::string, std::string>> headers;
            bool has_header_overrides = false;

            void stop_transport() override
            {
                if (http_client)
                {
                    http_client->cancel(id);
                }
            }

            void release_refs(lua_State* L) override
            {
                unref_self_reference(L, self_ref);
            }

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L) override;
        };

        struct RpcServerState;
        struct RpcRequestState;

        void cancel_rpc_requests_for_server(lua_State* L, RpcServerState& state);

        struct RpcServerState : AuxHandle
        {
            std::shared_ptr<HttpServer> server;
            std::atomic<bool> closing{ false };
            std::unordered_map<std::string, int> methods;
            std::string path = "/";
            long max_body_bytes = k_default_max_body_bytes;
            long handler_timeout_ms = k_handler_wait_ms;
            std::size_t batch_concurrency = 1;
            bool expose_errors = false;
            int bound_port = 0;
            std::size_t io_workers = 1;
            std::string host;
            std::uint64_t next_request_id = 1;
            std::unordered_map<std::uint64_t, std::weak_ptr<RpcRequestState>> active_requests;

            void stop_transport() override
            {
                closing.store(true);
                if (server)
                {
                    server->stop();
                    server.reset();
                }
            }

            void release_refs(lua_State* L) override
            {
                cancel_rpc_requests_for_server(L, *this);
                unref_self_reference(L, self_ref);
                for (auto& entry : methods)
                {
                    unref_ref(L, entry.second);
                }
                methods.clear();
            }
        };

        struct RpcHandlerResponse
        {
            int status = 200;
            bool has_response = false;
            json response;
            std::string body;
        };

        struct RpcHttpResponse
        {
            int status = 200;
            std::string body;
        };

        struct RpcRequestData
        {
            std::string method;
            json id;
            bool has_id = false;
            json params;
            bool has_params = false;
            std::shared_ptr<const std::vector<std::pair<std::string, std::string>>> headers;
            std::string remote_addr;
            int remote_port = 0;
        };

        struct RpcPendingItem
        {
            bool precomputed = false;
            bool has_id = false;
            bool settled = false;
            bool running = false;
            bool has_response = false;
            bool has_raw_response = false;
            int raw_status = 200;
            json id;
            json response;
            std::string raw_body;
            std::shared_ptr<RpcRequestData> data;
            std::weak_ptr<TaskState> task;
        };

        struct RpcRequestState : std::enable_shared_from_this<RpcRequestState>, EventTargetBase
        {
            std::uint64_t request_id = 0;
            std::weak_ptr<Runtime> runtime;
            std::weak_ptr<RpcServerState> server;
            std::shared_ptr<HttpExchange> exchange;
            bool batch = false;
            bool finished = false;
            bool cancelled = false;
            bool advancing = false;
            std::vector<RpcPendingItem> items;
            std::size_t next_item = 0;
            std::size_t in_flight = 0;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };

        bool read_io_workers_option(lua_State* L, int index, std::string& out);
        bool valid_utf8(std::string_view value);
        std::string json_dump_safe(const json& value);
        using UrlParts = ParsedHttpUrl;
        bool parse_url_parts(const std::string& url, UrlParts& out);
        bool header_name_equal(const std::string& a, const std::string& b);
        void apply_headers_override(
            std::vector<std::pair<std::string, std::string>>& target, const std::vector<std::pair<std::string, std::string>>& overrides);
        void lowercase_string(std::string& value);
        std::size_t table_length(lua_State* L, int index);
        bool lua_to_json(lua_State* L, int index, json& out, int depth, std::string& error);
        bool json_to_lua(lua_State* L, const json& value, int depth);
        bool json_to_lua(lua_State* L, const json& value);
        json make_rpc_error(const json& id, long code, const std::string& message, const json* data);
        json make_rpc_result(const json& id, json result);
        long rpc_code_from_string(const std::string& code);
        void read_handler_error(lua_State* L, int index, long& code, std::string& message, json& data, bool& has_data);
        bool load_rpc_methods(lua_State* L, int index, RpcServerState& state);

        int rpc_call_index(lua_State* L);
        int rpc_call_gc(lua_State* L);
        int rpc_client_index(lua_State* L);
        int rpc_client_gc(lua_State* L);
        int rpc_server_index(lua_State* L);
        int rpc_server_gc(lua_State* L);
    } // namespace rpc_detail
} // namespace selenite
