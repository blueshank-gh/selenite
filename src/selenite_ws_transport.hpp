#pragma once

#include <asio.hpp>

#include <array>
#include <cstddef>
#include <functional>

namespace selenite
{
    class WsTransport
    {
    public:
        virtual ~WsTransport() = default;

        virtual asio::io_context& io() = 0;
        virtual bool is_open() const = 0;
        virtual void async_read_some(asio::mutable_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler) = 0;
        virtual void async_write(asio::const_buffer buffer, std::function<void(const asio::error_code&, std::size_t)> handler) = 0;
        virtual void async_write(const std::array<asio::const_buffer, 2>& buffers, std::function<void(const asio::error_code&, std::size_t)> handler)
            = 0;
        virtual void close() = 0;
    };
} // namespace selenite
