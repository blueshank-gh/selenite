#pragma once

#include "selenite_runtime.hpp"

namespace selenite
{
    void net_setup_metatables(lua_State* L);

    int http_call(lua_State* L);
    int http_get(lua_State* L);
    int http_post(lua_State* L);
    int http_put(lua_State* L);
    int http_delete(lua_State* L);
    int http_head(lua_State* L);
    int http_options(lua_State* L);
    int http_patch(lua_State* L);
    int http_serve(lua_State* L);
    int http_router(lua_State* L);
    int http_stream(lua_State* L);

    int http_session_register_hook(lua_State* L);
    int http_session_set_cookie(lua_State* L);

    int ws_connect(lua_State* L);
    int ws_listen(lua_State* L);
} // namespace selenite
