#pragma once

#include "selenite_runtime.hpp"

#include <string>

namespace selenite
{
    void sql_setup_metatables(lua_State* L);

    void sql_push_null(lua_State* L);

    bool sql_is_null(lua_State* L, int index);

    bool sql_read_bytes(lua_State* L, int index, std::string& out);

    int sql_bytes(lua_State* L);

#if SELENITE_ENABLE_POSTGRES
    void sql_postgres_setup_metatables(lua_State* L);
    int sql_postgres_connect(lua_State* L);
#endif

#if SELENITE_ENABLE_MYSQL
    void sql_mysql_setup_metatables(lua_State* L);
    int sql_mysql_connect(lua_State* L);
#endif
} // namespace selenite
