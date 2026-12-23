#pragma once

#include <cstddef>
#include <new>
#include <utility>

namespace selenite
{
    namespace pool_detail
    {
        constexpr std::size_t k_pool_block_size = 1024;
        constexpr std::size_t k_pool_max_free = 512;

        struct PoolNode
        {
            PoolNode* next;
        };

        struct PoolList
        {
            PoolNode* head = nullptr;
            std::size_t count = 0;

            ~PoolList()
            {
                while (head != nullptr)
                {
                    PoolNode* next = head->next;
                    ::operator delete(head);
                    head = next;
                }
            }
        };

        inline PoolList& pool_list()
        {
            thread_local PoolList list;
            return list;
        }

        inline void* pool_allocate(std::size_t size)
        {
            if (size > k_pool_block_size)
            {
                return ::operator new(size);
            }
            PoolList& list = pool_list();
            if (list.head == nullptr)
            {
                return ::operator new(k_pool_block_size);
            }
            PoolNode* node = list.head;
            list.head = node->next;
            --list.count;
            return node;
        }

        inline void pool_deallocate(void* pointer, std::size_t size) noexcept
        {
            if (pointer == nullptr)
            {
                return;
            }
            if (size > k_pool_block_size)
            {
                ::operator delete(pointer);
                return;
            }
            PoolList& list = pool_list();
            if (list.count >= k_pool_max_free)
            {
                ::operator delete(pointer);
                return;
            }
            PoolNode* node = static_cast<PoolNode*>(pointer);
            node->next = list.head;
            list.head = node;
            ++list.count;
        }
    } // namespace pool_detail

    template<typename T> struct PoolAllocator
    {
        using value_type = T;

        PoolAllocator() noexcept = default;

        template<typename U> PoolAllocator(const PoolAllocator<U>&) noexcept
        {
        }

        template<typename U> struct rebind
        {
            using other = PoolAllocator<U>;
        };

        T* allocate(std::size_t count)
        {
            const std::size_t bytes = count * sizeof(T);
            if (bytes == 0)
            {
                return nullptr;
            }
            if constexpr (alignof(T) <= alignof(std::max_align_t))
            {
                if (bytes <= pool_detail::k_pool_block_size)
                {
                    return static_cast<T*>(pool_detail::pool_allocate(bytes));
                }
                return static_cast<T*>(::operator new(bytes));
            }
            else
            {
                return static_cast<T*>(::operator new(bytes, std::align_val_t{ alignof(T) }));
            }
        }

        void deallocate(T* pointer, std::size_t count) noexcept
        {
            const std::size_t bytes = count * sizeof(T);
            if constexpr (alignof(T) <= alignof(std::max_align_t))
            {
                if (bytes <= pool_detail::k_pool_block_size)
                {
                    pool_detail::pool_deallocate(pointer, bytes);
                    return;
                }
                ::operator delete(pointer);
            }
            else
            {
                ::operator delete(pointer, std::align_val_t{ alignof(T) });
            }
        }

        template<typename U> bool operator==(const PoolAllocator<U>&) const noexcept
        {
            return true;
        }

        template<typename U> bool operator!=(const PoolAllocator<U>&) const noexcept
        {
            return false;
        }
    };
} // namespace selenite
