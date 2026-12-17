#include "selenite_ws.hpp"
#include "selenite_http.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string_view>
#include <utility>

namespace selenite
{
    namespace
    {
        std::string to_lower_ascii(std::string value)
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

        std::string trim_ws(const std::string& value)
        {
            std::size_t first = 0;
            std::size_t last = value.size();
            while (first < last && (value[first] == ' ' || value[first] == '\t'))
            {
                ++first;
            }
            while (last > first && (value[last - 1] == ' ' || value[last - 1] == '\t'))
            {
                --last;
            }
            return value.substr(first, last - first);
        }

        std::vector<std::string> split_csv(const std::string& value)
        {
            std::vector<std::string> out;
            std::size_t start = 0;
            while (start <= value.size())
            {
                std::size_t comma = value.find(',', start);
                std::string piece = trim_ws(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (!piece.empty())
                {
                    out.push_back(std::move(piece));
                }
                if (comma == std::string::npos)
                {
                    break;
                }
                start = comma + 1;
            }
            return out;
        }

        struct Sha1
        {
            std::uint32_t state[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
            std::uint64_t bit_count = 0;
            unsigned char buffer[64]{};
            std::size_t buffer_len = 0;

            static std::uint32_t rotl(std::uint32_t value, int bits)
            {
                return (value << bits) | (value >> (32 - bits));
            }

            void process(const unsigned char block[64])
            {
                std::uint32_t w[80]{};
                for (int i = 0; i < 16; ++i)
                {
                    w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) | (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16)
                        | (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) | static_cast<std::uint32_t>(block[i * 4 + 3]);
                }
                for (int i = 16; i < 80; ++i)
                {
                    w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
                }
                std::uint32_t a = state[0];
                std::uint32_t b = state[1];
                std::uint32_t c = state[2];
                std::uint32_t d = state[3];
                std::uint32_t e = state[4];
                for (int i = 0; i < 80; ++i)
                {
                    std::uint32_t f = 0;
                    std::uint32_t k = 0;
                    if (i < 20)
                    {
                        f = (b & c) | ((~b) & d);
                        k = 0x5A827999u;
                    }
                    else if (i < 40)
                    {
                        f = b ^ c ^ d;
                        k = 0x6ED9EBA1u;
                    }
                    else if (i < 60)
                    {
                        f = (b & c) | (b & d) | (c & d);
                        k = 0x8F1BBCDCu;
                    }
                    else
                    {
                        f = b ^ c ^ d;
                        k = 0xCA62C1D6u;
                    }
                    std::uint32_t temp = rotl(a, 5) + f + e + k + w[i];
                    e = d;
                    d = c;
                    c = rotl(b, 30);
                    b = a;
                    a = temp;
                }
                state[0] += a;
                state[1] += b;
                state[2] += c;
                state[3] += d;
                state[4] += e;
            }

            void update(const unsigned char* data, std::size_t len)
            {
                bit_count += static_cast<std::uint64_t>(len) * 8;
                while (len > 0)
                {
                    std::size_t take = std::min(len, sizeof(buffer) - buffer_len);
                    std::memcpy(buffer + buffer_len, data, take);
                    buffer_len += take;
                    data += take;
                    len -= take;
                    if (buffer_len == 64)
                    {
                        process(buffer);
                        buffer_len = 0;
                    }
                }
            }

            std::array<unsigned char, 20> final()
            {
                unsigned char length_bytes[8]{};
                for (int i = 0; i < 8; ++i)
                {
                    length_bytes[i] = static_cast<unsigned char>((bit_count >> (56 - i * 8)) & 0xFF);
                }
                unsigned char pad = 0x80;
                update(&pad, 1);
                unsigned char zero = 0;
                while (buffer_len != 56)
                {
                    update(&zero, 1);
                }
                std::memcpy(buffer + 56, length_bytes, 8);
                buffer_len = 0;
                process(buffer);
                std::array<unsigned char, 20> out{};
                for (int i = 0; i < 5; ++i)
                {
                    out[i * 4] = static_cast<unsigned char>((state[i] >> 24) & 0xFF);
                    out[i * 4 + 1] = static_cast<unsigned char>((state[i] >> 16) & 0xFF);
                    out[i * 4 + 2] = static_cast<unsigned char>((state[i] >> 8) & 0xFF);
                    out[i * 4 + 3] = static_cast<unsigned char>(state[i] & 0xFF);
                }
                return out;
            }
        };

        std::string base64_encode(const unsigned char* data, std::size_t len)
        {
            static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            out.reserve(((len + 2) / 3) * 4);
            for (std::size_t i = 0; i < len; i += 3)
            {
                std::uint32_t value = static_cast<std::uint32_t>(data[i]) << 16;
                if (i + 1 < len)
                {
                    value |= static_cast<std::uint32_t>(data[i + 1]) << 8;
                }
                if (i + 2 < len)
                {
                    value |= static_cast<std::uint32_t>(data[i + 2]);
                }
                out.push_back(table[(value >> 18) & 0x3F]);
                out.push_back(table[(value >> 12) & 0x3F]);
                out.push_back(i + 1 < len ? table[(value >> 6) & 0x3F] : '=');
                out.push_back(i + 2 < len ? table[value & 0x3F] : '=');
            }
            return out;
        }

        bool valid_utf8(const std::string& value)
        {
            const unsigned char* data = reinterpret_cast<const unsigned char*>(value.data());
            std::size_t len = value.size();
            std::size_t i = 0;
            while (i < len)
            {
                unsigned char c = data[i];
                if (c < 0x80)
                {
                    ++i;
                    continue;
                }
                int extra = 0;
                std::uint32_t code = 0;
                if ((c & 0xE0) == 0xC0)
                {
                    extra = 1;
                    code = c & 0x1F;
                }
                else if ((c & 0xF0) == 0xE0)
                {
                    extra = 2;
                    code = c & 0x0F;
                }
                else if ((c & 0xF8) == 0xF0)
                {
                    extra = 3;
                    code = c & 0x07;
                }
                else
                {
                    return false;
                }
                if (i + static_cast<std::size_t>(extra) >= len)
                {
                    return false;
                }
                for (int j = 1; j <= extra; ++j)
                {
                    unsigned char next = data[i + j];
                    if ((next & 0xC0) != 0x80)
                    {
                        return false;
                    }
                    code = (code << 6) | (next & 0x3F);
                }
                if ((extra == 1 && code < 0x80) || (extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000))
                {
                    return false;
                }
                if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
                {
                    return false;
                }
                i += static_cast<std::size_t>(extra) + 1;
            }
            return true;
        }

        std::uint64_t random_u64()
        {
            thread_local std::mt19937_64 engine([](const unsigned int* seed) {
                (void)seed;
                return 0u;
            }(nullptr));
            static thread_local bool seeded = false;
            if (!seeded)
            {
                std::random_device device;
                engine.seed((static_cast<std::uint64_t>(device()) << 32) ^ device());
                seeded = true;
            }
            return engine();
        }

        struct OutgoingFrame
        {
            std::string header;
            std::string payload;
        };

        OutgoingFrame encode_frame(std::uint8_t opcode, std::string payload, bool fin, bool mask)
        {
            OutgoingFrame out;
            out.payload = std::move(payload);
            out.header.reserve(14);
            out.header.push_back(static_cast<char>((fin ? 0x80 : 0x00) | (opcode & 0x0F)));
            std::uint8_t mask_bit = mask ? 0x80 : 0x00;
            std::size_t len = out.payload.size();
            if (len <= 125)
            {
                out.header.push_back(static_cast<char>(mask_bit | static_cast<std::uint8_t>(len)));
            }
            else if (len <= 0xFFFF)
            {
                out.header.push_back(static_cast<char>(mask_bit | 126));
                out.header.push_back(static_cast<char>((len >> 8) & 0xFF));
                out.header.push_back(static_cast<char>(len & 0xFF));
            }
            else
            {
                out.header.push_back(static_cast<char>(mask_bit | 127));
                for (int shift = 56; shift >= 0; shift -= 8)
                {
                    out.header.push_back(static_cast<char>((static_cast<std::uint64_t>(len) >> shift) & 0xFF));
                }
            }
            if (mask)
            {
                unsigned char key[4];
                std::uint64_t random = random_u64();
                for (int i = 0; i < 4; ++i)
                {
                    key[i] = static_cast<unsigned char>((random >> (i * 8)) & 0xFF);
                    out.header.push_back(static_cast<char>(key[i]));
                }
                for (std::size_t i = 0; i < out.payload.size(); ++i)
                {
                    out.payload[i] = static_cast<char>(static_cast<unsigned char>(out.payload[i]) ^ key[i % 4]);
                }
            }
            return out;
        }

        std::string close_payload(std::uint16_t code, const std::string& reason)
        {
            std::string payload;
            payload.push_back(static_cast<char>((code >> 8) & 0xFF));
            payload.push_back(static_cast<char>(code & 0xFF));
            payload += reason;
            if (payload.size() > 125)
            {
                payload.resize(125);
            }
            return payload;
        }

        bool valid_close_code(std::uint16_t code)
        {
            if (code >= 3000 && code <= 4999)
            {
                return true;
            }
            switch (code)
            {
                case 1000:
                case 1001:
                case 1002:
                case 1003:
                case 1007:
                case 1008:
                case 1009:
                case 1010:
                case 1011:
                    return true;
                default:
                    return false;
            }
        }

        const char* map_error_code(const asio::error_code& error, bool tls_stage)
        {
            if (error == asio::error::timed_out)
            {
                return "timeout";
            }
            if (error == asio::error::operation_aborted)
            {
                return "cancelled";
            }
            if (tls_stage)
            {
                return "tls_error";
            }
            if (error == asio::error::connection_refused || error == asio::error::host_not_found || error == asio::error::host_unreachable
                || error == asio::error::network_unreachable || error == asio::error::connection_aborted)
            {
                return "connect_error";
            }
            if (error == asio::error::eof || error == asio::error::connection_reset)
            {
                return "connection_closed";
            }
            return "io_error";
        }
    } // namespace

