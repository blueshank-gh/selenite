#pragma once

#include "selenite_runtime.hpp"

namespace selenite
{
    void redis_setup_metatables(lua_State* L);

    int redis_connect(lua_State* L);
} // namespace selenite
