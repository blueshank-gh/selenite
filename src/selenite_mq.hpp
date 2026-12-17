#pragma once

#include "selenite_runtime.hpp"

namespace selenite
{
    void mq_setup_metatables(lua_State* L);

    int mq_connect(lua_State* L);
} // namespace selenite
