#pragma once

#include "selenite_runtime.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace selenite
{
    namespace lua_util
    {
        template<typename T> struct StateBox
        {
            std::shared_ptr<T> state;
        };

        inline bool lua_to_int64(lua_State* L, int index, long long& out)
        {
            if (lua_type(L, index) != LUA_TNUMBER)
            {
                return false;
            }
#if defined(DYN_SOL_USE_LUAU)
            const double value = static_cast<double>(lua_tonumber(L, index));
            if (!std::isfinite(value) || value != std::floor(value))
            {
                return false;
            }
            if (value < -9007199254740992.0 || value > 9007199254740992.0)
            {
                return false;
            }
            out = static_cast<long long>(value);
            return true;
#else
            if constexpr (sizeof(lua_Integer) < sizeof(long long))
            {
                const double value = static_cast<double>(lua_tonumber(L, index));
                if (!std::isfinite(value) || value != std::floor(value))
                {
                    return false;
                }
                if (value < -9007199254740992.0 || value > 9007199254740992.0)
                {
                    return false;
                }
                out = static_cast<long long>(value);
                return true;
            }
            else
            {
                out = static_cast<long long>(lua_tointeger(L, index));
                return true;
            }
#endif
        }

        inline long long check_lua_int64(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUAU)
            const double value = static_cast<double>(luaL_checknumber(L, index));
            if (!std::isfinite(value) || value != std::floor(value))
            {
                luaL_argerror(L, index, "number has no integer representation");
                return 0;
            }
            if (value < -9007199254740992.0 || value > 9007199254740992.0)
            {
                luaL_argerror(L, index, "integer out of range");
                return 0;
            }
            return static_cast<long long>(value);
#else
            if constexpr (sizeof(lua_Integer) < sizeof(long long))
            {
                const double value = static_cast<double>(luaL_checknumber(L, index));
                if (!std::isfinite(value) || value != std::floor(value))
                {
                    luaL_argerror(L, index, "number has no integer representation");
                    return 0;
                }
                if (value < -9007199254740992.0 || value > 9007199254740992.0)
                {
                    luaL_argerror(L, index, "integer out of range");
                    return 0;
                }
                return static_cast<long long>(value);
            }
            else
            {
                return static_cast<long long>(luaL_checkinteger(L, index));
            }
#endif
        }

        inline int check_lua_int32(lua_State* L, int index)
        {
            const long long value = check_lua_int64(L, index);
            if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max())
            {
                luaL_argerror(L, index, "integer out of range");
                return 0;
            }
            return static_cast<int>(value);
        }

        inline void push_lua_integer(lua_State* L, long long value)
        {
#if defined(DYN_SOL_USE_LUAU)
            lua_pushnumber(L, static_cast<lua_Number>(value));
#else
            if (value >= static_cast<long long>(std::numeric_limits<lua_Integer>::min())
                && value <= static_cast<long long>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
#endif
        }

        inline void push_lua_unsigned(lua_State* L, unsigned long long value)
        {
#if defined(DYN_SOL_USE_LUAU)
            lua_pushnumber(L, static_cast<lua_Number>(value));
#else
            if (value <= static_cast<unsigned long long>(std::numeric_limits<lua_Integer>::max()))
            {
                lua_pushinteger(L, static_cast<lua_Integer>(value));
            }
            else
            {
                lua_pushnumber(L, static_cast<lua_Number>(value));
            }
#endif
        }

        inline int abs_index(lua_State* L, int index)
        {
            return index > 0 || index <= LUA_REGISTRYINDEX ? index : lua_gettop(L) + index + 1;
        }

        inline bool option_bool(lua_State* L, int table_index, const char* name, bool fallback, bool& out, std::string& error)
        {
            out = fallback;
            if (table_index == 0 || !lua_istable(L, table_index))
            {
                return true;
            }
            table_index = abs_index(L, table_index);
            lua_getfield(L, table_index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            if (type != LUA_TBOOLEAN)
            {
                lua_pop(L, 1);
                error = std::string(name) + " must be a boolean";
                return false;
            }
            out = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            return true;
        }

        inline bool option_integer(
            lua_State* L, int table_index, const char* name, long long fallback, long long min_value, long long max_value, long long& out,
            bool& present, std::string& error)
        {
            out = fallback;
            present = false;
            if (table_index == 0 || !lua_istable(L, table_index))
            {
                return true;
            }
            table_index = abs_index(L, table_index);
            lua_getfield(L, table_index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            long long value = 0;
            if (!lua_to_int64(L, -1, value))
            {
                lua_pop(L, 1);
                error = std::string(name) + " must be an integer";
                return false;
            }
            lua_pop(L, 1);
            if (value < min_value || value > max_value)
            {
                error = std::string(name) + " is out of range";
                return false;
            }
            out = value;
            present = true;
            return true;
        }

        inline bool option_string(lua_State* L, int table_index, const char* name, std::string& out, bool& present, std::string& error)
        {
            out.clear();
            present = false;
            if (table_index == 0 || !lua_istable(L, table_index))
            {
                return true;
            }
            table_index = abs_index(L, table_index);
            lua_getfield(L, table_index, name);
            const int type = lua_type(L, -1);
            if (type == LUA_TNIL)
            {
                lua_pop(L, 1);
                return true;
            }
            if (type != LUA_TSTRING)
            {
                lua_pop(L, 1);
                error = std::string(name) + " must be a string";
                return false;
            }
            std::size_t length = 0;
            const char* data = lua_tolstring(L, -1, &length);
            out.assign(data != nullptr ? data : "", length);
            lua_pop(L, 1);
            present = true;
            return true;
        }

        inline int lua_arity_from_debug(lua_State* L, int func_index, bool* is_vararg = nullptr)
        {
            int top = lua_gettop(L);
            lua_getglobal(L, "debug");
            if (lua_istable(L, -1))
            {
#if defined(DYN_SOL_USE_LUAU)
                lua_getfield(L, -1, "info");
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, func_index);
                    lua_pushliteral(L, "a");
                    if (lua_pcall(L, 2, 2, 0) == 0)
                    {
                        int nparams = -1;
                        if (lua_type(L, -2) == LUA_TNUMBER)
                        {
                            nparams = static_cast<int>(lua_tointeger(L, -2));
                        }
                        lua_settop(L, top);
                        return nparams;
                    }
                }
#else
                lua_getfield(L, -1, "getinfo");
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, func_index);
                    lua_pushliteral(L, "u");
                    if (lua_pcall(L, 2, 1, 0) == 0 && lua_istable(L, -1))
                    {
                        lua_getfield(L, -1, "nparams");
                        int nparams = -1;
                        if (lua_type(L, -1) == LUA_TNUMBER)
                        {
                            nparams = static_cast<int>(lua_tointeger(L, -1));
                        }
                        lua_pop(L, 1);
                        if (is_vararg != nullptr)
                        {
                            lua_getfield(L, -1, "isvararg");
                            if (lua_isboolean(L, -1))
                            {
                                *is_vararg = lua_toboolean(L, -1) != 0;
                            }
                            lua_pop(L, 1);
                        }
                        lua_settop(L, top);
                        return nparams;
                    }
                }
#endif
            }
            lua_settop(L, top);
            return -1;
        }

