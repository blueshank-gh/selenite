#pragma once

#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace selenite
{
    template<typename Signature> class InlineCallback;

    template<typename... Args> class InlineCallback<void(Args...)>
    {
    public:
        InlineCallback() = default;

        InlineCallback(InlineCallback&& other) noexcept
        {
            if (other.ops_ != nullptr)
            {
                other.ops_->move(other.storage_, storage_);
                ops_ = other.ops_;
                other.ops_ = nullptr;
            }
        }

        InlineCallback& operator=(InlineCallback&& other) noexcept
        {
            if (this == &other)
            {
                return *this;
            }
            if (ops_ != nullptr)
            {
                ops_->destroy(storage_);
            }
            ops_ = nullptr;
            if (other.ops_ != nullptr)
            {
                other.ops_->move(other.storage_, storage_);
                ops_ = other.ops_;
                other.ops_ = nullptr;
            }
            return *this;
        }

        InlineCallback(const InlineCallback&) = delete;
        InlineCallback& operator=(const InlineCallback&) = delete;

        ~InlineCallback()
        {
            if (ops_ != nullptr)
            {
                ops_->destroy(storage_);
            }
        }

        template<typename Fn, typename = std::enable_if_t<!std::is_same<std::decay_t<Fn>, InlineCallback>::value>> InlineCallback(Fn&& fn)
        {
            using stored_type = std::decay_t<Fn>;
            if constexpr (
                sizeof(stored_type) <= k_inline_size && alignof(stored_type) <= k_inline_alignment
                && std::is_nothrow_move_constructible<stored_type>::value)
            {
                new (storage_) stored_type(std::forward<Fn>(fn));
                ops_ = &ops_for_inline<stored_type>();
            }
            else
            {
                stored_type* pointer = new stored_type(std::forward<Fn>(fn));
                new (storage_) stored_type*(pointer);
                ops_ = &ops_for_heap<stored_type>();
            }
        }

        explicit operator bool() const
        {
            return ops_ != nullptr;
        }

        void operator()(Args... args)
        {
            ops_->invoke(storage_, std::forward<Args>(args)...);
        }

    private:
        static constexpr std::size_t k_inline_size = 80;
        static constexpr std::size_t k_inline_alignment = alignof(std::max_align_t);

        struct CallbackOps
        {
            void (*invoke)(void*, Args...);
            void (*destroy)(void*);
            void (*move)(void*, void*);
        };

        template<typename Fn> static void invoke_inline(void* storage, Args... args)
        {
            (*static_cast<Fn*>(storage))(std::forward<Args>(args)...);
        }

        template<typename Fn> static void destroy_inline(void* storage)
        {
            static_cast<Fn*>(storage)->~Fn();
        }

        template<typename Fn> static void move_inline(void* source, void* target)
        {
            Fn* value = static_cast<Fn*>(source);
            new (target) Fn(std::move(*value));
            value->~Fn();
        }

        template<typename Fn> static const CallbackOps& ops_for_inline()
        {
            static const CallbackOps ops{ &invoke_inline<Fn>, &destroy_inline<Fn>, &move_inline<Fn> };
            return ops;
        }

        template<typename Fn> static void invoke_heap(void* storage, Args... args)
        {
            Fn* pointer = *static_cast<Fn**>(storage);
            (*pointer)(std::forward<Args>(args)...);
        }

        template<typename Fn> static void destroy_heap(void* storage)
        {
            Fn* pointer = *static_cast<Fn**>(storage);
            delete pointer;
        }

        template<typename Fn> static void move_heap(void* source, void* target)
        {
            Fn* pointer = *static_cast<Fn**>(source);
            new (target) Fn*(pointer);
            *static_cast<Fn**>(source) = nullptr;
        }

        template<typename Fn> static const CallbackOps& ops_for_heap()
        {
            static const CallbackOps ops{ &invoke_heap<Fn>, &destroy_heap<Fn>, &move_heap<Fn> };
            return ops;
        }

        alignas(std::max_align_t) unsigned char storage_[k_inline_size];
        const CallbackOps* ops_ = nullptr;
    };
} // namespace selenite
