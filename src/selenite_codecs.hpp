#pragma once

#include "dyn_sol/dyn_sol.hpp"

#include <string>

namespace selenite
{
    int json_encode(lua_State* L);
    int json_decode(lua_State* L);

    bool json_encode_value(lua_State* L, int index, bool pretty, bool sort_keys, std::string& out, std::string& error, std::string* code = nullptr);

    int xml_parse(lua_State* L);
    int xml_encode(lua_State* L);

    int hex_encode(lua_State* L);
    int hex_decode(lua_State* L);

    int base64_encode(lua_State* L);
    int base64_decode(lua_State* L);
    int base64_xencode(lua_State* L);
    int base64_xdecode(lua_State* L);
} // namespace selenite
