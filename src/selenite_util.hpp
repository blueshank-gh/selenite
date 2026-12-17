#pragma once

#include "dyn_sol/dyn_sol.hpp"

namespace selenite
{
    int util_uuid(lua_State* L);
    int util_url_parse(lua_State* L);
    int util_url_encode(lua_State* L);
    int util_url_decode(lua_State* L);
    int util_address_resolve(lua_State* L);
} // namespace selenite
