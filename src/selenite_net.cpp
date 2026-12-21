#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    void net_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, "selenite.http.request") != 0)
        {
            lua_pushcclosure(L, &http_request_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_request_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.server") != 0)
        {
            lua_pushcclosure(L, &http_server_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_server_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.stream") != 0)
        {
            lua_pushcclosure(L, &http_stream_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_stream_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.response") != 0)
        {
            lua_pushcclosure(L, &http_response_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_response_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.next") != 0)
        {
            lua_pushcclosure(L, &http_next_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.chainlink") != 0)
        {
            lua_pushcclosure(L, &http_chain_link_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        lua_newtable(L);
        lua_createtable(L, 0, 1);
        lua_pushstring(L, "k");
        lua_setfield(L, -2, "__mode");
        lua_setmetatable(L, -2);
        lua_setfield(L, LUA_REGISTRYINDEX, "selenite.http.chainlinks");

        lua_newtable(L);
        lua_setfield(L, LUA_REGISTRYINDEX, "selenite.http.request_json_fns");
        lua_newtable(L);
        lua_setfield(L, LUA_REGISTRYINDEX, "selenite.http.request_form_fns");

        if (luaL_newmetatable(L, "selenite.http.group") != 0)
        {
            lua_pushcclosure(L, &http_group_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_group_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.http.router") != 0)
        {
            lua_pushcclosure(L, &http_router_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &http_router_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.ws.socket") != 0)
        {
            lua_pushcclosure(L, &ws_socket_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &ws_socket_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.ws.handshake") != 0)
        {
            lua_pushcclosure(L, &ws_handshake_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &ws_handshake_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, "selenite.ws.server") != 0)
        {
            lua_pushcclosure(L, &ws_server_index, 0);
            lua_setfield(L, -2, "__index");
            lua_pushcclosure(L, &ws_server_gc, 0);
            lua_setfield(L, -2, "__gc");
        }
        lua_pop(L, 1);
    }
} // namespace selenite
