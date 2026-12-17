#pragma once

#include "dyn_sol/dyn_sol.hpp"

namespace selenite
{
    void buffer_setup_metatable(lua_State* L);

    int buffer_new(lua_State* L);
} // namespace selenite
