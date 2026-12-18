#pragma once

#include "selenite_runtime.hpp"

namespace selenite
{
    void nats_setup_metatables(lua_State* L);

    int nats_connect(lua_State* L);

    int nats_jetstream(lua_State* L);

    int nats_kv(lua_State* L);

    int nats_object_store(lua_State* L);
} // namespace selenite
