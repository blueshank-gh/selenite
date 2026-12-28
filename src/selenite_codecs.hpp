#pragma once

#include "dyn_sol/dyn_sol.hpp"

#include <string>
#include <utility>
#include <vector>

namespace selenite
{
    int json_encode(lua_State* L);
    int json_decode(lua_State* L);
    int toml_encode(lua_State* L);
    int toml_decode(lua_State* L);
    int yaml_encode(lua_State* L);
    int yaml_decode(lua_State* L);

    bool json_encode_value(lua_State* L, int index, bool pretty, bool sort_keys, std::string& out, std::string& error, std::string* code = nullptr);

    int xml_parse(lua_State* L);
    int xml_encode(lua_State* L);

    int csv_encode(lua_State* L);
    int csv_decode(lua_State* L);
    int html_escape(lua_State* L);
    int form_encode(lua_State* L);
    int form_decode(lua_State* L);

    bool parse_form_urlencoded(const std::string& input, std::vector<std::pair<std::string, std::string>>& out, std::string& error);

    int hex_encode(lua_State* L);
    int hex_decode(lua_State* L);

    int base64_encode(lua_State* L);
    int base64_decode(lua_State* L);
    int base64_xencode(lua_State* L);
    int base64_xdecode(lua_State* L);
} // namespace selenite
