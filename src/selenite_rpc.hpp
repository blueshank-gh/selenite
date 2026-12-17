#pragma once

#include "selenite_runtime.hpp"

namespace selenite
{
    void rpc_setup_metatables(lua_State* L);

    int rpc_serve(lua_State* L);
    int rpc_client(lua_State* L);
} // namespace selenite
