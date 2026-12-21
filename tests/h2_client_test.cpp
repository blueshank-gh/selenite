#include "selenite_http_server.hpp"
#include "selenite_io_pool.hpp"

#include <asio.hpp>
#include <asio/ssl.hpp>

#if defined(_MSC_VER) && !defined(NGHTTP2_NO_SSIZE_T)
    #include <BaseTsd.h>
    #ifndef _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
        #define _SSIZE_T_DEFINED
    #endif
#endif

#include <nghttp2/nghttp2.h>
#include <openssl/ssl.h>

#if NGHTTP2_VERSION_NUM >= 0x013c00
using NgHttp2Size = nghttp2_ssize;
#else
using NgHttp2Size = ssize_t;
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    using HeaderList = std::vector<std::pair<std::string, std::string>>;

    struct H2Response
    {
        int status = 0;
        HeaderList headers;
        std::string body;
        bool closed = false;
        std::uint32_t error_code = 0;
    };

    struct RequestBody
    {
        std::string body;
        std::size_t offset = 0;
    };

    class H2Client
    {
    public:
        explicit H2Client(const std::string& cert_file, bool manual_flow_control = false, int initial_window_size = -1)
            : ctx_(asio::ssl::context::tls_client)
            , manual_flow_control_(manual_flow_control)
            , initial_window_size_(initial_window_size)
        {
            (void)cert_file;
            ctx_.set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            ctx_.set_verify_mode(asio::ssl::verify_none);
            std::string wire;
            wire.push_back(static_cast<char>(2));
            wire.append("h2");
            SSL_CTX_set_alpn_protos(
                ctx_.native_handle(), reinterpret_cast<const unsigned char*>(wire.data()), static_cast<unsigned int>(wire.size()));
            work_ = std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(asio::make_work_guard(io_));
            thread_ = std::thread([this]() { io_.run(); });
        }

        ~H2Client()
        {
            io_.stop();
            if (thread_.joinable())
            {
                thread_.join();
            }
            if (session_)
            {
                nghttp2_session_del(session_);
                session_ = nullptr;
            }
        }

        bool connect(std::uint16_t port)
        {
            auto promise = std::make_shared<std::promise<bool>>();
            auto future = promise->get_future();
            asio::post(io_, [this, port, promise]() {
                stream_ = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(io_, ctx_);
                asio::ip::tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), port);
                stream_->next_layer().async_connect(endpoint, [this, promise](const asio::error_code& ec) {
                    if (ec)
                    {
                        promise->set_value(false);
                        return;
                    }
                    asio::error_code ignored;
                    stream_->next_layer().set_option(asio::ip::tcp::no_delay(true), ignored);
                    stream_->async_handshake(asio::ssl::stream_base::client, [this, promise](const asio::error_code& handshake_error) {
                        if (handshake_error)
                        {
                            promise->set_value(false);
                            return;
                        }
                        const unsigned char* selected = nullptr;
                        unsigned int selected_len = 0;
                        SSL_get0_alpn_selected(stream_->native_handle(), &selected, &selected_len);
                        if (!selected || selected_len != 2 || selected[0] != 'h' || selected[1] != '2')
                        {
                            promise->set_value(false);
                            return;
                        }
                        if (!init_session())
                        {
                            promise->set_value(false);
                            return;
                        }
                        start_read_locked();
                        flush_session_locked();
                        promise->set_value(true);
                    });
                });
            });
            return future.get();
        }

        std::int32_t request(const std::string& method, const std::string& path, const HeaderList& extra_headers, const std::string& body)
        {
            auto promise = std::make_shared<std::promise<std::int32_t>>();
            auto future = promise->get_future();
            asio::post(io_, [this, method, path, extra_headers, body, promise]() {
                if (!session_ || closed_)
                {
                    promise->set_value(-1);
                    return;
                }
                HeaderList headers;
                headers.emplace_back(":method", method);
                headers.emplace_back(":scheme", "https");
                headers.emplace_back(":path", path);
                headers.emplace_back(":authority", "127.0.0.1:" + std::to_string(port_));
                for (const auto& header : extra_headers)
                {
                    headers.push_back(header);
                }
                std::vector<nghttp2_nv> nva;
                nva.reserve(headers.size());
                for (const auto& header : headers)
                {
                    nghttp2_nv nv{};
                    nv.name = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(header.first.data()));
                    nv.namelen = header.first.size();
                    nv.value = const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(header.second.data()));
                    nv.valuelen = header.second.size();
                    nv.flags = NGHTTP2_NV_FLAG_NONE;
                    nva.push_back(nv);
                }
                auto request_body = std::make_shared<RequestBody>();
                request_body->body = body;
#if NGHTTP2_VERSION_NUM >= 0x013c00
                nghttp2_data_provider2 provider{};
#else
                nghttp2_data_provider provider{};
#endif
                provider.source.ptr = request_body.get();
                provider.read_callback = &H2Client::request_body_read_callback;
#if NGHTTP2_VERSION_NUM >= 0x013c00
                const nghttp2_data_provider2* provider_ptr = body.empty() ? nullptr : &provider;
                std::int32_t stream_id = nghttp2_submit_request2(session_, nullptr, nva.data(), nva.size(), provider_ptr, nullptr);
#else
                const nghttp2_data_provider* provider_ptr = body.empty() ? nullptr : &provider;
                std::int32_t stream_id = nghttp2_submit_request(session_, nullptr, nva.data(), nva.size(), provider_ptr, nullptr);
#endif
                if (stream_id < 0)
                {
                    promise->set_value(stream_id);
                    return;
                }
                request_bodies_[stream_id] = request_body;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    responses_[stream_id];
                }
                flush_session_locked();
                promise->set_value(stream_id);
            });
            return future.get();
        }

        void reset_stream(std::int32_t stream_id)
        {
            auto promise = std::make_shared<std::promise<void>>();
            auto future = promise->get_future();
            asio::post(io_, [this, stream_id, promise]() {
                if (session_)
                {
                    nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
                    flush_session_locked();
                }
                promise->set_value();
            });
            future.wait();
        }

        bool wait_closed(std::int32_t stream_id, H2Response& out, int timeout_ms)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            bool ready = cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
                auto it = responses_.find(stream_id);
                return it != responses_.end() && it->second.closed;
            });
            if (!ready)
            {
                return false;
            }
            out = responses_[stream_id];
            return true;
        }

        bool wait_headers(std::int32_t stream_id, int timeout_ms)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
                auto it = responses_.find(stream_id);
                return it != responses_.end() && it->second.status != 0;
            });
        }

        std::int32_t port() const
        {
            return port_;
        }

        void set_port(std::uint16_t port)
        {
            port_ = port;
        }

        bool wait_remote_setting(nghttp2_settings_id id, std::uint32_t& value, int timeout_ms)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() { return settings_received_; }))
            {
                return false;
            }
            auto it = remote_settings_.find(static_cast<int>(id));
            if (it == remote_settings_.end())
            {
                return false;
            }
            value = it->second;
            return true;
        }

        bool wait_remote_setting_value(nghttp2_settings_id id, std::uint32_t expected, int timeout_ms)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
                auto it = remote_settings_.find(static_cast<int>(id));
                return it != remote_settings_.end() && it->second == expected;
            });
        }

        bool wait_goaway(std::uint32_t& last_stream_id, std::uint32_t& error_code, int timeout_ms)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() { return goaway_received_; }))
            {
                return false;
            }
            last_stream_id = goaway_last_stream_id_;
            error_code = goaway_error_code_;
            return true;
        }

        bool wait_disconnected(int timeout_ms)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() { return closed_.load(); });
        }

        bool is_closed() const
        {
            return closed_;
        }

        std::size_t response_body_size(std::int32_t stream_id)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = responses_.find(stream_id);
            return it == responses_.end() ? 0 : it->second.body.size();
        }

        bool consume_pending(std::int32_t stream_id, std::size_t max_bytes, std::size_t& consumed)
        {
            auto promise = std::make_shared<std::promise<std::size_t>>();
            auto future = promise->get_future();
            asio::post(io_, [this, stream_id, max_bytes, promise]() {
                std::size_t amount = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto it = unconsumed_.find(stream_id);
                    if (it != unconsumed_.end())
                    {
                        amount = std::min(max_bytes, it->second);
                        it->second -= amount;
                    }
                }
                if (amount > 0 && session_ && !closed_)
                {
                    nghttp2_session_consume(session_, stream_id, amount);
                    flush_session_locked();
                }
                promise->set_value(amount);
            });
            consumed = future.get();
            return consumed > 0;
        }

        bool update_initial_window_size(std::uint32_t window_size)
        {
            auto promise = std::make_shared<std::promise<bool>>();
            auto future = promise->get_future();
            asio::post(io_, [this, window_size, promise]() {
                if (!session_ || closed_)
                {
                    promise->set_value(false);
                    return;
                }
                nghttp2_settings_entry entry{};
                entry.settings_id = NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE;
                entry.value = window_size;
                int rv = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, &entry, 1);
                if (rv == 0)
                {
                    flush_session_locked();
                }
                promise->set_value(rv == 0);
            });
            return future.get();
        }

        void close()
        {
            auto promise = std::make_shared<std::promise<void>>();
            auto future = promise->get_future();
            asio::post(io_, [this, promise]() {
                close_locked();
                promise->set_value();
            });
            future.get();
        }

        bool send_raw_bytes(const std::string& data)
        {
            auto promise = std::make_shared<std::promise<bool>>();
            auto future = promise->get_future();
            asio::post(io_, [this, data, promise]() {
                if (!stream_ || closed_)
                {
                    promise->set_value(false);
                    return;
                }
                auto buffer = std::make_shared<std::string>(data);
                asio::async_write(*stream_, asio::buffer(*buffer), [this, buffer, promise](const asio::error_code& ec, std::size_t) {
                    if (ec)
                    {
                        close_locked();
                    }
                    promise->set_value(!ec);
                });
            });
            return future.get();
        }

    private:
        bool init_session()
        {
            nghttp2_session_callbacks* callbacks = nullptr;
            if (nghttp2_session_callbacks_new(&callbacks) != 0)
            {
                return false;
            }
#if NGHTTP2_VERSION_NUM >= 0x013c00
            nghttp2_session_callbacks_set_send_callback2(callbacks, &H2Client::send_callback);
#else
            nghttp2_session_callbacks_set_send_callback(callbacks, &H2Client::send_callback);
#endif
            nghttp2_session_callbacks_set_on_header_callback(callbacks, &H2Client::on_header_callback);
            nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, &H2Client::on_data_callback);
            nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, &H2Client::on_stream_close_callback);
            nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, &H2Client::on_frame_recv_callback);
            nghttp2_option* option = nullptr;
            nghttp2_option_new(&option);
            if (option && manual_flow_control_)
            {
                nghttp2_option_set_no_auto_window_update(option, 1);
            }
            int rv = nghttp2_session_client_new2(&session_, callbacks, this, option);
            if (option)
            {
                nghttp2_option_del(option);
            }
            nghttp2_session_callbacks_del(callbacks);
            if (rv != 0)
            {
                session_ = nullptr;
                return false;
            }
            std::vector<nghttp2_settings_entry> settings;
            if (initial_window_size_ >= 0)
            {
                nghttp2_settings_entry entry{};
                entry.settings_id = NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE;
                entry.value = static_cast<std::uint32_t>(initial_window_size_);
                settings.push_back(entry);
            }
            rv = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, settings.data(), settings.size());
            return rv == 0;
        }

        static int on_frame_recv_callback(nghttp2_session*, const nghttp2_frame* frame, void* user_data)
        {
            auto* self = static_cast<H2Client*>(user_data);
            if (frame->hd.type == NGHTTP2_SETTINGS && (frame->hd.flags & NGHTTP2_FLAG_ACK) == 0)
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                for (std::uint32_t i = 0; i < frame->settings.niv; ++i)
                {
                    self->remote_settings_[static_cast<int>(frame->settings.iv[i].settings_id)] = frame->settings.iv[i].value;
                }
                self->settings_received_ = true;
                self->cv_.notify_all();
            }
            else if (frame->hd.type == NGHTTP2_GOAWAY)
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                self->goaway_last_stream_id_ = static_cast<std::uint32_t>(frame->goaway.last_stream_id);
                self->goaway_error_code_ = frame->goaway.error_code;
                self->goaway_received_ = true;
                self->cv_.notify_all();
            }
            return 0;
        }

        static NgHttp2Size send_callback(nghttp2_session*, const std::uint8_t* data, std::size_t length, int, void* user_data)
        {
            auto* self = static_cast<H2Client*>(user_data);
            self->out_buffer_.append(reinterpret_cast<const char*>(data), length);
            return static_cast<NgHttp2Size>(length);
        }

        static NgHttp2Size request_body_read_callback(
            nghttp2_session*, std::int32_t, std::uint8_t* buf, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source* source, void*)
        {
            auto* data = static_cast<RequestBody*>(source->ptr);
            if (!data)
            {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                return 0;
            }
            std::size_t remaining = data->body.size() - data->offset;
            std::size_t take = std::min(remaining, length);
            if (take > 0)
            {
                std::memcpy(buf, data->body.data() + data->offset, take);
                data->offset += take;
            }
            if (data->offset >= data->body.size())
            {
                *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            }
            return static_cast<NgHttp2Size>(take);
        }

        static int on_header_callback(
            nghttp2_session*, const nghttp2_frame* frame, const std::uint8_t* name, std::size_t namelen, const std::uint8_t* value,
            std::size_t valuelen, std::uint8_t, void* user_data)
        {
            auto* self = static_cast<H2Client*>(user_data);
            std::string header_name(reinterpret_cast<const char*>(name), namelen);
            std::string header_value(reinterpret_cast<const char*>(value), valuelen);
            std::lock_guard<std::mutex> lock(self->mutex_);
            auto& response = self->responses_[frame->hd.stream_id];
            if (header_name == ":status")
            {
                try
                {
                    response.status = std::stoi(header_value);
                }
                catch (...)
                {
                    response.status = 0;
                }
            }
            else
            {
                response.headers.emplace_back(std::move(header_name), std::move(header_value));
            }
            self->cv_.notify_all();
            return 0;
        }

        static int on_data_callback(
            nghttp2_session*, std::uint8_t, std::int32_t stream_id, const std::uint8_t* data, std::size_t len, void* user_data)
        {
            auto* self = static_cast<H2Client*>(user_data);
            std::lock_guard<std::mutex> lock(self->mutex_);
            self->responses_[stream_id].body.append(reinterpret_cast<const char*>(data), len);
            if (self->manual_flow_control_)
            {
                self->unconsumed_[stream_id] += len;
            }
            self->cv_.notify_all();
            return 0;
        }

        static int on_stream_close_callback(nghttp2_session*, std::int32_t stream_id, std::uint32_t error_code, void* user_data)
        {
            auto* self = static_cast<H2Client*>(user_data);
            self->request_bodies_.erase(stream_id);
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                auto& response = self->responses_[stream_id];
                response.closed = true;
                response.error_code = error_code;
                self->cv_.notify_all();
            }
            return 0;
        }

        void start_read_locked()
        {
            if (!stream_ || closed_)
            {
                return;
            }
            stream_->async_read_some(asio::buffer(read_buffer_), [this](const asio::error_code& ec, std::size_t bytes) {
                if (ec || bytes == 0)
                {
                    close_locked();
                    return;
                }
                if (session_)
                {
#if NGHTTP2_VERSION_NUM >= 0x013c00
                    nghttp2_ssize rv = nghttp2_session_mem_recv2(session_, reinterpret_cast<const std::uint8_t*>(read_buffer_.data()), bytes);
#else
                    NgHttp2Size rv = nghttp2_session_mem_recv(session_, reinterpret_cast<const std::uint8_t*>(read_buffer_.data()), bytes);
#endif
                    if (rv < 0)
                    {
                        close_locked();
                        return;
                    }
                    flush_session_locked();
                }
                start_read_locked();
            });
        }

        void flush_session_locked()
        {
            if (!session_ || closed_)
            {
                return;
            }
            int rv = nghttp2_session_send(session_);
            if (rv != 0)
            {
                close_locked();
                return;
            }
            start_write_locked();
        }

        void start_write_locked()
        {
            if (!stream_ || closed_ || writing_ || out_buffer_.empty())
            {
                return;
            }
            writing_ = true;
            asio::async_write(*stream_, asio::buffer(out_buffer_), [this](const asio::error_code& ec, std::size_t bytes) {
                writing_ = false;
                if (ec)
                {
                    close_locked();
                    return;
                }
                out_buffer_.erase(0, bytes);
                if (!out_buffer_.empty())
                {
                    start_write_locked();
                }
            });
        }

        void close_locked()
        {
            if (closed_)
            {
                return;
            }
            closed_ = true;
            if (stream_)
            {
                asio::error_code ec;
                stream_->lowest_layer().close(ec);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& entry : responses_)
                {
                    entry.second.closed = true;
                }
                cv_.notify_all();
            }
        }

        asio::io_context io_;
        asio::ssl::context ctx_;
        std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> stream_;
        std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work_;
        std::thread thread_;
        nghttp2_session* session_ = nullptr;
        std::array<char, 16384> read_buffer_{};
        std::string out_buffer_;
        bool writing_ = false;
        std::atomic<bool> closed_{ false };
        bool manual_flow_control_ = false;
        int initial_window_size_ = -1;
        std::uint16_t port_ = 0;
        std::map<std::int32_t, std::shared_ptr<RequestBody>> request_bodies_;
        std::mutex mutex_;
        std::condition_variable cv_;
        std::map<std::int32_t, H2Response> responses_;
        std::map<std::int32_t, std::size_t> unconsumed_;
        std::map<int, std::uint32_t> remote_settings_;
        bool settings_received_ = false;
        bool goaway_received_ = false;
        std::uint32_t goaway_last_stream_id_ = 0;
        std::uint32_t goaway_error_code_ = 0;
    };

    struct RawFrame
    {
        std::uint8_t type = 0;
        std::uint8_t flags = 0;
        std::uint32_t stream_id = 0;
        std::string payload;
    };

    struct ReadOutcome
    {
        bool ok = false;
        bool closed = false;
        std::string data;
    };

    class RawTlsClient
    {
    public:
        RawTlsClient()
            : ctx_(asio::ssl::context::tls_client)
        {
            ctx_.set_options(
                asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1
                | asio::ssl::context::no_tlsv1_1);
            ctx_.set_verify_mode(asio::ssl::verify_none);
            std::string wire;
            wire.push_back(static_cast<char>(2));
            wire.append("h2");
            SSL_CTX_set_alpn_protos(
                ctx_.native_handle(), reinterpret_cast<const unsigned char*>(wire.data()), static_cast<unsigned int>(wire.size()));
            work_ = std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(asio::make_work_guard(io_));
            thread_ = std::thread([this]() { io_.run(); });
        }

        ~RawTlsClient()
        {
            io_.stop();
            if (thread_.joinable())
            {
                thread_.join();
            }
        }

        bool connect(std::uint16_t port)
        {
            auto promise = std::make_shared<std::promise<bool>>();
            auto future = promise->get_future();
            asio::post(io_, [this, port, promise]() {
                stream_ = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(io_, ctx_);
                asio::ip::tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), port);
                stream_->next_layer().async_connect(endpoint, [this, promise](const asio::error_code& ec) {
                    if (ec)
                    {
                        promise->set_value(false);
                        return;
                    }
                    stream_->async_handshake(asio::ssl::stream_base::client, [this, promise](const asio::error_code& handshake_error) {
                        if (handshake_error)
                        {
                            promise->set_value(false);
                            return;
                        }
                        const unsigned char* selected = nullptr;
                        unsigned int selected_len = 0;
                        SSL_get0_alpn_selected(stream_->native_handle(), &selected, &selected_len);
                        promise->set_value(selected != nullptr && selected_len == 2 && selected[0] == 'h' && selected[1] == '2');
                    });
                });
            });
            return future.get();
        }

        bool send(const std::string& data)
        {
            auto promise = std::make_shared<std::promise<bool>>();
            auto future = promise->get_future();
            asio::post(io_, [this, data, promise]() {
                if (!stream_)
                {
                    promise->set_value(false);
                    return;
                }
                auto buffer = std::make_shared<std::string>(data);
                asio::async_write(*stream_, asio::buffer(*buffer), [this, buffer, promise](const asio::error_code& ec, std::size_t) {
                    if (ec)
                    {
                        asio::error_code ignored;
                        stream_->lowest_layer().close(ignored);
                        closed_ = true;
                    }
                    promise->set_value(!ec);
                });
            });
            return future.get();
        }

        bool read_exact(std::size_t size, std::string& out, int timeout_ms)
        {
            if (closed_)
            {
                return false;
            }
            auto promise = std::make_shared<std::promise<ReadOutcome>>();
            auto future = promise->get_future();
            asio::post(io_, [this, size, timeout_ms, promise]() {
                auto buffer = std::make_shared<std::string>(size, '\0');
                auto total = std::make_shared<std::size_t>(0);
                auto done = std::make_shared<bool>(false);
                auto timer = std::make_shared<asio::steady_timer>(io_);
                auto read_loop = std::make_shared<std::function<void()>>();
                std::weak_ptr<std::function<void()>> weak_loop = read_loop;
                auto finish = [this, buffer, done, timer, promise](bool ok, bool closed) {
                    if (*done)
                    {
                        return;
                    }
                    *done = true;
                    timer->cancel();
                    ReadOutcome outcome;
                    outcome.ok = ok;
                    outcome.closed = closed;
                    if (ok)
                    {
                        outcome.data = *buffer;
                    }
                    promise->set_value(std::move(outcome));
                };
                timer->expires_after(std::chrono::milliseconds(timeout_ms));
                timer->async_wait([this, done, finish](const asio::error_code& ec) {
                    if (!ec && !*done)
                    {
                        finish(false, false);
                        if (stream_)
                        {
                            asio::error_code ignored;
                            stream_->lowest_layer().close(ignored);
                        }
                    }
                });
                *read_loop = [this, size, buffer, total, done, weak_loop, finish]() {
                    auto keep_loop = weak_loop.lock();
                    if (!keep_loop)
                    {
                        return;
                    }
                    stream_->async_read_some(
                        asio::buffer(buffer->data() + *total, size - *total),
                        [this, size, buffer, total, done, weak_loop, finish, keep_loop](const asio::error_code& ec, std::size_t bytes) {
                            if (*done)
                            {
                                return;
                            }
                            if (ec || bytes == 0)
                            {
                                finish(false, true);
                                return;
                            }
                            *total += bytes;
                            if (*total >= size)
                            {
                                finish(true, false);
                                return;
                            }
                            if (auto loop = weak_loop.lock())
                            {
                                (*loop)();
                            }
                        });
                };
                (*read_loop)();
            });
            ReadOutcome outcome = future.get();
            closed_ = closed_ || outcome.closed;
            if (outcome.ok)
            {
                out = std::move(outcome.data);
            }
            return outcome.ok;
        }

        bool read_frame(RawFrame& out, int timeout_ms)
        {
            std::string header;
            if (!read_exact(9, header, timeout_ms))
            {
                return false;
            }
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(header.data());
            std::uint32_t length = (static_cast<std::uint32_t>(bytes[0]) << 16) | (static_cast<std::uint32_t>(bytes[1]) << 8)
                | static_cast<std::uint32_t>(bytes[2]);
            out.type = bytes[3];
            out.flags = bytes[4];
            out.stream_id = (static_cast<std::uint32_t>(bytes[5] & 0x7f) << 24) | (static_cast<std::uint32_t>(bytes[6]) << 16)
                | (static_cast<std::uint32_t>(bytes[7]) << 8) | static_cast<std::uint32_t>(bytes[8]);
            out.payload.clear();
            if (length > 0 && !read_exact(length, out.payload, timeout_ms))
            {
                return false;
            }
            return true;
        }

        bool is_closed() const
        {
            return closed_;
        }

        void close()
        {
            auto promise = std::make_shared<std::promise<void>>();
            auto future = promise->get_future();
            asio::post(io_, [this, promise]() {
                if (stream_)
                {
                    asio::error_code ec;
                    stream_->lowest_layer().close(ec);
                }
                closed_ = true;
                promise->set_value();
            });
            future.wait();
        }

    private:
        asio::io_context io_;
        asio::ssl::context ctx_;
        std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> stream_;
        std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work_;
        std::thread thread_;
        bool closed_ = false;
    };

    std::string make_frame(std::uint8_t type, std::uint8_t flags, std::uint32_t stream_id, const std::string& payload)
    {
        std::string out;
        out.reserve(9 + payload.size());
        std::size_t length = payload.size();
        out.push_back(static_cast<char>((length >> 16) & 0xff));
        out.push_back(static_cast<char>((length >> 8) & 0xff));
        out.push_back(static_cast<char>(length & 0xff));
        out.push_back(static_cast<char>(type));
        out.push_back(static_cast<char>(flags));
        out.push_back(static_cast<char>((stream_id >> 24) & 0x7f));
        out.push_back(static_cast<char>((stream_id >> 16) & 0xff));
        out.push_back(static_cast<char>((stream_id >> 8) & 0xff));
        out.push_back(static_cast<char>(stream_id & 0xff));
        out.append(payload);
        return out;
    }

    void append_u32_be(std::string& out, std::uint32_t value)
    {
        out.push_back(static_cast<char>((value >> 24) & 0xff));
        out.push_back(static_cast<char>((value >> 16) & 0xff));
        out.push_back(static_cast<char>((value >> 8) & 0xff));
        out.push_back(static_cast<char>(value & 0xff));
    }

    void start_raw_tunnel_echo(std::shared_ptr<selenite::WsTransport> transport)
    {
        struct EchoState : std::enable_shared_from_this<EchoState>
        {
            std::shared_ptr<selenite::WsTransport> transport;
            std::array<char, 16384> buffer{};

            void start()
            {
                auto self = shared_from_this();
                transport->async_read_some(asio::buffer(buffer), [self](const asio::error_code& ec, std::size_t bytes) {
                    if (!ec && bytes > 0)
                    {
                        self->write(bytes);
                    }
                });
            }

            void write(std::size_t bytes)
            {
                auto self = shared_from_this();
                transport->async_write(asio::buffer(buffer.data(), bytes), [self](const asio::error_code& ec, std::size_t) {
                    if (!ec)
                    {
                        self->start();
                    }
                });
            }
        };

        auto state = std::make_shared<EchoState>();
        state->transport = std::move(transport);
        state->start();
    }

    void hpack_length(std::string& out, std::size_t value, int prefix_bits, std::uint8_t prefix_byte)
    {
        std::size_t max_prefix = (static_cast<std::size_t>(1) << prefix_bits) - 1;
        if (value < max_prefix)
        {
            out.push_back(static_cast<char>(prefix_byte | value));
            return;
        }
        out.push_back(static_cast<char>(prefix_byte | max_prefix));
        value -= max_prefix;
        while (value >= 128)
        {
            out.push_back(static_cast<char>((value & 0x7f) | 0x80));
            value >>= 7;
        }
        out.push_back(static_cast<char>(value & 0x7f));
    }

    std::string encode_headers(const HeaderList& headers)
    {
        std::string block;
        for (const auto& header : headers)
        {
            block.push_back('\0');
            hpack_length(block, header.first.size(), 7, 0x00);
            block.append(header.first);
            hpack_length(block, header.second.size(), 7, 0x00);
            block.append(header.second);
        }
        return block;
    }

    HeaderList decode_headers(const std::string& block)
    {
        HeaderList out;
        nghttp2_hd_inflater* inflater = nullptr;
        if (nghttp2_hd_inflate_new(&inflater) != 0)
        {
            return out;
        }
        const auto* data = reinterpret_cast<const std::uint8_t*>(block.data());
        std::size_t remaining = block.size();
        for (;;)
        {
            nghttp2_nv nv{};
            int flags = 0;
#if NGHTTP2_VERSION_NUM >= 0x013c00
            nghttp2_ssize rv = nghttp2_hd_inflate_hd3(inflater, &nv, &flags, data, remaining, 1);
#else
            NgHttp2Size rv = nghttp2_hd_inflate_hd2(inflater, &nv, &flags, data, remaining, 1);
#endif
            if (rv < 0)
            {
                break;
            }
            data += rv;
            remaining -= static_cast<std::size_t>(rv);
            if ((flags & NGHTTP2_HD_INFLATE_EMIT) != 0)
            {
                out.emplace_back(
                    std::string(reinterpret_cast<const char*>(nv.name), nv.namelen),
                    std::string(reinterpret_cast<const char*>(nv.value), nv.valuelen));
            }
            if ((flags & NGHTTP2_HD_INFLATE_FINAL) != 0)
            {
                nghttp2_hd_inflate_end_headers(inflater);
                break;
            }
            if (remaining == 0 && (flags & NGHTTP2_HD_INFLATE_EMIT) == 0)
            {
                break;
            }
        }
        nghttp2_hd_inflate_del(inflater);
        return out;
    }

    bool read_header_block(RawTlsClient& client, RawFrame& frame, std::string& block, int timeout_ms)
    {
        if (frame.type != NGHTTP2_HEADERS)
        {
            return false;
        }
        block = frame.payload;
        while ((frame.flags & NGHTTP2_FLAG_END_HEADERS) == 0)
        {
            if (!client.read_frame(frame, timeout_ms) || frame.type != NGHTTP2_CONTINUATION)
            {
                return false;
            }
            block += frame.payload;
        }
        return true;
    }

    struct RawResult
    {
        int kind = 0;
        std::uint32_t error_code = 0;
        int status = 0;
    };

    RawResult raw_exchange(std::uint16_t port, const HeaderList& headers, int timeout_ms)
    {
        RawResult result;
        RawTlsClient client;
        if (!client.connect(port))
        {
            result.kind = -1;
            return result;
        }
        static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        std::string payload(preface);
        payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
        HeaderList request_headers = headers;
        std::string block = encode_headers(request_headers);
        payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, block);
        if (!client.send(payload))
        {
            result.kind = 3;
            return result;
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            RawFrame frame;
            int remaining = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (remaining <= 0)
            {
                break;
            }
            if (!client.read_frame(frame, remaining))
            {
                if (client.is_closed())
                {
                    result.kind = 3;
                }
                else
                {
                    result.kind = 4;
                }
                return result;
            }
            if (frame.type == NGHTTP2_RST_STREAM)
            {
                result.kind = 1;
                if (frame.payload.size() >= 4)
                {
                    const auto* b = reinterpret_cast<const std::uint8_t*>(frame.payload.data());
                    result.error_code = (static_cast<std::uint32_t>(b[0]) << 24) | (static_cast<std::uint32_t>(b[1]) << 16)
                        | (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]);
                }
                return result;
            }
            if (frame.type == NGHTTP2_GOAWAY)
            {
                result.kind = 2;
                return result;
            }
            if (frame.type == NGHTTP2_HEADERS && frame.stream_id == 1)
            {
                std::string header_block;
                if (!read_header_block(client, frame, header_block, remaining))
                {
                    result.kind = 4;
                    return result;
                }
                HeaderList decoded = decode_headers(header_block);
                for (const auto& header : decoded)
                {
                    if (header.first == ":status")
                    {
                        try
                        {
                            result.status = std::stoi(header.second);
                        }
                        catch (...)
                        {
                            result.status = 0;
                        }
                    }
                }
                result.kind = 5;
                return result;
            }
        }
        result.kind = 4;
        return result;
    }

    std::string make_pattern_body(std::size_t size)
    {
        std::string body(size, '\0');
        for (std::size_t i = 0; i < size; ++i)
        {
            body[i] = static_cast<char>('a' + (i % 23));
        }
        return body;
    }

    struct SharedState
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool slow_dispatched = false;
        std::shared_ptr<selenite::HttpExchange> slow_exchange;
        std::vector<std::shared_ptr<selenite::HttpExchange>> slow_exchanges;
        int slow_dispatched_count = 0;
        bool wait_dispatched = false;
        int wait_dispatched_count = 0;
        int wait_close_calls = 0;
        int timeout_callback_calls = 0;
        int fast_dispatched_count = 0;
        int job_blocked_count = 0;
        int job_drain_callbacks = 0;
        int job_finished_count = 0;
        int job_close_callbacks = 0;
        std::size_t max_job_pending = 0;
        std::size_t max_job_blocked_pending = 0;
        bool ws_upgrade_failed = false;
        std::weak_ptr<selenite::HttpExchange> last_fast_exchange;
    };

    struct StreamWriteJob : std::enable_shared_from_this<StreamWriteJob>
    {
        std::shared_ptr<SharedState> state;
        std::weak_ptr<selenite::HttpExchange> exchange;
        std::string body;
        std::size_t chunk_size = 4096;
        std::size_t offset = 0;
        bool pumping = false;
        bool finished = false;

        void start(selenite::HttpHeaderList headers)
        {
            auto active = exchange.lock();
            if (!active)
            {
                finished = true;
                return;
            }
            active->set_close_callback([state = state]() {
                std::lock_guard<std::mutex> lock(state->mutex);
                ++state->job_close_callbacks;
                state->cv.notify_all();
            });
            if (!active->start_stream(200, headers))
            {
                finished = true;
                return;
            }
            pump();
        }

        void pump()
        {
            auto active = exchange.lock();
            if (finished || !active || active->is_closed())
            {
                finished = true;
                return;
            }
            if (pumping)
            {
                return;
            }
            pumping = true;
            while (offset < body.size())
            {
                std::size_t take = std::min(chunk_size, body.size() - offset);
                if (!active->write_chunk(body.substr(offset, take)))
                {
                    std::size_t pending = active->pending_write_bytes();
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        ++state->job_blocked_count;
                        state->max_job_pending = std::max(state->max_job_pending, pending);
                        state->max_job_blocked_pending = std::max(state->max_job_blocked_pending, pending);
                        state->cv.notify_all();
                    }
                    pumping = false;
                    auto self = shared_from_this();
                    active->set_drain_callback([self]() {
                        {
                            std::lock_guard<std::mutex> lock(self->state->mutex);
                            ++self->state->job_drain_callbacks;
                            self->state->cv.notify_all();
                        }
                        self->pump();
                    });
                    return;
                }
                offset += take;
            }
            if (offset >= body.size())
            {
                finished = true;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    std::size_t pending = active->pending_write_bytes();
                    state->max_job_pending = std::max(state->max_job_pending, pending);
                }
                active->finish_stream("");
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->job_finished_count;
                    state->cv.notify_all();
                }
            }
            pumping = false;
        }
    };

    std::shared_ptr<StreamWriteJob> start_stream_job(
        const std::shared_ptr<SharedState>& state, const std::shared_ptr<selenite::HttpExchange>& exchange, std::size_t total, std::size_t chunk_size,
        bool add_headers)
    {
        auto job = std::make_shared<StreamWriteJob>();
        job->state = state;
        job->exchange = exchange;
        job->body = make_pattern_body(total);
        job->chunk_size = chunk_size;
        selenite::HttpHeaderList headers;
        if (add_headers)
        {
            headers.emplace_back("content-type", "application/octet-stream");
        }
        job->start(std::move(headers));
        return job;
    }

    selenite::HttpServer::Handler make_handler(const std::shared_ptr<SharedState>& state)
    {
        return [state](std::shared_ptr<selenite::HttpExchange> exchange) {
            const std::string& path = exchange->request().path;
            if (path == "/fast")
            {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->last_fast_exchange = exchange;
                    ++state->fast_dispatched_count;
                    state->cv.notify_all();
                }
                selenite::HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                exchange->send(200, headers, "fast");
            }
            else if (path == "/slow")
            {
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->slow_exchange = exchange;
                    state->slow_exchanges.push_back(exchange);
                    ++state->slow_dispatched_count;
                    state->slow_dispatched = true;
                    state->cv.notify_all();
                }
            }
            else if (path == "/wait")
            {
                exchange->set_close_callback([state]() {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->wait_close_calls;
                    state->cv.notify_all();
                });
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->wait_dispatched = true;
                    ++state->wait_dispatched_count;
                    state->cv.notify_all();
                }
            }
            else if (path == "/large")
            {
                auto job = start_stream_job(state, exchange, 512 * 1024, 4096, true);
                (void)job;
            }
            else if (path == "/backpressure")
            {
                auto job = start_stream_job(state, exchange, 256 * 1024, 4096, true);
                (void)job;
            }
            else if (path == "/flow-timeout")
            {
                exchange->set_timeout_callback([state]() {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->timeout_callback_calls;
                    state->cv.notify_all();
                });
                auto job = start_stream_job(state, exchange, 256 * 1024, 4096, true);
                (void)job;
            }
            else if (path == "/flow-stall")
            {
                auto job = start_stream_job(state, exchange, 256 * 1024, 4096, true);
                (void)job;
            }
            else if (path == "/stream")
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                headers.emplace_back("x-stream", "yes");
                exchange->start_stream(200, headers);
                exchange->write_chunk("one-");
                exchange->write_chunk("two-");
                exchange->finish_stream("three");
            }
            else if (path == "/head-body")
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("content-length", "5");
                exchange->send(200, headers, "hello");
            }
            else if (path == "/103")
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("link", "</style.css>; rel=preload");
                exchange->send(103, headers, "ignored");
            }
            else if (path == "/204")
            {
                exchange->send(204, {}, "ignored");
            }
            else if (path == "/304")
            {
                exchange->send(304, {}, "ignored");
            }
            else if (path == "/erase-stream")
            {
                exchange->start_stream(200, {});
                exchange->write_chunk("partial");
                exchange->abort();
            }
            else if (path == "/ws-upgrade")
            {
                bool ok = exchange->upgrade_websocket("chat", {}, nullptr);
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->ws_upgrade_failed = !ok;
                }
                exchange->send(200, {}, ok ? "upgraded" : "not-upgraded");
            }
            else if (path == "/timeout")
            {
                exchange->set_timeout_callback([state]() {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->timeout_callback_calls;
                    state->cv.notify_all();
                });
            }
            else if (path == "/echo")
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("x-version", exchange->request().http_version);
                exchange->send(
                    200, headers,
                    exchange->request().method + "|" + exchange->request().path + "|" + exchange->request().query + "|" + exchange->request().body
                        + "|" + exchange->request().http_version);
            }
            else
            {
                exchange->send(404, {}, "missing");
            }
        };
    }

    struct TestServer
    {
        asio::io_context io;
        std::shared_ptr<selenite::HttpServer> server;
        std::thread thread;

        static std::string read_pem_file(const std::string& path)
        {
            std::ifstream file(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }

        bool start(
            const std::string& cert_file, const std::string& key_file, selenite::HttpServerOptions options, selenite::HttpServer::Handler handler)
        {
            options.has_tls = true;
            options.cert_pem = read_pem_file(cert_file);
            options.key_pem = read_pem_file(key_file);
            server = std::make_shared<selenite::HttpServer>(io, options, std::move(handler));
            std::string error_code;
            if (!server->start("127.0.0.1", 0, error_code))
            {
                return false;
            }
            thread = std::thread([this]() { io.run(); });
            return true;
        }

        std::uint16_t port() const
        {
            return server ? server->port() : 0;
        }

        void stop()
        {
            if (server)
            {
                server->stop();
                server.reset();
            }
            io.stop();
            if (thread.joinable())
            {
                thread.join();
            }
        }

        ~TestServer()
        {
            stop();
        }
    };

    struct PoolTestServer
    {
        selenite::RuntimeIoPool pool;
        std::shared_ptr<selenite::HttpServer> server;

        static std::string read_pem_file(const std::string& path)
        {
            std::ifstream file(path, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }

        bool start(
            const std::string& cert_file, const std::string& key_file, std::size_t workers, selenite::HttpServerOptions options,
            selenite::HttpServer::Handler handler)
        {
            std::string error;
            if (!pool.configure_workers(workers, &error))
            {
                return false;
            }
            pool.start();
            options.has_tls = true;
            options.cert_pem = read_pem_file(cert_file);
            options.key_pem = read_pem_file(key_file);
            options.io_workers = std::to_string(workers);
            server = std::make_shared<selenite::HttpServer>(pool, std::move(options), std::move(handler));
            std::string error_code;
            if (!server->start("127.0.0.1", 0, error_code))
            {
                stop();
                return false;
            }
            return true;
        }

        std::uint16_t port() const
        {
            return server ? server->port() : 0;
        }

        void stop()
        {
            if (server)
            {
                server->stop();
                server.reset();
            }
            pool.begin_shutdown();
            pool.release_work_guards();
            if (!pool.wait_until_idle(std::chrono::milliseconds(2000)))
            {
                pool.force_stop();
            }
            pool.join_threads();
        }

        ~PoolTestServer()
        {
            stop();
        }
    };

    bool wait_server_state(SharedState& state, const std::function<bool()>& predicate, int timeout_ms)
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        return state.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), predicate);
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: h2_client_test <cert> <key>\n");
        return 2;
    }
    const std::string cert_file = argv[1];
    const std::string key_file = argv[2];
    int failures = 0;
    auto check = [&failures](bool condition, const char* message) {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++failures;
        }
    };
    auto print_stage = [](const char* name) { std::printf("http2 %s ok\n", name); };

    TestServer server;
    auto state = std::make_shared<SharedState>();
    selenite::HttpServerOptions options;
    options.max_header_bytes = 1024;
    options.max_headers = 16;
    options.handler_timeout_ms = 5000;
    check(server.start(cert_file, key_file, options, make_handler(state)), "main server start");

    {
        H2Client client(cert_file);
        client.set_port(server.port());
        check(client.connect(server.port()), "h2 client connect and ALPN h2");

        std::int32_t slow_id = client.request("GET", "/slow", {}, "");
        check(slow_id > 0, "slow stream opened");
        check(wait_server_state(*state, [&]() { return state->slow_dispatched; }, 3000), "slow handler dispatched");
        std::int32_t fast_id = client.request("GET", "/fast", {}, "");
        check(fast_id > 0 && fast_id != slow_id, "fast stream opened concurrently");
        H2Response fast_response;
        check(client.wait_closed(fast_id, fast_response, 3000), "fast response completed");
        check(fast_response.status == 200 && fast_response.body == "fast", "fast response body");
        H2Response slow_before;
        check(!client.wait_closed(slow_id, slow_before, 100), "slow response still pending while fast completed");
        {
            std::shared_ptr<selenite::HttpExchange> slow_exchange;
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                slow_exchange = state->slow_exchange;
            }
            check(slow_exchange != nullptr, "slow exchange retained");
            if (slow_exchange)
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                check(slow_exchange->send(200, headers, "slow"), "slow response send");
            }
        }
        H2Response slow_response;
        check(client.wait_closed(slow_id, slow_response, 3000), "slow response completed after release");
        check(slow_response.status == 200 && slow_response.body == "slow", "slow response body");
        print_stage("multiplexing");

        std::int32_t stream_id = client.request("GET", "/stream", {}, "");
        H2Response stream_response;
        check(client.wait_closed(stream_id, stream_response, 3000), "streaming response completed");
        check(stream_response.status == 200 && stream_response.body == "one-two-three", "streaming response body");
        bool has_stream_header = false;
        for (const auto& header : stream_response.headers)
        {
            if (header.first == "x-stream" && header.second == "yes")
            {
                has_stream_header = true;
            }
        }
        check(has_stream_header, "streaming response header");

        std::int32_t head_id = client.request("HEAD", "/head-body", {}, "");
        H2Response head_response;
        check(client.wait_closed(head_id, head_response, 3000), "HEAD response completed");
        check(head_response.status == 200 && head_response.body.empty(), "HEAD response has no body");
        bool head_content_length = false;
        for (const auto& header : head_response.headers)
        {
            if (header.first == "content-length" && header.second == "5")
            {
                head_content_length = true;
            }
        }
        check(head_content_length, "HEAD response preserves content-length");

        std::int32_t early_hints_id = client.request("GET", "/103", {}, "");
        H2Response early_hints_response;
        check(client.wait_closed(early_hints_id, early_hints_response, 3000), "103 response completed");
        check(early_hints_response.status == 103 && early_hints_response.body.empty(), "103 response has no body");

        std::int32_t no_content_id = client.request("GET", "/204", {}, "");
        H2Response no_content_response;
        check(client.wait_closed(no_content_id, no_content_response, 3000), "204 response completed");
        check(no_content_response.status == 204 && no_content_response.body.empty(), "204 response has no body");

        std::int32_t not_modified_id = client.request("GET", "/304", {}, "");
        H2Response not_modified_response;
        check(client.wait_closed(not_modified_id, not_modified_response, 3000), "304 response completed");
        check(not_modified_response.status == 304 && not_modified_response.body.empty(), "304 response has no body");

        std::int32_t erase_id = client.request("GET", "/erase-stream", {}, "");
        H2Response erase_response;
        check(client.wait_closed(erase_id, erase_response, 3000), "reset after headers completed");
        check(erase_response.error_code == NGHTTP2_CANCEL, "abort after headers resets with CANCEL");
        check(erase_response.body.find("500") == std::string::npos, "abort after headers does not inject 500");

        std::int32_t ws_id = client.request("GET", "/ws-upgrade", {}, "");
        H2Response ws_response;
        check(client.wait_closed(ws_id, ws_response, 3000), "ws upgrade exchange completed");
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            check(state->ws_upgrade_failed, "upgrade_websocket rejected on h2");
        }
        check(ws_response.status == 200 && ws_response.body == "not-upgraded", "ws upgrade handler fallback");

        {
            TestServer ws_server;
            selenite::HttpServerOptions ws_options;
            ws_options.stream_buffer_bytes = 4096;
            auto ws_handler = [](std::shared_ptr<selenite::HttpExchange> exchange) {
                const auto& request = exchange->request();
                if (request.path == "/h2-ws" && request.extended_connect)
                {
                    selenite::HttpHeaderList headers;
                    headers.emplace_back("x-h2-ws", "yes");
                    bool ok = exchange->upgrade_websocket("chat", headers, [](std::shared_ptr<selenite::WsTransport> transport, std::string) {
                        start_raw_tunnel_echo(std::move(transport));
                    });
                    if (!ok)
                    {
                        exchange->send(400, {}, "upgrade failed");
                    }
                    return;
                }
                exchange->send(request.extended_connect ? 404 : 400, {}, "unexpected");
            };
            check(ws_server.start(cert_file, key_file, ws_options, ws_handler), "extended ws server start");
            RawTlsClient ws_raw;
            check(ws_raw.connect(ws_server.port()), "extended ws raw tls connect");
            std::string preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            std::string client_settings;
            client_settings.push_back(0);
            client_settings.push_back(4);
            append_u32_be(client_settings, 1024 * 1024);
            preface += make_frame(NGHTTP2_SETTINGS, 0, 0, client_settings);
            check(ws_raw.send(preface), "extended ws raw preface");
            bool enable_connect = false;
            for (;;)
            {
                RawFrame frame;
                check(ws_raw.read_frame(frame, 3000), "extended ws server settings");
                if (frame.type == NGHTTP2_SETTINGS && (frame.flags & NGHTTP2_FLAG_ACK) == 0)
                {
                    for (std::size_t i = 0; i + 6 <= frame.payload.size(); i += 6)
                    {
                        const auto* b = reinterpret_cast<const std::uint8_t*>(frame.payload.data() + i);
                        std::uint16_t id = static_cast<std::uint16_t>((static_cast<std::uint16_t>(b[0]) << 8) | b[1]);
                        std::uint32_t value = (static_cast<std::uint32_t>(b[2]) << 24) | (static_cast<std::uint32_t>(b[3]) << 16)
                            | (static_cast<std::uint32_t>(b[4]) << 8) | static_cast<std::uint32_t>(b[5]);
                        if (id == 8 && value == 1)
                        {
                            enable_connect = true;
                        }
                    }
                    check(ws_raw.send(make_frame(NGHTTP2_SETTINGS, NGHTTP2_FLAG_ACK, 0, "")), "extended ws settings ack");
                    break;
                }
            }
            check(enable_connect, "server advertises SETTINGS_ENABLE_CONNECT_PROTOCOL");
            HeaderList ws_request;
            ws_request.emplace_back(":method", "CONNECT");
            ws_request.emplace_back(":protocol", "websocket");
            ws_request.emplace_back(":scheme", "https");
            ws_request.emplace_back(":path", "/h2-ws");
            ws_request.emplace_back(":authority", "127.0.0.1:" + std::to_string(ws_server.port()));
            ws_request.emplace_back("sec-websocket-protocol", "chat");
            std::string window_increment;
            append_u32_be(window_increment, 1024 * 1024);
            std::string request_bytes = make_frame(NGHTTP2_WINDOW_UPDATE, 0, 0, window_increment);
            request_bytes += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS, 1, encode_headers(ws_request));
            check(ws_raw.send(request_bytes), "extended ws request send");
            HeaderList response_headers;
            bool got_response = false;
            for (;;)
            {
                RawFrame frame;
                check(ws_raw.read_frame(frame, 3000), "extended ws response read");
                if (frame.type == NGHTTP2_HEADERS && frame.stream_id == 1)
                {
                    std::string block;
                    check(read_header_block(ws_raw, frame, block, 3000), "extended ws response header block");
                    response_headers = decode_headers(block);
                    check((frame.flags & NGHTTP2_FLAG_END_STREAM) == 0, "extended ws response keeps stream open");
                    got_response = true;
                    break;
                }
                if (frame.type == NGHTTP2_RST_STREAM || frame.type == NGHTTP2_GOAWAY)
                {
                    break;
                }
            }
            check(got_response, "extended ws response headers received");
            int ws_status = 0;
            bool has_ws_header = false;
            bool has_ws_protocol = false;
            bool has_ws_accept = false;
            for (const auto& header : response_headers)
            {
                if (header.first == ":status")
                {
                    ws_status = std::atoi(header.second.c_str());
                }
                else if (header.first == "x-h2-ws" && header.second == "yes")
                {
                    has_ws_header = true;
                }
                else if (header.first == "sec-websocket-protocol" && header.second == "chat")
                {
                    has_ws_protocol = true;
                }
                else if (header.first == "sec-websocket-accept")
                {
                    has_ws_accept = true;
                }
            }
            check(ws_status == 200, "extended ws status 200");
            check(has_ws_header, "extended ws extra header");
            check(has_ws_protocol, "extended ws subprotocol accepted");
            check(!has_ws_accept, "extended ws omits accept header");
            check(ws_raw.send(make_frame(NGHTTP2_WINDOW_UPDATE, 0, 1, window_increment)), "extended ws stream window");
            std::string message = "hello-h2-ws";
            check(ws_raw.send(make_frame(NGHTTP2_DATA, 0, 1, message)), "extended ws data send");
            std::string incoming;
            for (;;)
            {
                RawFrame frame;
                check(ws_raw.read_frame(frame, 3000), "extended ws echo read");
                if (frame.type == NGHTTP2_DATA && frame.stream_id == 1)
                {
                    incoming += frame.payload;
                    if (incoming.size() >= message.size())
                    {
                        break;
                    }
                }
                if (frame.type == NGHTTP2_RST_STREAM || frame.type == NGHTTP2_GOAWAY)
                {
                    break;
                }
            }
            check(incoming == message, "extended ws data echo");
            std::string large(65500, 'z');
            for (std::size_t offset = 0; offset < large.size(); offset += 16384)
            {
                std::size_t chunk = std::min<std::size_t>(16384, large.size() - offset);
                check(ws_raw.send(make_frame(NGHTTP2_DATA, 0, 1, large.substr(offset, chunk))), "extended ws large send");
            }
            incoming.clear();
            for (;;)
            {
                RawFrame frame;
                check(ws_raw.read_frame(frame, 5000), "extended ws large echo read");
                if (frame.type == NGHTTP2_DATA && frame.stream_id == 1)
                {
                    incoming += frame.payload;
                    if (incoming.size() >= large.size())
                    {
                        break;
                    }
                }
                if (frame.type == NGHTTP2_RST_STREAM || frame.type == NGHTTP2_GOAWAY)
                {
                    break;
                }
            }
            check(incoming == large, "extended ws large tunnel echo");
            ws_raw.close();
            ws_server.stop();
        }
        print_stage("http2 extended websocket");
        print_stage("streaming and no-body rules");

        std::int32_t wait_id = client.request("GET", "/wait", {}, "");
        check(wait_id > 0, "wait stream opened");
        check(wait_server_state(*state, [&]() { return state->wait_dispatched; }, 3000), "wait handler dispatched");
        std::int32_t fast2_id = client.request("GET", "/fast", {}, "");
        H2Response fast2_response;
        check(client.wait_closed(fast2_id, fast2_response, 3000), "second fast stream completed");
        check(fast2_response.body == "fast", "second fast stream body");
        client.reset_stream(wait_id);
        check(wait_server_state(*state, [&]() { return state->wait_close_calls == 1; }, 3000), "stream reset cancels only targeted close callback");
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            check(state->wait_close_calls == 1, "wait close callback count");
        }
        std::int32_t after_id = client.request("GET", "/fast", {}, "");
        H2Response after_response;
        check(client.wait_closed(after_id, after_response, 3000), "connection still usable after stream reset");
        check(after_response.body == "fast", "after reset response body");
        print_stage("stream reset isolation");

        std::int32_t echo_id = client.request("POST", "/echo?x=1", {}, "body-data");
        H2Response echo_response;
        check(client.wait_closed(echo_id, echo_response, 3000), "echo response completed");
        check(echo_response.status == 200 && echo_response.body == "POST|/echo|x=1|body-data|2", "echo response content");
        bool version_header = false;
        for (const auto& header : echo_response.headers)
        {
            if (header.first == "x-version" && header.second == "2")
            {
                version_header = true;
            }
        }
        check(version_header, "echo response http version header");
        print_stage("request fields");
    }
    server.stop();

    for (std::size_t workers : { std::size_t(1), std::size_t(2), std::size_t(4) })
    {
        struct HoldState
        {
            std::mutex mutex;
            std::condition_variable cv;
            std::vector<std::shared_ptr<selenite::HttpExchange>> pending;
        };

        PoolTestServer pool_server;
        auto hold = std::make_shared<HoldState>();
        selenite::HttpServerOptions pool_options;
        pool_options.handler_timeout_ms = 5000;
        check(
            pool_server.start(
                cert_file, key_file, workers, pool_options,
                [hold](std::shared_ptr<selenite::HttpExchange> exchange) {
                    if (exchange->request().path == "/hold")
                    {
                        {
                            std::lock_guard<std::mutex> lock(hold->mutex);
                            hold->pending.push_back(exchange);
                        }
                        hold->cv.notify_all();
                        return;
                    }
                    selenite::HttpHeaderList headers;
                    headers.emplace_back("content-type", "text/plain");
                    exchange->send(200, headers, "fast");
                }),
            "sharded h2 server start");
        check(pool_server.server != nullptr && pool_server.server->io_workers() == workers, "sharded h2 server worker count");
        if (pool_server.server != nullptr)
        {
            H2Client sharded_client(cert_file);
            sharded_client.set_port(pool_server.port());
            check(sharded_client.connect(pool_server.port()), "sharded h2 client connect");
            const std::size_t stream_count = 8;
            std::vector<std::int32_t> ids;
            std::vector<std::string> expected_paths;
            ids.reserve(stream_count);
            expected_paths.reserve(stream_count);
            for (std::size_t index = 0; index < stream_count; ++index)
            {
                const std::string path = "/hold?i=" + std::to_string(index);
                std::int32_t id = sharded_client.request("GET", path, {}, "");
                check(id > 0, "sharded h2 stream opened");
                ids.push_back(id);
                expected_paths.push_back(path);
            }
            {
                std::unique_lock<std::mutex> lock(hold->mutex);
                check(
                    hold->cv.wait_for(lock, std::chrono::seconds(5), [&]() { return hold->pending.size() >= stream_count; }),
                    "sharded h2 concurrent streams dispatched");
            }
            std::vector<std::shared_ptr<selenite::HttpExchange>> pending;
            {
                std::lock_guard<std::mutex> lock(hold->mutex);
                pending = hold->pending;
            }
            for (auto& exchange : pending)
            {
                selenite::HttpHeaderList headers;
                headers.emplace_back("content-type", "text/plain");
                exchange->send(200, headers, exchange->request().target);
            }
            for (std::size_t index = 0; index < stream_count; ++index)
            {
                H2Response response;
                check(sharded_client.wait_closed(ids[index], response, 5000), "sharded h2 held stream completed");
                check(response.status == 200 && response.body == expected_paths[index], "sharded h2 held response body");
            }
            std::int32_t fast_id = sharded_client.request("GET", "/fast", {}, "");
            H2Response fast_response;
            check(sharded_client.wait_closed(fast_id, fast_response, 5000), "sharded h2 fast stream completed");
            check(fast_response.status == 200 && fast_response.body == "fast", "sharded h2 fast response body");
            print_stage("sharded multiplexing");
            std::printf("http2 sharded workers=%zu ok\n", workers);
        }
        pool_server.stop();
    }

    {
        TestServer timeout_server;
        auto timeout_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions timeout_options;
        timeout_options.handler_timeout_ms = 200;
        check(timeout_server.start(cert_file, key_file, timeout_options, make_handler(timeout_state)), "timeout server start");
        H2Client client(cert_file);
        client.set_port(timeout_server.port());
        check(client.connect(timeout_server.port()), "timeout client connect");
        std::int32_t timeout_id = client.request("GET", "/timeout", {}, "");
        H2Response timeout_response;
        check(client.wait_closed(timeout_id, timeout_response, 3000), "timeout stream closed");
        check(timeout_response.error_code == NGHTTP2_INTERNAL_ERROR, "handler timeout reset code");
        check(
            wait_server_state(
                *timeout_state, [&]() { return timeout_state->timeout_callback_calls == 1; }, 3000),
            "handler timeout callback notified");
        std::int32_t fast_id = client.request("GET", "/fast", {}, "");
        H2Response fast_response;
        check(client.wait_closed(fast_id, fast_response, 3000), "connection usable after handler timeout");
        check(fast_response.body == "fast", "fast response after timeout");
        print_stage("handler timeout");
        timeout_server.stop();
    }

    {
        TestServer raw_server;
        auto raw_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions raw_options;
        raw_options.max_header_bytes = 512;
        raw_options.max_headers = 16;
        raw_options.max_body_bytes = 64;
        raw_options.handler_timeout_ms = 5000;
        check(raw_server.start(cert_file, key_file, raw_options, make_handler(raw_state)), "raw server start");
        std::uint16_t port = raw_server.port();

        {
            H2Client body_client(cert_file);
            body_client.set_port(port);
            check(body_client.connect(port), "body limit client connect");
            HeaderList headers;
            headers.emplace_back("content-length", "100");
            std::int32_t id = body_client.request("POST", "/echo", headers, std::string(100, 'x'));
            H2Response response;
            check(body_client.wait_closed(id, response, 3000), "content-length body limit completed");
            check(response.status == 413 && response.body == "payload too large", "content-length body limit status 413");
            std::int32_t id2 = body_client.request("POST", "/echo", {}, std::string(100, 'y'));
            H2Response response2;
            check(body_client.wait_closed(id2, response2, 3000), "streamed body limit completed");
            check(response2.status == 413 && response2.body == "payload too large", "streamed body limit status 413");
            print_stage("body limits");
        }
        {
            {
                H2Client drop_client(cert_file);
                drop_client.set_port(port);
                check(drop_client.connect(port), "close notify client connect");
                std::int32_t id = drop_client.request("GET", "/wait", {}, "");
                check(id > 0, "close notify stream opened");
                check(wait_server_state(*raw_state, [&]() { return raw_state->wait_dispatched; }, 3000), "close notify handler dispatched");
            }
            check(wait_server_state(*raw_state, [&]() { return raw_state->wait_close_calls == 1; }, 3000), "connection close notifies active stream");
            print_stage("connection close notification");
        }
        {
            RawTlsClient ping_client;
            check(ping_client.connect(port), "ping client connect");
            static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            std::string ping_data(8, 'p');
            std::string payload(preface);
            payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
            payload += make_frame(NGHTTP2_PING, 0, 0, ping_data);
            check(ping_client.send(payload), "ping sent");
            bool acked = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < deadline)
            {
                RawFrame frame;
                int remaining = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
                if (remaining <= 0 || !ping_client.read_frame(frame, remaining))
                {
                    break;
                }
                if (frame.type == NGHTTP2_PING && (frame.flags & NGHTTP2_FLAG_ACK) != 0 && frame.payload == ping_data)
                {
                    acked = true;
                    break;
                }
            }
            check(acked, "PING answered with PING ACK");
            print_stage("ping ack");
        }
        {
            RawTlsClient goaway_client;
            check(goaway_client.connect(port), "goaway client connect");
            static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            std::string payload(preface);
            payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
            payload += make_frame(NGHTTP2_GOAWAY, 0, 0, std::string(8, '\0'));
            check(goaway_client.send(payload), "goaway sent");
            bool closed = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < deadline)
            {
                RawFrame frame;
                int remaining = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
                if (remaining <= 0)
                {
                    break;
                }
                if (!goaway_client.read_frame(frame, remaining))
                {
                    closed = goaway_client.is_closed();
                    break;
                }
            }
            check(closed, "received GOAWAY closes connection cleanly");
            print_stage("goaway close");
        }

        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 1 || result.kind == 2 || result.kind == 3, "duplicate pseudo rejected cleanly");
            if (result.kind == 1)
            {
                check(result.error_code == NGHTTP2_PROTOCOL_ERROR, "duplicate pseudo reset code");
            }
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back("x-regular", "1");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 1 || result.kind == 2 || result.kind == 3, "pseudo after regular rejected cleanly");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("X-Bad", "1");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 1 || result.kind == 2 || result.kind == 3, "uppercase header name rejected cleanly");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("connection", "keep-alive");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 1 || result.kind == 2 || result.kind == 3, "forbidden connection header rejected cleanly");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("te", "gzip");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 1 || result.kind == 2 || result.kind == 3, "invalid te rejected cleanly");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("x-malformed", "bad\r\nvalue");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 1 || result.kind == 2 || result.kind == 3, "malformed header value rejected cleanly");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/fast");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("x-large", std::string(1024, 'a'));
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 5 || result.kind == 1 || result.kind == 2 || result.kind == 3, "oversized header list rejected cleanly");
            if (result.kind == 5)
            {
                check(result.status == 431, "oversized header list status 431");
            }
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/ws-upgrade");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("upgrade", "websocket");
            headers.emplace_back("connection", "upgrade");
            headers.emplace_back("sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==");
            headers.emplace_back("sec-websocket-version", "13");
            RawResult result = raw_exchange(port, headers, 3000);
            check(result.kind == 5 && result.status == 400, "websocket upgrade over h2 rejected with 400");
        }
        {
            RawTlsClient client;
            check(client.connect(port), "malformed frame client connect");
            static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            std::string payload(preface);
            payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
            payload += make_frame(NGHTTP2_PING, 0, 0, std::string(4, 'x'));
            check(client.send(payload), "malformed frame sent");
            bool failed_cleanly = false;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < deadline)
            {
                RawFrame frame;
                int remaining = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
                if (remaining <= 0)
                {
                    break;
                }
                if (!client.read_frame(frame, remaining))
                {
                    if (client.is_closed())
                    {
                        failed_cleanly = true;
                    }
                    break;
                }
                if (frame.type == NGHTTP2_GOAWAY)
                {
                    failed_cleanly = true;
                    break;
                }
            }
            check(failed_cleanly, "malformed frame closes or sends GOAWAY cleanly");
        }
        print_stage("invalid headers and frames");
        raw_server.stop();
    }

    {
        TestServer flow_server;
        auto flow_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions flow_options;
        flow_options.handler_timeout_ms = 5000;
        check(flow_server.start(cert_file, key_file, flow_options, make_handler(flow_state)), "flow server start");
        H2Client client(cert_file, false, 16384);
        client.set_port(flow_server.port());
        check(client.connect(flow_server.port()), "flow client connect");
        std::uint32_t advertised = 0;
        check(
            client.wait_remote_setting(NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, advertised, 3000) && advertised == 256 * 1024,
            "flow server advertises initial window");
        check(
            client.wait_remote_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, advertised, 3000) && advertised == 100,
            "flow server advertises max concurrent streams");
        check(
            client.wait_remote_setting(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, advertised, 3000) && advertised == 64 * 1024,
            "flow server advertises max header list size");
        std::int32_t large_id = client.request("GET", "/large", {}, "");
        check(large_id > 0, "large stream opened");
        H2Response large_response;
        check(client.wait_closed(large_id, large_response, 15000), "large response completed");
        check(
            large_response.status == 200 && large_response.body == make_pattern_body(512 * 1024),
            "large response crosses flow control windows byte-for-byte");
        check(large_response.error_code == 0, "large response no error");
        print_stage("flow control large response");
        flow_server.stop();
    }

    {
        TestServer pressure_server;
        auto pressure_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions pressure_options;
        pressure_options.handler_timeout_ms = 5000;
        pressure_options.stream_buffer_bytes = 64 * 1024;
        pressure_options.write_high_water = 128 * 1024;
        pressure_options.max_concurrent_streams = 4;
        pressure_options.max_header_list_size = 4096;
        check(pressure_server.start(cert_file, key_file, pressure_options, make_handler(pressure_state)), "backpressure server start");
        H2Client client(cert_file, true, 0);
        client.set_port(pressure_server.port());
        check(client.connect(pressure_server.port()), "backpressure client connect");
        std::uint32_t advertised = 0;
        check(
            client.wait_remote_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, advertised, 3000) && advertised == 4,
            "backpressure server advertises max concurrent streams");
        check(
            client.wait_remote_setting(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, advertised, 3000) && advertised == 4096,
            "backpressure server advertises max header list size");
        std::int32_t id = client.request("GET", "/backpressure", {}, "");
        check(id > 0, "backpressure stream opened");
        check(
            wait_server_state(
                *pressure_state, [&]() { return pressure_state->job_blocked_count >= 1; }, 3000),
            "backpressure writer blocked at high water");
        check(client.response_body_size(id) == 0, "zero receive window stalls response data");
        check(client.update_initial_window_size(16384), "settings initial window update submitted");
        auto growth_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (client.response_body_size(id) == 0 && std::chrono::steady_clock::now() < growth_deadline)
        {
            H2Response wait_response;
            client.wait_closed(id, wait_response, 10);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::size_t stalled_size = client.response_body_size(id);
        check(stalled_size > 0 && stalled_size <= 16384, "settings window update resumes up to window");
        {
            std::lock_guard<std::mutex> lock(pressure_state->mutex);
            check(pressure_state->max_job_pending <= 64 * 1024 + 128 * 1024, "backpressure buffering stays bounded");
        }
        H2Response pressure_response;
        bool pressure_completed = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (client.wait_closed(id, pressure_response, 1))
            {
                pressure_completed = true;
                break;
            }
            std::size_t consumed = 0;
            client.consume_pending(id, 8192, consumed);
            if (consumed == 0)
            {
                H2Response wait_response;
                client.wait_closed(id, wait_response, 5);
            }
        }
        check(pressure_completed, "backpressure response completed after draining");
        check(
            pressure_response.status == 200 && pressure_response.body == make_pattern_body(256 * 1024), "backpressure response matches after drain");
        check(wait_server_state(*pressure_state, [&]() { return pressure_state->job_finished_count == 1; }, 3000), "backpressure writer finished");
        check(
            wait_server_state(
                *pressure_state, [&]() { return pressure_state->job_drain_callbacks >= 1; }, 3000),
            "backpressure drain callback resumed writer");
        {
            std::lock_guard<std::mutex> lock(pressure_state->mutex);
            check(pressure_state->max_job_pending <= 64 * 1024 + 128 * 1024, "backpressure max pending bytes bounded");
        }
        print_stage("backpressure and drain");
        pressure_server.stop();
    }

    {
        TestServer concurrency_server;
        auto concurrency_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions concurrency_options;
        concurrency_options.handler_timeout_ms = 5000;
        concurrency_options.max_concurrent_streams = 3;
        check(concurrency_server.start(cert_file, key_file, concurrency_options, make_handler(concurrency_state)), "concurrency server start");
        H2Client client(cert_file);
        client.set_port(concurrency_server.port());
        check(client.connect(concurrency_server.port()), "concurrency client connect");
        std::vector<std::int32_t> slow_ids;
        for (int i = 0; i < 3; ++i)
        {
            std::int32_t id = client.request("GET", "/slow", {}, "");
            check(id > 0, "concurrent slow stream opened");
            slow_ids.push_back(id);
        }
        check(
            wait_server_state(
                *concurrency_state, [&]() { return concurrency_state->slow_dispatched_count == 3; }, 3000),
            "three concurrent streams dispatched");
        std::uint32_t advertised_concurrent = 0;
        check(
            client.wait_remote_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, advertised_concurrent, 3000) && advertised_concurrent == 3,
            "concurrency server advertises max concurrent streams");
        std::vector<std::shared_ptr<selenite::HttpExchange>> active_slow;
        {
            std::lock_guard<std::mutex> lock(concurrency_state->mutex);
            active_slow = concurrency_state->slow_exchanges;
        }
        check(active_slow.size() == 3, "active slow exchanges retained");
        if (active_slow.size() == 3)
        {
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            check(active_slow[0]->send(200, headers, "slow-one"), "first active slow response send");
            H2Response first_response;
            check(client.wait_closed(slow_ids[0], first_response, 3000), "first slow response completed");
            check(first_response.status == 200 && first_response.body == "slow-one", "active slow stream completes");
            H2Response other_before;
            check(!client.wait_closed(slow_ids[1], other_before, 50), "other active streams still pending");
        }
        std::shared_ptr<selenite::HttpExchange> churn_slow;
        {
            std::lock_guard<std::mutex> lock(concurrency_state->mutex);
            if (concurrency_state->slow_exchanges.size() >= 2)
            {
                churn_slow = concurrency_state->slow_exchanges[1];
            }
        }
        if (churn_slow)
        {
            int before_fast = 0;
            {
                std::lock_guard<std::mutex> lock(concurrency_state->mutex);
                before_fast = concurrency_state->fast_dispatched_count;
            }
            for (int i = 0; i < 180; ++i)
            {
                std::int32_t fast_id = client.request("GET", "/fast", {}, "");
                if (fast_id > 0)
                {
                    client.reset_stream(fast_id);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            int after_fast = 0;
            {
                std::lock_guard<std::mutex> lock(concurrency_state->mutex);
                after_fast = concurrency_state->fast_dispatched_count;
            }
            check(after_fast - before_fast < 180, "rapid stream churn limited");
            check(after_fast - before_fast <= 100, "rapid stream dispatch bound");
            check(!churn_slow->is_closed(), "active stream survives rapid churn");
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            check(churn_slow->send(200, headers, "slow-two"), "slow response after churn send");
            H2Response second_response;
            check(client.wait_closed(slow_ids[1], second_response, 3000), "slow response after churn completed");
            check(second_response.status == 200 && second_response.body == "slow-two", "slow response body after churn");
        }
        print_stage("concurrency and churn");
        concurrency_server.stop();
    }

    {
        TestServer enforce_server;
        auto enforce_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions enforce_options;
        enforce_options.handler_timeout_ms = 5000;
        enforce_options.max_concurrent_streams = 3;
        check(enforce_server.start(cert_file, key_file, enforce_options, make_handler(enforce_state)), "concurrency enforcement server start");
        RawTlsClient client;
        check(client.connect(enforce_server.port()), "concurrency enforcement client connect");
        static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        std::string payload(preface);
        payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
        HeaderList slow_req;
        slow_req.emplace_back(":method", "GET");
        slow_req.emplace_back(":scheme", "https");
        slow_req.emplace_back(":authority", "localhost");
        slow_req.emplace_back(":path", "/slow");
        std::string slow_block = encode_headers(slow_req);
        for (std::uint32_t i = 0; i < 4; ++i)
        {
            std::uint32_t stream_id = 1 + i * 2;
            payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, stream_id, slow_block);
        }
        check(client.send(payload), "four concurrent streams sent");
        check(
            wait_server_state(
                *enforce_state, [&]() { return enforce_state->slow_dispatched_count == 3; }, 3000),
            "only max concurrent streams dispatched");
        bool got_refused = false;
        std::uint32_t refused_code = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline && !got_refused)
        {
            RawFrame frame;
            int remaining = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (remaining <= 0 || !client.read_frame(frame, remaining))
            {
                break;
            }
            if (frame.type == NGHTTP2_RST_STREAM && frame.stream_id == 7 && frame.payload.size() >= 4)
            {
                const auto* b = reinterpret_cast<const std::uint8_t*>(frame.payload.data());
                refused_code = (static_cast<std::uint32_t>(b[0]) << 24) | (static_cast<std::uint32_t>(b[1]) << 16)
                    | (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]);
                got_refused = true;
            }
        }
        check(got_refused, "excess concurrent stream refused with RST_STREAM");
        check(refused_code == NGHTTP2_REFUSED_STREAM, "excess concurrent stream refused code");
        {
            std::lock_guard<std::mutex> lock(enforce_state->mutex);
            check(enforce_state->slow_dispatched_count == 3, "excess concurrent stream not dispatched");
            check(enforce_state->slow_exchanges.size() == 3, "three active streams retained");
            for (const auto& slow : enforce_state->slow_exchanges)
            {
                check(slow && !slow->is_closed(), "active concurrent stream unaffected by refusal");
            }
        }
        std::shared_ptr<selenite::HttpExchange> first_slow;
        {
            std::lock_guard<std::mutex> lock(enforce_state->mutex);
            if (!enforce_state->slow_exchanges.empty())
            {
                first_slow = enforce_state->slow_exchanges[0];
            }
        }
        if (first_slow)
        {
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            check(first_slow->send(200, headers, "still-active"), "active stream response after refusal");
            deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            bool saw_status = false;
            while (std::chrono::steady_clock::now() < deadline && !saw_status)
            {
                RawFrame frame;
                int remaining = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
                if (remaining <= 0 || !client.read_frame(frame, remaining))
                {
                    break;
                }
                if (frame.type == NGHTTP2_HEADERS && frame.stream_id == 1)
                {
                    std::string header_block;
                    if (read_header_block(client, frame, header_block, remaining))
                    {
                        HeaderList decoded = decode_headers(header_block);
                        for (const auto& header : decoded)
                        {
                            if (header.first == ":status" && header.second == "200")
                            {
                                saw_status = true;
                            }
                        }
                    }
                }
            }
            check(saw_status, "active stream completes after excess stream refused");
        }
        print_stage("concurrency limit enforcement");
        enforce_server.server->stop();
        auto enforce_drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < enforce_drain_deadline)
        {
            bool all_closed = true;
            {
                std::lock_guard<std::mutex> lock(enforce_state->mutex);
                for (const auto& slow : enforce_state->slow_exchanges)
                {
                    if (slow && !slow->is_closed())
                    {
                        all_closed = false;
                        break;
                    }
                }
            }
            if (all_closed)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        enforce_server.stop();
    }

    {
        TestServer churn_server;
        auto churn_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions churn_options;
        churn_options.handler_timeout_ms = 5000;
        churn_options.max_concurrent_streams = 3;
        check(churn_server.start(cert_file, key_file, churn_options, make_handler(churn_state)), "rapid churn server start");
        RawTlsClient client;
        check(client.connect(churn_server.port()), "rapid churn client connect");
        static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        std::string payload(preface);
        payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
        HeaderList slow_req;
        slow_req.emplace_back(":method", "GET");
        slow_req.emplace_back(":scheme", "https");
        slow_req.emplace_back(":authority", "localhost");
        slow_req.emplace_back(":path", "/slow");
        std::string slow_block = encode_headers(slow_req);
        payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, slow_block);
        check(client.send(payload), "rapid churn slow stream sent");
        check(wait_server_state(*churn_state, [&]() { return churn_state->slow_dispatched; }, 3000), "rapid churn slow stream dispatched");
        HeaderList fast_req;
        fast_req.emplace_back(":method", "GET");
        fast_req.emplace_back(":scheme", "https");
        fast_req.emplace_back(":authority", "localhost");
        fast_req.emplace_back(":path", "/fast");
        std::string fast_block = encode_headers(fast_req);
        std::string churn_payload;
        std::string cancel_code(4, '\0');
        cancel_code[3] = 0x08;
        for (std::uint32_t i = 0; i < 150; ++i)
        {
            std::uint32_t stream_id = 3 + i * 2;
            churn_payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, stream_id, fast_block);
            churn_payload += make_frame(NGHTTP2_RST_STREAM, 0, stream_id, cancel_code);
        }
        check(client.send(churn_payload), "rapid churn frames sent");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        {
            std::lock_guard<std::mutex> lock(churn_state->mutex);
            check(churn_state->fast_dispatched_count < 150, "rapid churn excess rejected");
            check(churn_state->fast_dispatched_count <= 100, "rapid churn task count bounded");
            check(churn_state->fast_dispatched_count > 0, "rapid churn accepted within caps");
        }
        std::shared_ptr<selenite::HttpExchange> slow;
        {
            std::lock_guard<std::mutex> lock(churn_state->mutex);
            slow = churn_state->slow_exchange;
        }
        check(slow && !slow->is_closed(), "active stream survives rapid churn");
        if (slow)
        {
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            check(slow->send(200, headers, "after-churn"), "active stream response after rapid churn");
        }
        print_stage("rapid churn limits");
        churn_server.stop();
    }

    {
        TestServer limits_server;
        auto limits_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions limits_options;
        limits_options.handler_timeout_ms = 5000;
        limits_options.max_header_name_bytes = 16;
        limits_options.max_header_value_bytes = 48;
        limits_options.max_url_bytes = 10;
        limits_options.max_header_bytes = 4096;
        limits_options.max_header_list_size = 4096;
        limits_options.max_headers = 20;
        limits_options.max_body_bytes = 16;
        limits_options.max_concurrent_streams = 3;
        check(limits_server.start(cert_file, key_file, limits_options, make_handler(limits_state)), "limits server start");
        {
            H2Client client(cert_file);
            client.set_port(limits_server.port());
            check(client.connect(limits_server.port()), "limits client connect");
            {
                std::int32_t id = client.request("GET", "/12345678901", {}, "");
                H2Response response;
                check(id > 0 && client.wait_closed(id, response, 3000) && response.status == 414, "h2 path limit rejected with 414");
            }
            {
                HeaderList headers;
                headers.emplace_back("x-" + std::string(15, 'n'), "v");
                std::int32_t id = client.request("GET", "/echo", headers, "");
                H2Response response;
                check(id > 0 && client.wait_closed(id, response, 3000) && response.status == 431, "h2 header name limit rejected with 431");
            }
            {
                HeaderList headers;
                headers.emplace_back("x-test", std::string(49, 'v'));
                std::int32_t id = client.request("GET", "/echo", headers, "");
                H2Response response;
                check(id > 0 && client.wait_closed(id, response, 3000) && response.status == 431, "h2 header value limit rejected with 431");
            }
            {
                selenite::HttpServerTunablesPatch patch;
                patch.max_concurrent_streams = 7;
                patch.max_header_list_size = 8192;
                std::string error;
                check(limits_server.server->configure(patch, error), "h2 live settings configure");
                check(client.wait_remote_setting_value(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 7, 3000), "h2 live max concurrent streams setting");
                check(client.wait_remote_setting_value(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, 8192, 3000), "h2 live max header list setting");
            }
            {
                selenite::HttpServerTunablesPatch patch;
                patch.max_header_value_bytes = 40;
                patch.max_body_bytes = 4;
                std::string error;
                check(limits_server.server->configure(patch, error), "h2 live request limit configure");
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                HeaderList headers;
                headers.emplace_back("x-test", std::string(41, 'v'));
                std::int32_t id = client.request("GET", "/echo", headers, "");
                H2Response response;
                check(id > 0 && client.wait_closed(id, response, 3000) && response.status == 431, "h2 live header value limit rejected with 431");
                id = client.request("POST", "/echo", {}, "12345");
                response = H2Response();
                check(id > 0 && client.wait_closed(id, response, 3000) && response.status == 413, "h2 live body limit rejected with 413");
            }
            {
                selenite::HttpServerTunablesPatch patch;
                patch.max_header_name_bytes = 0;
                patch.max_header_value_bytes = 0;
                patch.max_url_bytes = 0;
                patch.max_header_bytes = 0;
                patch.max_headers = 0;
                patch.max_body_bytes = 0;
                std::string error;
                check(limits_server.server->configure(patch, error), "h2 zero limit configure");
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                HeaderList headers;
                headers.emplace_back(std::string("x-") + std::string(80, 'n'), std::string(300, 'v'));
                std::int32_t id = client.request("GET", std::string("/echo"), headers, "");
                H2Response response;
                check(id > 0 && client.wait_closed(id, response, 3000) && response.status == 200, "h2 zero limits remove caps");
            }
        }
        print_stage("limits and live settings");
        limits_server.stop();
    }

    {
        TestServer header_server;
        auto header_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions header_options;
        header_options.handler_timeout_ms = 5000;
        header_options.max_header_bytes = 2048;
        header_options.max_header_list_size = 320;
        header_options.max_headers = 5;
        check(header_server.start(cert_file, key_file, header_options, make_handler(header_state)), "header limit server start");
        {
            H2Client client(cert_file);
            client.set_port(header_server.port());
            check(client.connect(header_server.port()), "header limit client connect");
            std::uint32_t advertised = 0;
            check(
                client.wait_remote_setting(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, advertised, 3000) && advertised == 320,
                "header list limit advertised");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/echo");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("x-list", std::string(200, 'a'));
            RawResult result = raw_exchange(header_server.port(), headers, 3000);
            check(result.kind == 5 && result.status == 431, "max header list size rejected with 431");
        }
        {
            HeaderList headers;
            headers.emplace_back(":method", "GET");
            headers.emplace_back(":scheme", "https");
            headers.emplace_back(":path", "/echo");
            headers.emplace_back(":authority", "localhost");
            headers.emplace_back("x-one", "1");
            headers.emplace_back("x-two", "2");
            RawResult result = raw_exchange(header_server.port(), headers, 3000);
            check(result.kind == 5 && result.status == 431, "max header count rejected with 431");
        }
        print_stage("header limits");
        header_server.stop();
    }

    {
        TestServer error_server;
        auto error_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions error_options;
        error_options.handler_timeout_ms = 5000;
        check(error_server.start(cert_file, key_file, error_options, make_handler(error_state)), "connection error server start");
        {
            RawTlsClient client;
            check(client.connect(error_server.port()), "connection error client connect");
            static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            std::string payload(preface);
            payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
            HeaderList req;
            req.emplace_back(":method", "GET");
            req.emplace_back(":scheme", "https");
            req.emplace_back(":authority", "localhost");
            req.emplace_back(":path", "/wait");
            std::string block = encode_headers(req);
            payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, block);
            payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 3, block);
            check(client.send(payload), "two wait streams sent");
            check(wait_server_state(*error_state, [&]() { return error_state->wait_dispatched_count == 2; }, 3000), "two wait streams dispatched");
            check(client.send(make_frame(NGHTTP2_PING, 0, 0, std::string(4, 'x'))), "invalid frame sent");
            check(
                wait_server_state(
                    *error_state, [&]() { return error_state->wait_close_calls == 2; }, 3000),
                "connection protocol error cancels all stream tasks");
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            bool closed = false;
            while (std::chrono::steady_clock::now() < deadline)
            {
                RawFrame frame;
                int remaining = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
                if (remaining <= 0)
                {
                    break;
                }
                if (!client.read_frame(frame, remaining))
                {
                    closed = client.is_closed();
                    break;
                }
            }
            check(closed, "connection protocol error closes connection cleanly");
        }
        print_stage("connection protocol error");
        error_server.stop();
    }

    {
        TestServer disconnect_server;
        auto disconnect_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions disconnect_options;
        disconnect_options.handler_timeout_ms = 5000;
        disconnect_options.stream_buffer_bytes = 64 * 1024;
        check(disconnect_server.start(cert_file, key_file, disconnect_options, make_handler(disconnect_state)), "stall disconnect server start");
        {
            H2Client client(cert_file, true, 0);
            client.set_port(disconnect_server.port());
            check(client.connect(disconnect_server.port()), "stall disconnect client connect");
            std::int32_t first_id = client.request("GET", "/flow-stall", {}, "");
            std::int32_t second_id = client.request("GET", "/flow-stall", {}, "");
            check(first_id > 0 && second_id > 0, "two stalled streams opened");
            check(
                wait_server_state(
                    *disconnect_state, [&]() { return disconnect_state->job_blocked_count >= 2; }, 3000),
                "two stalled writers blocked");
            client.reset_stream(first_id);
            check(
                wait_server_state(
                    *disconnect_state, [&]() { return disconnect_state->job_close_callbacks == 1; }, 3000),
                "stream reset during stall cancels one callback");
            {
                std::lock_guard<std::mutex> lock(disconnect_state->mutex);
                check(disconnect_state->job_close_callbacks == 1, "only affected stalled stream canceled");
            }
            client.close();
            check(
                wait_server_state(
                    *disconnect_state, [&]() { return disconnect_state->job_close_callbacks == 2; }, 3000),
                "client disconnect during stall cancels remaining callback");
        }
        {
            H2Client client(cert_file);
            client.set_port(disconnect_server.port());
            check(client.connect(disconnect_server.port()), "server usable after stall disconnect");
            std::int32_t fast_id = client.request("GET", "/fast", {}, "");
            H2Response fast_response;
            check(client.wait_closed(fast_id, fast_response, 3000), "fast response after stall disconnect");
            check(fast_response.status == 200 && fast_response.body == "fast", "server continues after stalled client disconnect");
        }
        print_stage("stall reset and disconnect isolation");
        disconnect_server.stop();
    }

    {
        TestServer timeout_flow_server;
        auto timeout_flow_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions timeout_flow_options;
        timeout_flow_options.handler_timeout_ms = 250;
        timeout_flow_options.stream_buffer_bytes = 64 * 1024;
        check(timeout_flow_server.start(cert_file, key_file, timeout_flow_options, make_handler(timeout_flow_state)), "flow timeout server start");
        H2Client client(cert_file, true, 0);
        client.set_port(timeout_flow_server.port());
        check(client.connect(timeout_flow_server.port()), "flow timeout client connect");
        std::int32_t id = client.request("GET", "/flow-timeout", {}, "");
        check(id > 0, "flow timeout stream opened");
        check(
            wait_server_state(
                *timeout_flow_state, [&]() { return timeout_flow_state->job_blocked_count >= 1; }, 3000),
            "flow timeout writer blocked");
        H2Response response;
        check(client.wait_closed(id, response, 3000), "flow timeout stream closed");
        check(response.error_code == NGHTTP2_INTERNAL_ERROR, "flow timeout reset code");
        check(
            wait_server_state(
                *timeout_flow_state, [&]() { return timeout_flow_state->timeout_callback_calls == 1; }, 3000),
            "flow timeout callback notified");
        print_stage("handler timeout during flow stall");
        timeout_flow_server.stop();
    }

    {
        TestServer goaway_server;
        auto goaway_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions goaway_options;
        goaway_options.handler_timeout_ms = 5000;
        goaway_options.shutdown_timeout_ms = 2000;
        check(goaway_server.start(cert_file, key_file, goaway_options, make_handler(goaway_state)), "goaway drain server start");
        RawTlsClient client;
        check(client.connect(goaway_server.port()), "goaway drain client connect");
        static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        std::string payload(preface);
        payload += make_frame(NGHTTP2_SETTINGS, 0, 0, std::string());
        HeaderList slow_req;
        slow_req.emplace_back(":method", "GET");
        slow_req.emplace_back(":scheme", "https");
        slow_req.emplace_back(":authority", "localhost");
        slow_req.emplace_back(":path", "/slow");
        std::string slow_block = encode_headers(slow_req);
        payload += make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 1, slow_block);
        check(client.send(payload), "goaway active stream sent");
        check(wait_server_state(*goaway_state, [&]() { return goaway_state->slow_dispatched; }, 3000), "goaway active handler dispatched");
        goaway_server.server->stop();
        bool got_goaway = false;
        std::uint32_t goaway_last_stream = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline && !got_goaway)
        {
            RawFrame frame;
            int remaining = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (remaining <= 0 || !client.read_frame(frame, remaining))
            {
                break;
            }
            if (frame.type == NGHTTP2_GOAWAY && frame.payload.size() >= 8)
            {
                const auto* b = reinterpret_cast<const std::uint8_t*>(frame.payload.data());
                goaway_last_stream = (static_cast<std::uint32_t>(b[0] & 0x7f) << 24) | (static_cast<std::uint32_t>(b[1]) << 16)
                    | (static_cast<std::uint32_t>(b[2]) << 8) | static_cast<std::uint32_t>(b[3]);
                got_goaway = true;
            }
        }
        check(got_goaway, "server sends GOAWAY on stop");
        check(goaway_last_stream == 1, "GOAWAY last stream id matches active stream");
        HeaderList fast_req;
        fast_req.emplace_back(":method", "GET");
        fast_req.emplace_back(":scheme", "https");
        fast_req.emplace_back(":authority", "localhost");
        fast_req.emplace_back(":path", "/fast");
        std::string fast_block = encode_headers(fast_req);
        check(client.send(make_frame(NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, 3, fast_block)), "post-GOAWAY stream sent");
        std::shared_ptr<selenite::HttpExchange> slow_exchange;
        {
            std::lock_guard<std::mutex> lock(goaway_state->mutex);
            slow_exchange = goaway_state->slow_exchange;
        }
        check(slow_exchange != nullptr, "goaway slow exchange retained");
        if (slow_exchange)
        {
            selenite::HttpHeaderList headers;
            headers.emplace_back("content-type", "text/plain");
            check(slow_exchange->send(200, headers, "drained"), "active stream completes during GOAWAY drain");
        }
        bool saw_active_headers = false;
        bool saw_refused_or_closed = false;
        bool closed = false;
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline)
        {
            RawFrame frame;
            int remaining = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (remaining <= 0)
            {
                break;
            }
            if (!client.read_frame(frame, remaining))
            {
                closed = client.is_closed();
                break;
            }
            if (frame.type == NGHTTP2_HEADERS && frame.stream_id == 1)
            {
                std::string header_block;
                if (read_header_block(client, frame, header_block, remaining))
                {
                    HeaderList decoded = decode_headers(header_block);
                    for (const auto& header : decoded)
                    {
                        if (header.first == ":status" && header.second == "200")
                        {
                            saw_active_headers = true;
                        }
                    }
                }
            }
            else if (frame.type == NGHTTP2_RST_STREAM && frame.stream_id == 3)
            {
                saw_refused_or_closed = true;
            }
        }
        if (closed)
        {
            saw_refused_or_closed = true;
        }
        check(saw_active_headers, "active stream response completes during GOAWAY drain");
        check(saw_refused_or_closed, "post-GOAWAY stream rejected or connection closed");
        check(closed, "connection closes after active stream drains");
        {
            std::lock_guard<std::mutex> lock(goaway_state->mutex);
            check(goaway_state->fast_dispatched_count == 0, "post-GOAWAY stream not dispatched");
        }
        print_stage("goaway graceful drain");
        goaway_server.stop();
    }

    {
        TestServer timeout_stop_server;
        auto timeout_stop_state = std::make_shared<SharedState>();
        selenite::HttpServerOptions timeout_stop_options;
        timeout_stop_options.handler_timeout_ms = 5000;
        timeout_stop_options.shutdown_timeout_ms = 300;
        check(timeout_stop_server.start(cert_file, key_file, timeout_stop_options, make_handler(timeout_stop_state)), "goaway timeout server start");
        H2Client client(cert_file);
        client.set_port(timeout_stop_server.port());
        check(client.connect(timeout_stop_server.port()), "goaway timeout client connect");
        std::int32_t wait_id = client.request("GET", "/wait", {}, "");
        check(wait_id > 0, "goaway timeout stream opened");
        check(
            wait_server_state(*timeout_stop_state, [&]() { return timeout_stop_state->wait_dispatched; }, 3000), "goaway timeout handler dispatched");
        auto stop_start = std::chrono::steady_clock::now();
        timeout_stop_server.server->stop();
        auto stop_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_start).count();
        check(stop_elapsed < 1000, "server stop does not block on drain");
        check(client.wait_disconnected(3000), "connection closes after shutdown timeout");
        auto drain_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_start).count();
        check(drain_elapsed >= 250, "connection drained until bounded timeout");
        check(
            wait_server_state(
                *timeout_stop_state, [&]() { return timeout_stop_state->wait_close_calls == 1; }, 3000),
            "shutdown timeout cancels pending stream");
        print_stage("goaway drain timeout");
        timeout_stop_server.stop();
    }

    if (failures > 0)
    {
        std::fprintf(stderr, "h2_client_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("h2_client_test passed\n");
    return 0;
}