#if defined(DYN_SOL_USE_LUA51)
        inline int lua_arity_from_dump(lua_State* L, int func_index)
        {
            if (lua_iscfunction(L, func_index))
            {
                return -1;
            }
            int top = lua_gettop(L);
            lua_getglobal(L, "string");
            if (!lua_istable(L, -1))
            {
                lua_settop(L, top);
                return -1;
            }
            lua_getfield(L, -1, "dump");
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, top);
                return -1;
            }
            lua_pushvalue(L, func_index);
            if (lua_pcall(L, 1, 1, 0) != 0)
            {
                lua_settop(L, top);
                return -1;
            }
            std::size_t dumped_len = 0;
            const char* dumped_text = lua_tolstring(L, -1, &dumped_len);
            if (dumped_text == nullptr)
            {
                lua_settop(L, top);
                return -1;
            }
            std::string data(dumped_text, dumped_len);
            lua_settop(L, top);
            if (data.size() < 12)
            {
                return -1;
            }
            if (static_cast<unsigned char>(data[0]) != 0x1b || data[1] != 'L' || data[2] != 'u' || data[3] != 'a')
            {
                return -1;
            }
            if (static_cast<unsigned char>(data[4]) != 0x51)
            {
                return -1;
            }
            bool little_endian = static_cast<unsigned char>(data[6]) != 0;
            int int_size = static_cast<unsigned char>(data[7]);
            int size_t_size = static_cast<unsigned char>(data[8]);
            if (int_size <= 0 || int_size > 8 || size_t_size <= 0 || size_t_size > 8)
            {
                return -1;
            }
            auto read_unsigned = [&](std::size_t offset, int bytes, bool& ok) -> std::uint64_t {
                if (offset + static_cast<std::size_t>(bytes) > data.size())
                {
                    ok = false;
                    return 0;
                }
                std::uint64_t value = 0;
                if (little_endian)
                {
                    for (int i = bytes - 1; i >= 0; --i)
                    {
                        value = (value << 8) | static_cast<unsigned char>(data[offset + static_cast<std::size_t>(i)]);
                    }
                }
                else
                {
                    for (int i = 0; i < bytes; ++i)
                    {
                        value = (value << 8) | static_cast<unsigned char>(data[offset + static_cast<std::size_t>(i)]);
                    }
                }
                return value;
            };
            bool ok = true;
            std::size_t offset = 12;
            std::uint64_t source_size = read_unsigned(offset, size_t_size, ok);
            if (!ok)
            {
                return -1;
            }
            offset += static_cast<std::size_t>(size_t_size);
            if (source_size > data.size() - offset)
            {
                return -1;
            }
            offset += static_cast<std::size_t>(source_size);
            offset += static_cast<std::size_t>(int_size) * 2;
            if (offset + 2 > data.size())
            {
                return -1;
            }
            return static_cast<int>(static_cast<unsigned char>(data[offset + 1]));
        }
