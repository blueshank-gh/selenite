#pragma once

#include "selenite_runtime.hpp"

namespace selenite
{
    void rtc_setup_metatables(lua_State* L);

    int rtc_peer(lua_State* L);

    void rtc_cleanup_if_idle();
} // namespace selenite
