#pragma once

#include "selenite_redis.hpp"
#include "selenite_runtime.hpp"
#include "selenite_socket_stream.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace selenite
{
    namespace redis_detail
    {
        constexpr std::size_t k_redis_read_buffer = 65536;
        constexpr std::size_t k_redis_default_max_reply_bytes = 8 * 1024 * 1024;
        constexpr std::size_t k_redis_default_max_bulk_bytes = 8 * 1024 * 1024;
        constexpr std::size_t k_redis_default_max_array_length = 65536;
        constexpr int k_redis_max_depth = 64;
        constexpr std::size_t k_redis_max_command_bytes = 64 * 1024 * 1024;
        constexpr std::size_t k_redis_max_pending_commands = 4096;
        constexpr long k_redis_default_connect_timeout_ms = 30000;
        constexpr long k_redis_default_command_timeout_ms = 30000;
        constexpr long k_redis_default_reconnect_delay_ms = 250;
        constexpr long k_redis_max_reconnect_delay_ms = 30000;
        constexpr int k_redis_default_port = 6379;
        constexpr int k_redis_default_tls_port = 6380;

        enum class RespKind
        {
            simple_string,
            simple_error,
            integer,
            bulk_string,
            array,
            null_value,
            boolean,
            double_value,
            big_number,
            blob_error,
            verbatim_string,
            map,
            set,
            push
        };

        struct RespValue
        {
            RespKind kind = RespKind::null_value;
            std::string str;
            std::string format;
            long long integer = 0;
            double number = 0.0;
            bool boolean = false;
            std::vector<RespValue> elements;
            std::vector<std::pair<RespValue, RespValue>> pairs;
            std::vector<std::pair<RespValue, RespValue>> attributes;
        };

        struct RespParseLimits
        {
            std::size_t max_bulk_bytes = k_redis_default_max_bulk_bytes;
            std::size_t max_array_length = k_redis_default_max_array_length;
            int max_depth = k_redis_max_depth;
        };

        struct RespParseState
        {
            std::size_t nodes = 0;
        };

        enum class RespParseStatus
        {
            ok,
            incomplete,
            error
        };

        struct RespScanFrame
        {
            std::size_t remaining = 0;
        };

        struct RespFrameScanner
        {
            std::size_t pos = 0;
            std::size_t line_start = 0;
            std::size_t line_scan = 0;
            std::size_t bulk_length = 0;
            std::size_t bulk_remaining = 0;
            std::size_t nodes = 0;
            char prefix = 0;
            std::uint8_t phase = 0;
            std::vector<RespScanFrame> stack;

            void reset()
            {
                pos = 0;
                line_start = 0;
                line_scan = 0;
                bulk_length = 0;
                bulk_remaining = 0;
                nodes = 0;
                prefix = 0;
                phase = 0;
                stack.clear();
            }
        };

        RespParseStatus scan_resp_frame(
            std::string_view data, const RespParseLimits& limits, RespFrameScanner& scanner, std::size_t& consumed, std::string& error);
        RespParseStatus parse_resp_value(
            std::string_view data, std::size_t& pos, const RespParseLimits& limits, int depth, RespParseState& state, RespValue& out,
            std::string& error);
        void append_resp_command(std::string& out, const std::vector<std::string>& args);
        std::string encode_resp_command(const std::vector<std::string>& args);
        bool resp_value_is_error(const RespValue& value);
        const std::string& resp_error_text(const RespValue& value);
        std::string resp_error_code(const std::string& message);
        bool resp_is_auth_error(const RespValue& value);
        bool resp_is_unknown_command_error(const RespValue& value);
        bool resp_parse_strict_int64(const std::string& text, long long& out);

        struct RedisUrlParts
        {
            std::string scheme;
            std::string host;
            int port = 0;
            bool tls = false;
            std::string username;
            std::string password;
            bool has_username = false;
            bool has_password = false;
            int db = 0;
            bool has_db = false;
        };

        bool parse_redis_url(const std::string& url, RedisUrlParts& out);

        void push_redis_error(
            lua_State* L, const std::string& code, const std::string& message, std::uint64_t handle, const std::string& redis_code = std::string());
        void push_resp_value(lua_State* L, const RespValue& value);

        struct RedisHandshakeConfig
        {
            int protocol_mode = 2;
            bool has_username = false;
            bool has_password = false;
            std::string username;
            std::string password;
            std::string client_name;
            int db = 0;
            bool for_subscription = false;
        };

        class RedisHandshake
        {
        public:
            void reset(const RedisHandshakeConfig& config);
            bool complete() const;
            int active_protocol() const;
            bool next_command(std::string& encoded);
            bool on_reply(const RespValue& value, std::string& error_code, std::string& error_message);

        private:
            enum class StepKind
            {
                hello,
                auth,
                setname,
                select
            };

            struct Step
            {
                StepKind kind = StepKind::hello;
                std::vector<std::string> args;
            };

            void build_initial_steps();
            void build_resp2_steps();
            std::vector<std::string> auth_args() const;

            RedisHandshakeConfig config_;
            std::deque<Step> steps_;
            Step current_;
            bool has_current_ = false;
            bool completed_ = false;
            int active_protocol_ = 2;
        };
    } // namespace redis_detail
} // namespace selenite
