#pragma once

#include "selenite_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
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

        inline int lua_arity_from_debug(lua_State* L, int func_index)
        {
            int top = lua_gettop(L);
            lua_getglobal(L, "debug");
            if (lua_istable(L, -1))
            {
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
                        lua_settop(L, top);
                        return nparams;
                    }
                }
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

        inline int lua_function_arity(lua_State* L, int func_index)
        {
            int nparams = lua_arity_from_debug(L, func_index);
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
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                value = static_cast<long>(lua_tointeger(L, -1));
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
                push_string(L, entry.second);
                lua_setfield(L, -2, entry.first.c_str());
            }
        }

        inline void call_ref(lua_State* L, int ref, const std::function<int(lua_State*)>& push_args)
        {
            if (ref == LUA_NOREF || ref == LUA_REFNIL)
            {
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
            int nargs = push_args ? push_args(L) : 0;
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        inline void invoke_aux_self(lua_State* L, const std::shared_ptr<AuxHandle>& h, int ref, const std::function<int(lua_State*)>& push_args)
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
            int nargs = 1 + (push_args ? push_args(L) : 0);
            pcall_callback(L, nargs, 0, "callback");
            lua_settop(L, top);
        }

        template<typename T> void push_state_userdata(lua_State* L, const std::shared_ptr<T>& state, const char* metatable, bool weak = true)
        {
#if defined(DYN_SOL_USE_LUA54)
            void* memory = lua_newuserdatauv(L, sizeof(StateBox<T>), 0);
#else
            void* memory = lua_newuserdata(L, sizeof(StateBox<T>));
#endif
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
