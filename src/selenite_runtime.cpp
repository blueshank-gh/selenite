#include "selenite_runtime.hpp"

#include <algorithm>
#include "selenite_http.hpp"
#include "selenite_rtc.hpp"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>

#include "selenite_runtime_internal.hpp"

namespace selenite
{
    namespace runtime_detail
    {
        thread_local bool g_in_runtime = false;
        std::atomic<int> g_next_self_token{ 1 };

        constexpr int k_weak_self_base = -3;
        constexpr std::size_t k_max_callback_error_message_bytes = 16384;

        std::string clamp_callback_message(std::string text)
        {
            if (text.size() > k_max_callback_error_message_bytes)
            {
                text.resize(k_max_callback_error_message_bytes);
            }
            return text;
        }

        void ensure_self_registry(lua_State* L)
        {
            lua_getfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
            if (lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return;
            }
            lua_pop(L, 1);

            lua_newtable(L);
            lua_createtable(L, 0, 1);
            lua_pushstring(L, "v");
            lua_setfield(L, -2, "__mode");
            lua_setmetatable(L, -2);
            lua_setfield(L, LUA_REGISTRYINDEX, k_self_registry_key);
        }

        bool is_weak_self(int ref)
        {
            return ref <= k_weak_self_base;
        }

        void set_runtime_pointer(lua_State* L, Runtime* rt)
        {
            lua_pushstring(L, "selenite.runtime.pointer");
            lua_pushlightuserdata(L, static_cast<void*>(rt));
            lua_rawset(L, LUA_REGISTRYINDEX);
        }

        Runtime* fetch_runtime_pointer(lua_State* L)
        {
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.runtime.pointer");
            Runtime* rt = static_cast<Runtime*>(lua_touserdata(L, -1));
            lua_pop(L, 1);
            return rt;
        }

        int runtime_sentinel_gc(lua_State* L)
        {
            RuntimeSentinel* box = static_cast<RuntimeSentinel*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->runtime)
                {
                    box->runtime->assert_owner_thread();
                    box->runtime->shutdown(L);
                }
                box->~RuntimeSentinel();
            }
            return 0;
        }

        void runtime_sentinel_luau_dtor(lua_State*, void* memory)
        {
            RuntimeSentinel* box = static_cast<RuntimeSentinel*>(memory);
            std::shared_ptr<Runtime> runtime = std::move(box->runtime);
            box->~RuntimeSentinel();
            if (runtime)
            {
                runtime->shutdown(nullptr);
            }
        }

        void ensure_sentinel_metatable(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.runtime.sentinel") != 0)
            {
                lua_pushcclosure(L, &runtime_sentinel_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }
    } // namespace runtime_detail

    int module_close(lua_State* L)
    {
        destroy_runtime(L);
        return 0;
    }
} // namespace selenite