    std::string ws_accept_key(const std::string& key)
    {
        static const char* kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        std::string combined = key + kGuid;
        Sha1 sha;
        sha.update(reinterpret_cast<const unsigned char*>(combined.data()), combined.size());
        auto digest = sha.final();
        return base64_encode(digest.data(), digest.size());
    }

    bool ws_header_has_token(const std::string& value, const char* token)
    {
        std::string wanted = to_lower_ascii(token);
        for (const auto& item : split_csv(value))
        {
            if (to_lower_ascii(item) == wanted)
            {
                return true;
            }
        }
        return false;
    }

    std::string ws_select_subprotocol(const std::string& supported_csv, const std::string& offered_csv)
    {
        auto offered = split_csv(offered_csv);
        for (const auto& wanted_raw : split_csv(supported_csv))
        {
            std::string wanted = trim_ws(wanted_raw);
            if (wanted.empty())
            {
                continue;
            }
            for (const auto& token : offered)
            {
                if (trim_ws(token) == wanted)
                {
                    return token;
                }
            }
        }
        return std::string();
    }

    struct WsConnection::Impl : std::enable_shared_from_this<WsConnection::Impl>
    {
        asio::io_context& io;
        std::shared_ptr<SocketStream> stream;
        bool is_client = false;
        std::size_t max_message = 0;
        std::size_t send_queue_capacity = 256;
        WsCallbacks callbacks;
        std::string protocol;

