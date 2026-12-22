#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace selenite
{
    class OutboundBuffer
    {
    public:
        std::uint64_t generation() const
        {
            return generation_;
        }

        bool in_flight() const
        {
            return in_flight_;
        }

        bool has_active() const
        {
            return active_offset_ < active_.size();
        }

        bool has_staged() const
        {
            return !staged_.empty();
        }

        bool has_pending() const
        {
            return has_active() || has_staged();
        }

        std::size_t pending_bytes() const
        {
            return (active_.size() - active_offset_) + staged_.size();
        }

        std::size_t active_chunks() const
        {
            return active_chunks_;
        }

        void append(std::string_view bytes)
        {
            if (bytes.empty())
            {
                return;
            }
            staged_.append(bytes);
            ++staged_chunks_;
        }

        void append_owned(std::string&& bytes)
        {
            if (bytes.empty())
            {
                return;
            }
            if (staged_.empty() && (bytes.size() >= 4096 || bytes.capacity() > staged_.capacity()))
            {
                staged_ = std::move(bytes);
            }
            else
            {
                staged_.append(bytes);
            }
            ++staged_chunks_;
        }

        void reset_generation()
        {
            ++generation_;
            staged_.clear();
            staged_chunks_ = 0;
            if (!in_flight_)
            {
                active_.clear();
                active_offset_ = 0;
                active_chunks_ = 0;
            }
        }

        bool begin_write()
        {
            if (in_flight_)
            {
                return false;
            }
            if (!has_active())
            {
                promote();
            }
            if (!has_active())
            {
                return false;
            }
            in_flight_ = true;
            active_generation_ = generation_;
            return true;
        }

        std::size_t next_slice_size(std::size_t limit) const
        {
            const std::size_t remaining = active_.size() - active_offset_;
            if (active_chunks_ <= 1)
            {
                return remaining;
            }
            return std::min(remaining, limit);
        }

        const char* active_data() const
        {
            return active_.data() + active_offset_;
        }

        std::size_t active_size() const
        {
            return active_.size() - active_offset_;
        }

        bool complete_write(std::size_t bytes, std::uint64_t write_generation)
        {
            if (write_generation != generation_)
            {
                if (active_generation_ == write_generation)
                {
                    active_.clear();
                    active_offset_ = 0;
                    active_chunks_ = 0;
                }
                in_flight_ = false;
                return has_pending();
            }
            in_flight_ = false;
            if (bytes >= active_.size() - active_offset_)
            {
                active_.clear();
                active_offset_ = 0;
                active_chunks_ = 0;
            }
            else
            {
                active_offset_ += bytes;
            }
            return has_pending();
        }

        void discard_all()
        {
            active_.clear();
            staged_.clear();
            active_offset_ = 0;
            active_chunks_ = 0;
            staged_chunks_ = 0;
            in_flight_ = false;
            active_generation_ = generation_;
        }

    private:
        void promote()
        {
            if (!staged_.empty())
            {
                active_.clear();
                active_.swap(staged_);
                staged_.clear();
                active_offset_ = 0;
                active_chunks_ = staged_chunks_;
                staged_chunks_ = 0;
            }
        }

        std::string active_;
        std::size_t active_offset_ = 0;
        std::size_t active_chunks_ = 0;
        std::string staged_;
        std::size_t staged_chunks_ = 0;
        std::uint64_t generation_ = 0;
        std::uint64_t active_generation_ = 0;
        bool in_flight_ = false;
    };

    class InboundBuffer
    {
    public:
        std::string_view view() const
        {
            return std::string_view(data_.data() + head_, data_.size() - head_);
        }

        bool empty() const
        {
            return head_ >= data_.size();
        }

        std::size_t size() const
        {
            return data_.size() - head_;
        }

        void append(const char* bytes, std::size_t count)
        {
            if (count != 0)
            {
                data_.append(bytes, count);
            }
        }

        void append(std::string_view bytes)
        {
            data_.append(bytes);
        }

        void consume(std::size_t count)
        {
            head_ = std::min(data_.size(), head_ + count);
        }

        void compact(std::size_t threshold = 64 * 1024, std::size_t retain_limit = 256 * 1024)
        {
            if (head_ == 0)
            {
                return;
            }
            if (head_ >= data_.size())
            {
                data_.clear();
                head_ = 0;
                if (data_.capacity() > retain_limit)
                {
                    std::string().swap(data_);
                }
                return;
            }
            if (head_ >= threshold && head_ * 2 >= data_.size())
            {
                data_.erase(0, head_);
                head_ = 0;
            }
        }

        void clear()
        {
            data_.clear();
            head_ = 0;
        }

        void reset()
        {
            data_.clear();
            head_ = 0;
            std::string().swap(data_);
        }

    private:
        std::string data_;
        std::size_t head_ = 0;
    };
} // namespace selenite
