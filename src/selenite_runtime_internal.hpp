#pragma once

#include "selenite_runtime.hpp"

#include <atomic>
#include <string>

namespace selenite
{
    namespace runtime_detail
    {
        extern thread_local bool g_in_runtime;
        extern std::atomic<int> g_next_self_token;

        inline constexpr const char* k_self_registry_key = "selenite.self.weak";

        std::string clamp_callback_message(std::string text);
        void ensure_self_registry(lua_State* L);
        bool is_weak_self(int ref);
        void set_runtime_pointer(lua_State* L, Runtime* rt);
        Runtime* fetch_runtime_pointer(lua_State* L);

        struct RuntimeSentinel
        {
            std::shared_ptr<Runtime> runtime;
        };

        int runtime_sentinel_gc(lua_State* L);
        void runtime_sentinel_luau_dtor(lua_State*, void* memory);
        void ensure_sentinel_metatable(lua_State* L);
    } // namespace runtime_detail

    void dispatch_runtime_errors(lua_State* L, Runtime& rt, std::vector<CallbackError>& errors, bool requeue_remaining);
} // namespace selenite