        std::atomic<bool> open{ false };
        std::atomic<bool> closed{ false };
        std::atomic<bool> close_started{ false };
        std::atomic<bool> local_close{ false };
        bool close_notified = false;
        bool started = false;

        std::string read_buffer;
        std::array<char, 16384> read_storage{};
        bool reading = false;
        std::atomic<bool> writing{ false };
        bool fragmented = false;
        std::uint8_t fragment_opcode = 0;
        std::string fragment_buffer;

        std::mutex write_mutex;
        std::deque<OutgoingFrame> write_queue;
        OutgoingFrame active_frame;

        Impl(std::shared_ptr<SocketStream> socket_stream, bool client, std::size_t max_msg, std::size_t capacity, WsCallbacks cbs)
            : io(socket_stream->io())
            , stream(std::move(socket_stream))
            , is_client(client)
            , max_message(max_msg)
            , send_queue_capacity(capacity)
            , callbacks(std::move(cbs))
        {
        }

        void assert_on_io() const
        {
            assert(io.stopped() || io.get_executor().running_in_this_thread());
        }

        std::size_t effective_max_message() const
        {
            return max_message > 0 ? max_message : 64 * 1024 * 1024;
        }

        void fail_protocol(const std::string& message, std::uint16_t close_code)
        {
            if (closed.exchange(true))
            {
                return;
            }
            open.store(false);
            if (callbacks.on_error)
            {
                try
                {
                    callbacks.on_error("protocol_error", message);
                }
                catch (...)
                {
                }
            }
            close_started.store(true);
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                write_queue.clear();
            }
            auto frame = std::make_shared<OutgoingFrame>(encode_frame(0x8, close_payload(close_code, message), true, is_client));
            if (!writing && stream && stream->is_open())
            {
                writing = true;
                auto self = shared_from_this();
                stream->async_write(
                    std::array<asio::const_buffer, 2>{ asio::buffer(frame->header), asio::buffer(frame->payload) },
                    [self, frame](const asio::error_code&, std::size_t) {
                        self->writing = false;
                        if (self->stream)
                        {
                            self->stream->close();
                        }
                        self->finish_close(true);
                    });
            }
            else
            {
                if (stream)
                {
                    stream->close();
                }
                finish_close(true);
            }
        }

        void finish_close(bool notify)
        {
            assert_on_io();
            if (close_notified)
            {
                return;
            }
            close_notified = true;
            open.store(false);
            closed.store(true);
            if (notify && callbacks.on_close)
            {
                try
                {
                    callbacks.on_close();
                }
                catch (...)
                {
                }
            }
        }