#endif

        inline int lua_function_arity(lua_State* L, int func_index, bool* is_vararg = nullptr)
        {
            if (is_vararg != nullptr)
            {
                *is_vararg = true;
            }
            int nparams = lua_arity_from_debug(L, func_index, is_vararg);
            if (nparams >= 0)
            {
                return nparams;
            }
#if defined(DYN_SOL_USE_LUA51)
            return lua_arity_from_dump(L, func_index);
#else
            return -1;
#endif
        }

        inline int take_handler(lua_State* L, int index, const char* name)
        {
            if (!lua_istable(L, index))
            {
                return LUA_NOREF;
            }
            lua_getfield(L, index, name);
            if (lua_isfunction(L, -1))
            {
                return luaL_ref(L, LUA_REGISTRYINDEX);
            }
            lua_pop(L, 1);
            return LUA_NOREF;
        }

        inline bool table_bool(lua_State* L, int index, const char* name, bool fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            bool value = fallback;
            if (lua_type(L, -1) == LUA_TBOOLEAN)
            {
                value = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);
            return value;
        }

        inline bool table_string(lua_State* L, int index, const char* name, std::string& out)
        {
            if (!lua_istable(L, index))
            {
                return false;
            }
            lua_getfield(L, index, name);
            bool ok = false;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                out.assign(value, len);
                ok = true;
            }
            lua_pop(L, 1);
            return ok;
        }

        inline long table_integer(lua_State* L, int index, const char* name, long fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            long value = fallback;
            long long parsed = 0;
            if (lua_to_int64(L, -1, parsed))
            {
                if (parsed < std::numeric_limits<long>::min())
                {
                    value = std::numeric_limits<long>::min();
                }
                else if (parsed > std::numeric_limits<long>::max())
                {
                    value = std::numeric_limits<long>::max();
                }
                else
                {
                    value = static_cast<long>(parsed);
                }
            }
            lua_pop(L, 1);
            return value;
        }

        inline void read_header_table(lua_State* L, int index, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (!lua_istable(L, index))
            {
                return;
            }
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) == LUA_TSTRING && lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t key_len = 0;
                    std::size_t value_len = 0;
                    const char* key = lua_tolstring(L, -2, &key_len);
                    const char* value = lua_tolstring(L, -1, &value_len);
                    if (key != nullptr)
                    {
                        out.emplace_back(std::string(key, key_len), std::string(value != nullptr ? value : "", value != nullptr ? value_len : 0));
                    }
                }
                lua_pop(L, 1);
            }
        }

        inline void read_nested_headers(lua_State* L, int index, std::vector<std::pair<std::string, std::string>>& out)
        {
            if (!lua_istable(L, index))
            {
                return;
            }
            lua_getfield(L, index, "headers");
            if (lua_istable(L, -1))
            {
                read_header_table(L, lua_gettop(L), out);
            }
            lua_pop(L, 1);
        }

        inline void push_string(lua_State* L, const std::string& value)
        {
            lua_pushlstring(L, value.data(), value.size());
        }

        inline void push_headers(lua_State* L, const std::vector<std::pair<std::string, std::string>>& headers)
        {
            lua_createtable(L, 0, static_cast<int>(headers.size()));
            for (const auto& entry : headers)
            {
                lua_pushlstring(L, entry.first.data(), entry.first.size());
                push_string(L, entry.second);
                lua_rawset(L, -3);
            }
        }

        template<typename PushArgs> inline void call_ref(lua_State* L, int ref, PushArgs&& push_args)
        {
            if (ref == LUA_NOREF || ref == LUA_REFNIL)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            int nargs = 0;
            if constexpr (!std::is_same_v<std::decay_t<PushArgs>, std::nullptr_t>)
            {
                nargs = push_args(L);
            }
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        template<typename PushArgs> inline void invoke_aux_self(lua_State* L, const std::shared_ptr<AuxHandle>& h, int ref, PushArgs&& push_args)
        {
            if (h->closed.load() || ref == LUA_NOREF || ref == LUA_REFNIL || h->self_ref == LUA_NOREF)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            if (!push_self_reference(L, h->self_ref))
            {
                lua_settop(L, top);
                return;
            }
            int nargs = 1;
            if constexpr (!std::is_same_v<std::decay_t<PushArgs>, std::nullptr_t>)
            {
                nargs += push_args(L);
            }
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        template<typename Box, typename Dtor> inline void* new_userdata_box(lua_State* L, Dtor dtor)
        {
#if defined(DYN_SOL_USE_LUAU)
            return lua_newuserdatadtor(L, sizeof(Box), dtor);
#else
            (void)dtor;
    #if defined(DYN_SOL_USE_LUA54)
            return lua_newuserdatauv(L, sizeof(Box), 0);
    #else
            return lua_newuserdata(L, sizeof(Box));
    #endif
#endif
        }

        template<typename Box> void simple_box_luau_dtor(lua_State*, void* memory)
        {
            static_cast<Box*>(memory)->~Box();
        }

        template<typename T> void deferred_state_cleanup(const std::shared_ptr<T>& state)
        {
            if (!state)
            {
                return;
            }
            if constexpr (requires(T& value) { value.gc_cleanup; })
            {
                if (!state->gc_cleanup)
                {
                    return;
                }
            }
            if constexpr (requires(T& value) { value.cleaned.exchange(true); })
            {
                if (state->cleaned.exchange(true))
                {
                    return;
                }
                state->closed.store(true);
            }
            else
            {
                if (state->closed.exchange(true))
                {
                    return;
                }
            }
            auto rt = state->runtime.lock();
            if (!rt)
            {
                return;
            }
            rt->defer_gc_cleanup([state](lua_State* owner) {
                if (owner == nullptr)
                {
                    return;
                }
                state->stop_transport();
                state->release_refs(owner);
                if (auto locked = state->runtime.lock())
                {
                    locked->remove_aux_handle(state->id, owner);
                }
            });
        }

        template<typename T> void state_box_luau_dtor(lua_State*, void* memory)
        {
            StateBox<T>* box = static_cast<StateBox<T>*>(memory);
            std::shared_ptr<T> state = std::move(box->state);
            box->~StateBox<T>();
            deferred_state_cleanup(state);
        }

        template<typename T> void push_state_userdata(lua_State* L, const std::shared_ptr<T>& state, const char* metatable, bool weak = true)
        {
            void* memory = new_userdata_box<StateBox<T>>(L, &state_box_luau_dtor<T>);
            new (memory) StateBox<T>{ state };
            lua_getfield(L, LUA_REGISTRYINDEX, metatable);
            lua_setmetatable(L, -2);
            state->self_ref = register_self_reference(L, -1, weak);
        }

        template<typename T> int state_gc(lua_State* L)
        {
            StateBox<T>* box = static_cast<StateBox<T>*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                std::shared_ptr<T> state = box->state;
                if (state && !state->closed.exchange(true))
                {
                    state->stop_transport();
                    state->release_refs(L);
                    if (auto rt = state->runtime.lock())
                    {
                        rt->remove_aux_handle(state->id, L);
                    }
                }
                box->~StateBox<T>();
            }
            return 0;
        }

    } // namespace lua_util
} // namespace selenite
