#pragma once

#include "selenite_mq.hpp"
#include "selenite_socket_stream.hpp"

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
    namespace mq_detail
    {
        constexpr std::size_t k_mq_read_buffer = 65536;
        constexpr std::uint32_t k_mq_max_remaining = 268435455;
        constexpr std::size_t k_mq_default_max_packet_bytes = 1024 * 1024;
        constexpr long k_mq_default_keep_alive_s = 60;
        constexpr long k_mq_default_connect_timeout_ms = 30000;
        constexpr long k_mq_default_reconnect_delay_ms = 250;
        constexpr long k_mq_max_reconnect_delay_ms = 30000;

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

        bool parse_mq_url(const std::string& url, MqUrlParts& out);
        void append_u16(std::string& out, std::uint16_t value);
        void append_varint(std::string& out, std::uint32_t value);
        bool read_varint_at(std::string_view data, std::size_t& pos, std::uint32_t& out);
        bool skip_mq_properties(std::string_view data, std::size_t& pos);
        void append_mq_string(std::string& out, const std::string& value);
        std::string build_packet(std::uint8_t first, const std::string& body);
        bool read_u16_at(std::string_view data, std::size_t& pos, std::uint16_t& out);
        bool read_mq_string(std::string_view data, std::size_t& pos, std::string& out);
        bool read_mq_string_view(std::string_view data, std::size_t& pos, std::string_view& out);
        std::vector<std::string> split_topic(const std::string& value);
        bool mq_valid_topic_name(const std::string& topic);
        bool mq_valid_topic_filter(const std::string& filter);
        bool mq_topic_matches(const std::string& filter, const std::string& topic);
        std::string mqtt_connack_message(int code);
    } // namespace mq_detail
} // namespace selenite