        void start(const std::string& selected_protocol, std::string initial_data)
        {
            assert_on_io();
            if (closed.load())
            {
                return;
            }
            protocol = selected_protocol;
            open.store(true);
            started = true;
            if (callbacks.on_open)
            {
                try
                {
                    callbacks.on_open();
                }
                catch (...)
                {
                }
            }
            if (!initial_data.empty())
            {
                read_buffer += std::move(initial_data);
            }
            if (!read_buffer.empty())
            {
                parse_frames();
            }
            if (!closed.load() && open.load())
            {
                start_read();
            }
        }

        void start_read()
        {
            if (closed.load() || !open.load() || reading)
            {
                return;
            }
            reading = true;
            auto self = shared_from_this();
            stream->async_read_some(asio::buffer(read_storage), [self](const asio::error_code& error, std::size_t bytes) {
                self->reading = false;
                if (self->closed.load())
                {
                    return;
                }
                if (error)
                {
                    if (error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::operation_aborted)
                    {
                        if (self->stream)
                        {
                            self->stream->close();
                        }
                        self->finish_close(!self->local_close.load());
                    }
                    else
                    {
                        if (self->stream)
                        {
                            self->stream->close();
                        }
                        self->finish_close(!self->local_close.load());
                    }
                    return;
                }
                self->read_buffer.append(self->read_storage.data(), bytes);
                self->parse_frames();
                if (!self->closed.load() && self->open.load() && !self->reading)
                {
                    self->start_read();
                }
            });
        }

        void parse_frames()
        {
            assert_on_io();
            std::size_t offset = 0;
            while (!closed.load() && read_buffer.size() - offset >= 2)
            {
                const unsigned char* data = reinterpret_cast<const unsigned char*>(read_buffer.data() + offset);
                std::size_t available = read_buffer.size() - offset;
                bool fin = (data[0] & 0x80) != 0;
                std::uint8_t rsv = data[0] & 0x70;
                std::uint8_t opcode = data[0] & 0x0F;
                bool masked = (data[1] & 0x80) != 0;
                std::uint64_t length = data[1] & 0x7F;
                std::size_t header_len = 2;
                if (rsv != 0)
                {
                    fail_protocol("reserved bits set", 1002);
                    return;
                }
                if (opcode > 0x0A || (opcode >= 0x3 && opcode <= 0x7) || (opcode >= 0xB && opcode <= 0xF))
                {
                    fail_protocol("invalid opcode", 1002);
                    return;
                }
                bool control = (opcode & 0x08) != 0;
                if (control && (!fin || length > 125))
                {
                    fail_protocol("invalid control frame", 1002);
                    return;
                }
                if (length == 126)
                {
                    if (available < 4)
                    {
                        break;
                    }
                    length = (static_cast<std::uint64_t>(data[2]) << 8) | data[3];
                    header_len = 4;
                    if (length < 126)
                    {
                        fail_protocol("non-minimal length", 1002);
                        return;
                    }
                }
                else if (length == 127)
                {
                    if (available < 10)
                    {
                        break;
                    }
                    if (data[2] & 0x80)
                    {
                        fail_protocol("invalid length", 1002);
                        return;
                    }
                    length = 0;
                    for (int i = 0; i < 8; ++i)
                    {
                        length = (length << 8) | data[2 + i];
                    }
                    header_len = 10;
                    if (length < 65536)
                    {
                        fail_protocol("non-minimal length", 1002);
                        return;
                    }
                }
                if (!is_client && !masked)
                {
                    fail_protocol("client frame not masked", 1002);
                    return;
                }
                if (is_client && masked)
                {
                    fail_protocol("server frame masked", 1002);
                    return;
                }
                if (opcode == 0x0 || opcode == 0x1 || opcode == 0x2)
                {
                    std::size_t pending_size = fragmented ? fragment_buffer.size() : 0;
                    if (length > effective_max_message() || pending_size + length > effective_max_message())
                    {
                        fail_protocol("message too large", 1009);
                        return;
                    }
                }
                if (masked)
                {
                    header_len += 4;
                }
                if (available < header_len + length)
                {
                    break;
                }
                std::string payload;
                payload.resize(static_cast<std::size_t>(length));
                if (length > 0)
                {
                    const char* source = read_buffer.data() + offset + header_len;
                    if (masked)
                    {
                        const unsigned char* key = data + header_len - 4;
                        for (std::size_t i = 0; i < payload.size(); ++i)
                        {
                            payload[i] = static_cast<char>(static_cast<unsigned char>(source[i]) ^ key[i % 4]);
                        }
                    }
                    else
                    {
                        std::memcpy(payload.data(), source, payload.size());
                    }
                }
                offset += header_len + static_cast<std::size_t>(length);
                handle_frame(fin, opcode, std::move(payload));
                if (closed.load())
                {
                    break;
                }
            }
            if (offset > 0)
            {
                read_buffer.erase(0, offset);
            }
        }

        void handle_frame(bool fin, std::uint8_t opcode, std::string payload)
        {
            if (opcode == 0x8)
            {
                handle_close_frame(payload);
                return;
            }
            if (opcode == 0x9)
            {
                enqueue_control(encode_frame(0xA, std::move(payload), true, is_client));
                return;
            }
            if (opcode == 0xA)
            {
                return;
            }
            if (opcode == 0x0)
            {
                if (!fragmented)
                {
                    fail_protocol("unexpected continuation", 1002);
                    return;
                }
                fragment_buffer += payload;
                if (fragment_buffer.size() > effective_max_message())
                {
                    fail_protocol("message too large", 1009);
                    return;
                }
                if (fin)
                {
                    std::string message = std::move(fragment_buffer);
                    std::uint8_t kind = fragment_opcode;
                    fragment_buffer.clear();
                    fragmented = false;
                    fragment_opcode = 0;
                    deliver_message(std::move(message), kind == 0x2);
                }
                return;
            }
            if (fragmented)
            {
                fail_protocol("new data frame while fragmented", 1002);
                return;
            }
            if (opcode == 0x1 || opcode == 0x2)
            {
                if (fin)
                {
                    deliver_message(std::move(payload), opcode == 0x2);
                }
                else
                {
                    fragmented = true;
                    fragment_opcode = opcode;
                    fragment_buffer = std::move(payload);
                }
                return;
            }
            fail_protocol("invalid opcode", 1002);
        }

        void deliver_message(std::string payload, bool binary)
        {
            if (!binary && !valid_utf8(payload))
            {
                fail_protocol("invalid utf-8", 1007);
                return;
            }
            if (callbacks.on_message)
            {
                try
                {
                    callbacks.on_message(std::move(payload), binary);
                }
                catch (...)
                {
                }
            }
        }

        void handle_close_frame(const std::string& payload)
        {
            if (closed.load())
            {
                return;
            }
            if (payload.size() == 1)
            {
                fail_protocol("invalid close payload", 1002);
                return;
            }
            std::uint16_t code = 1000;
            std::string reason;
            bool has_code = false;
            if (payload.size() >= 2)
            {
                has_code = true;
                code = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8) | static_cast<unsigned char>(payload[1]));
                reason = payload.substr(2);
                if (!valid_close_code(code))
                {
                    fail_protocol("invalid close code", 1002);
                    return;
                }
                if (!valid_utf8(reason))
                {
                    fail_protocol("invalid close reason", 1007);
                    return;
                }
            }
            if (closed.exchange(true))
            {
                return;
            }
            open.store(false);
            close_started.store(true);
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                write_queue.clear();
            }
            std::uint16_t echo_code = has_code ? code : 1000;
            auto frame = std::make_shared<OutgoingFrame>(encode_frame(0x8, close_payload(echo_code, reason), true, is_client));
            if (!writing && stream && stream->is_open())
            {
                writing = true;
                auto self = shared_from_this();
                stream->async_write(
                    std::array<asio::const_buffer, 2>{ asio::buffer(frame->header), asio::buffer(frame->payload) },
                    [self, frame](const asio::error_code&, std::size_t) {
                        self->writing = false;
                        if (self->stream)
                        {
                            self->stream->close();
                        }
                        self->finish_close(true);
                    });
            }
            else
            {
                if (stream)
                {
                    stream->close();
                }
                finish_close(true);
            }
        }

        void enqueue_control(OutgoingFrame frame)
        {
            bool post = false;
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                if (closed.load())
                {
                    return;
                }
                write_queue.push_front(std::move(frame));
                post = !writing;
            }
            if (post)
            {
                if (io.get_executor().running_in_this_thread())
                {
                    begin_write();
                }
                else
                {
                    auto self = shared_from_this();
                    asio::post(io, [self]() { self->begin_write(); });
                }
            }
        }

        void begin_write()
        {
            assert_on_io();
            if (closed.load() || writing)
            {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                if (write_queue.empty())
                {
                    return;
                }
                active_frame = std::move(write_queue.front());
                write_queue.pop_front();
            }
            writing = true;
            auto self = shared_from_this();
            stream->async_write(
                std::array<asio::const_buffer, 2>{ asio::buffer(active_frame.header), asio::buffer(active_frame.payload) },
                [self](const asio::error_code& error, std::size_t) {
                    self->writing = false;
                    if (self->closed.load())
                    {
                        if (self->stream)
                        {
                            self->stream->close();
                        }
                        self->finish_close(false);
                        return;
                    }
                    if (error)
                    {
                        if (self->stream)
                        {
                            self->stream->close();
                        }
                        self->finish_close(!self->local_close.load());
                        return;
                    }
                    self->begin_write();
                });
        }

        WsSendResult send(std::string data, bool binary)
        {
            if (!open.load() || closed.load() || close_started.load())
            {
                return WsSendResult::closed;
            }
            OutgoingFrame frame = encode_frame(binary ? 0x2 : 0x1, std::move(data), true, is_client);
            bool post = false;
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                if (!open.load() || closed.load() || close_started.load())
                {
                    return WsSendResult::closed;
                }
                if (write_queue.size() + (writing.load() ? 1 : 0) >= send_queue_capacity)
                {
                    return WsSendResult::queue_full;
                }
                write_queue.push_back(std::move(frame));
                post = !writing;
            }
            if (post)
            {
                if (io.get_executor().running_in_this_thread())
                {
                    begin_write();
                }
                else
                {
                    auto self = shared_from_this();
                    asio::post(io, [self]() { self->begin_write(); });
                }
            }
            return WsSendResult::ok;
        }

        void close_local()
        {
            if (closed.exchange(true))
            {
                return;
            }
            local_close.store(true);
            open.store(false);
            close_started.store(true);
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                write_queue.clear();
            }
            if (stream)
            {
                stream->close();
            }
            finish_close(false);
        }

        void request_close()
        {
            if (closed.exchange(true))
            {
                return;
            }
            local_close.store(true);
            open.store(false);
            close_started.store(true);
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                write_queue.clear();
            }
            auto self = shared_from_this();
            asio::post(io, [self]() {
                self->assert_on_io();
                if (self->stream)
                {
                    self->stream->close();
                }
                self->finish_close(false);
            });
        }
    };

    WsConnection::WsConnection(
        std::shared_ptr<SocketStream> stream, bool is_client, std::size_t max_message, std::size_t send_queue_capacity, WsCallbacks callbacks)
        : impl_(std::make_shared<Impl>(std::move(stream), is_client, max_message, send_queue_capacity, std::move(callbacks)))
    {
    }

    WsConnection::~WsConnection()
    {
        if (impl_)
        {
            impl_->request_close();
        }
    }

    void WsConnection::start(const std::string& protocol, std::string initial_data)
    {
        impl_->start(protocol, std::move(initial_data));
    }

    WsSendResult WsConnection::send(std::string data, bool binary)
    {
        return impl_->send(std::move(data), binary);
    }

    void WsConnection::close()
    {
        impl_->request_close();
    }

    bool WsConnection::is_open() const
    {
        return impl_->open.load() && !impl_->closed.load();
    }

    std::string WsConnection::protocol() const
    {
        return impl_->protocol;
    }

    struct WsClient::Impl : std::enable_shared_from_this<WsClient::Impl>
    {
        asio::io_context& io;
        WsClientOptions options;
        ParsedHttpUrl parsed;
        bool parsed_ok = false;
        asio::ip::tcp::resolver resolver;
        asio::steady_timer timer;
        std::shared_ptr<asio::ip::tcp::socket> tcp_socket;
        std::shared_ptr<SocketStream> stream;
        std::shared_ptr<WsConnection> connection;
        std::string key;
        std::string response_buffer;
        std::array<char, 4096> read_buffer{};
        std::atomic<bool> cancelled{ false };
        bool finished = false;
        std::function<void(std::shared_ptr<WsConnection>)> on_ready;
        std::function<void(const std::string&, const std::string&)> on_error;

        Impl(asio::io_context& context, WsClientOptions opts)
            : io(context)
            , options(std::move(opts))
            , resolver(context)
            , timer(context)
        {
        }

        void fail(const std::string& code, const std::string& message)
        {
            if (cancelled || finished)
            {
                return;
            }
            finished = true;
            asio::error_code ec;
            timer.cancel();
            if (stream)
            {
                stream->close();
            }
            if (tcp_socket)
            {
                tcp_socket->close(ec);
            }
            if (on_error)
            {
                try
                {
                    on_error(code, message);
                }
                catch (...)
                {
                }
            }
        }

        void start_connect(
            std::function<void(std::shared_ptr<WsConnection>)> ready, std::function<void(const std::string&, const std::string&)> error)
        {
            on_ready = std::move(ready);
            on_error = std::move(error);
            parsed_ok = parse_http_url(options.url, parsed) && (parsed.scheme == "ws" || parsed.scheme == "wss");
            if (!parsed_ok)
            {
                fail("invalid_argument", "invalid websocket url");
                return;
            }
#if !SELENITE_ENABLE_TLS
            if (parsed.scheme == "wss")
            {
                fail("tls_unavailable", "wss requires a build with TLS support");
                return;
            }
#endif
            if (options.timeout_ms > 0)
            {
                timer.expires_after(std::chrono::milliseconds(options.timeout_ms));
                auto self = shared_from_this();
                timer.async_wait([self](const asio::error_code& ec) {
                    if (!ec)
                    {
                        self->fail("timeout", "operation timed out");
                    }
                });
            }
            auto self = shared_from_this();
            resolver.async_resolve(
                parsed.host, std::to_string(parsed.port), [self](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                    if (self->cancelled || self->finished)
                    {
                        return;
                    }
                    if (ec)
                    {
                        self->fail(map_error_code(ec, false), ec.message());
                        return;
                    }
                    self->tcp_socket = std::make_shared<asio::ip::tcp::socket>(self->io);
                    asio::async_connect(*self->tcp_socket, results, [self](const asio::error_code& connect_error, const asio::ip::tcp::endpoint&) {
                        if (self->cancelled || self->finished)
                        {
                            return;
                        }
                        if (connect_error)
                        {
                            self->fail(map_error_code(connect_error, false), connect_error.message());
                            return;
                        }
                        self->on_tcp_connected();
                    });
                });
        }

        void on_tcp_connected()
        {
            asio::error_code ec;
            tcp_socket->set_option(asio::ip::tcp::no_delay(true), ec);
            bool tls = parsed.scheme == "wss";
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            if (tls)
            {
                std::string error_code;
                tls_context = make_client_tls_context(options.verify_tls, options.ca_pem, options.cert_pem, options.key_pem, error_code);
                if (!tls_context)
                {
                    fail("tls_error", "could not initialize tls context");
                    return;
                }
            }
#else
            (void)tls;
#endif
            std::string server_name = options.server_name.empty() ? parsed.host : options.server_name;
            stream = std::make_shared<SocketStream>(
                std::move(*tcp_socket),
#if SELENITE_ENABLE_TLS
                tls_context,
#endif
                true, options.verify_tls, server_name);
            tcp_socket.reset();
            auto self = shared_from_this();
            stream->async_handshake([self, tls](const asio::error_code& handshake_error) {
                if (self->cancelled || self->finished)
                {
                    return;
                }
                if (handshake_error)
                {
                    self->fail(map_error_code(handshake_error, tls), handshake_error.message());
                    return;
                }
                self->send_handshake();
            });
        }

        void send_handshake()
        {
            unsigned char random_bytes[16];
            for (int i = 0; i < 16; i += 8)
            {
                std::uint64_t value = random_u64();
                for (int j = 0; j < 8 && i + j < 16; ++j)
                {
                    random_bytes[i + j] = static_cast<unsigned char>((value >> (j * 8)) & 0xFF);
                }
            }
            key = base64_encode(random_bytes, 16);
            std::string request = "GET " + parsed.target + " HTTP/1.1\r\n";
            request += "Host: " + parsed.host;
            request += ":" + std::to_string(parsed.port);
            request += "\r\n";
            request += "Upgrade: websocket\r\n";
            request += "Connection: Upgrade\r\n";
            request += "Sec-WebSocket-Key: " + key + "\r\n";
            request += "Sec-WebSocket-Version: 13\r\n";
            for (const auto& header : options.headers)
            {
                request += header.first;
                request += ": ";
                request += header.second;
                request += "\r\n";
            }
            if (!options.subprotocols.empty())
            {
                request += "Sec-WebSocket-Protocol: ";
                for (std::size_t i = 0; i < options.subprotocols.size(); ++i)
                {
                    if (i > 0)
                    {
                        request += ", ";
                    }
                    request += options.subprotocols[i];
                }
                request += "\r\n";
            }
            request += "\r\n";
            auto frame = std::make_shared<std::string>(std::move(request));
            auto self = shared_from_this();
            stream->async_write(asio::buffer(*frame), [self, frame](const asio::error_code& error, std::size_t) {
                if (self->cancelled || self->finished)
                {
                    return;
                }
                if (error)
                {
                    self->fail(map_error_code(error, false), error.message());
                    return;
                }
                self->read_handshake_response();
            });
        }

        void read_handshake_response()
        {
            auto self = shared_from_this();
            stream->async_read_some(asio::buffer(read_buffer), [self](const asio::error_code& error, std::size_t bytes) {
                if (self->cancelled || self->finished)
                {
                    return;
                }
                if (error)
                {
                    self->fail(map_error_code(error, false), error.message());
                    return;
                }
                self->response_buffer.append(self->read_buffer.data(), bytes);
                std::size_t header_end = self->response_buffer.find("\r\n\r\n");
                if (header_end == std::string::npos)
                {
                    if (self->response_buffer.size() > 65536)
                    {
                        self->fail("protocol_error", "websocket handshake response too large");
                        return;
                    }
                    self->read_handshake_response();
                    return;
                }
                self->finish_handshake(header_end);
            });
        }

        void finish_handshake(std::size_t header_end)
        {
            std::string headers_text = response_buffer.substr(0, header_end);
            std::string leftover = response_buffer.substr(header_end + 4);
            std::vector<std::string> lines;
            std::size_t start = 0;
            while (start <= headers_text.size())
            {
                std::size_t pos = headers_text.find("\r\n", start);
                lines.push_back(headers_text.substr(start, pos == std::string::npos ? std::string::npos : pos - start));
                if (pos == std::string::npos)
                {
                    break;
                }
                start = pos + 2;
            }
            if (lines.empty())
            {
                fail("protocol_error", "invalid websocket handshake response");
                return;
            }
            std::string status_line = lines[0];
            std::size_t first_space = status_line.find(' ');
            if (first_space == std::string::npos || status_line.rfind("HTTP/", 0) != 0)
            {
                fail("protocol_error", "invalid websocket handshake status line");
                return;
            }
            int status = 0;
            {
                std::size_t pos = first_space + 1;
                while (pos < status_line.size() && status_line[pos] == ' ')
                {
                    ++pos;
                }
                std::size_t end = pos;
                while (end < status_line.size() && status_line[end] >= '0' && status_line[end] <= '9')
                {
                    ++end;
                }
                if (end == pos)
                {
                    fail("protocol_error", "invalid websocket handshake status");
                    return;
                }
                status = std::stoi(status_line.substr(pos, end - pos));
            }
            if (status != 101)
            {
                fail("http_error", "websocket upgrade rejected with status " + std::to_string(status));
                return;
            }
            std::string upgrade_value;
            std::string connection_value;
            std::string accept_value;
            std::string protocol_value;
            for (std::size_t i = 1; i < lines.size(); ++i)
            {
                if (lines[i].empty())
                {
                    continue;
                }
                std::size_t colon = lines[i].find(':');
                if (colon == std::string::npos)
                {
                    fail("protocol_error", "invalid websocket handshake header");
                    return;
                }
                std::string name = to_lower_ascii(trim_ws(lines[i].substr(0, colon)));
                std::string value = trim_ws(lines[i].substr(colon + 1));
                if (name == "upgrade")
                {
                    upgrade_value = value;
                }
                else if (name == "connection")
                {
                    connection_value = value;
                }
                else if (name == "sec-websocket-accept")
                {
                    accept_value = value;
                }
                else if (name == "sec-websocket-protocol")
                {
                    protocol_value = value;
                }
            }
            if (!ws_header_has_token(upgrade_value, "websocket") || !ws_header_has_token(connection_value, "upgrade"))
            {
                fail("protocol_error", "invalid websocket upgrade headers");
                return;
            }
            if (accept_value != ws_accept_key(key))
            {
                fail("protocol_error", "invalid websocket accept key");
                return;
            }
            if (!protocol_value.empty())
            {
                bool offered = false;
                for (const auto& item : options.subprotocols)
                {
                    if (item == protocol_value)
                    {
                        offered = true;
                        break;
                    }
                }
                if (!offered)
                {
                    fail("protocol_error", "server selected unrequested subprotocol");
                    return;
                }
            }
            finished = true;
            asio::error_code ec;
            timer.cancel();
            if (cancelled)
            {
                return;
            }
            connection = std::make_shared<WsConnection>(stream, true, options.max_message, options.send_queue_capacity, options.callbacks);
            if (on_ready)
            {
                try
                {
                    on_ready(connection);
                }
                catch (...)
                {
                }
            }
            connection->start(protocol_value, std::move(leftover));
        }

        void cancel()
        {
            if (cancelled.exchange(true))
            {
                return;
            }
            if (io.stopped())
            {
                asio::error_code ec;
                timer.cancel();
                if (stream)
                {
                    stream->close();
                }
                if (tcp_socket)
                {
                    tcp_socket->close(ec);
                }
                if (connection)
                {
                    connection->close();
                }
                return;
            }
            auto self = shared_from_this();
            asio::post(io, [self]() {
                asio::error_code ignored;
                self->timer.cancel();
                if (self->stream)
                {
                    self->stream->close();
                }
                if (self->tcp_socket)
                {
                    self->tcp_socket->close(ignored);
                }
                if (self->connection)
                {
                    self->connection->close();
                }
            });
        }
    };

    WsClient::WsClient(asio::io_context& io, WsClientOptions options)
        : impl_(std::make_shared<Impl>(io, std::move(options)))
    {
    }

    WsClient::~WsClient()
    {
        cancel();
    }

    void WsClient::connect(
        std::function<void(std::shared_ptr<WsConnection>)> on_ready, std::function<void(const std::string&, const std::string&)> on_error)
    {
        auto self = impl_;
        asio::post(impl_->io, [self, on_ready = std::move(on_ready), on_error = std::move(on_error)]() mutable {
            self->start_connect(std::move(on_ready), std::move(on_error));
        });
    }

    void WsClient::cancel()
    {
        impl_->cancel();
    }
} // namespace selenite
