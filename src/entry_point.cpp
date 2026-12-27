#define NOMINMAX
#if defined(_WIN32)
    #include <windows.h>
#elif defined(__linux__)
    #include <dlfcn.h>
    #include <sys/mman.h>
#endif

#include "dyn_sol/dyn_sol.hpp"

#include <cstdio>
#include <exception>
#include <string>

#if defined(__linux__) && defined(__GNUC__) && !defined(__clang__)
    #include <unwind.h>
#endif

namespace
{
#if defined(__linux__) && defined(__GNUC__) && !defined(__clang__)
    void ensure_static_unwind_tables()
    {
        static const bool initialized = []() {
            _Unwind_Backtrace([](_Unwind_Context*, void*) -> _Unwind_Reason_Code { return _URC_END_OF_STACK; }, nullptr);
            return true;
        }();
        (void)initialized;
    }
#else
    void ensure_static_unwind_tables()
    {
    }
#endif

    void report_error(const std::string& message)
    {
        std::fwrite("ERR: ", 1, 5, stderr);
        std::fwrite(message.data(), 1, message.size(), stderr);
        std::fputc('\n', stderr);
        std::fflush(stderr);
    }
} // namespace

#if defined(_WIN32)
    #define SELENITE_EXPORT extern "C" __declspec(dllexport)
#else
    #define SELENITE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace selenite
{
    int module_open(lua_State* L);
    int module_close(lua_State* L);
} // namespace selenite

// Universal luaopen for general lua implementations
SELENITE_EXPORT int luaopen_selenite(lua_State* L)
{
    ensure_static_unwind_tables();
    bool failed = false;
    int result = 0;
    {
        std::string message;
        try
        {
            std::string err;
            if (!dyn_sol::is_loaded() && !dyn_sol::handle_from_self(&err))
            {
                message = "selenite: unable to fetch lua binary - " + err;
                failed = true;
            }
            else
            {
                std::string capability_error;
                if (!dyn_sol::capability_check(&capability_error))
                {
                    message = "selenite: " + capability_error;
                    failed = true;
                }
                else
                {
                    result = selenite::module_open(L);
                }
            }
        }
        catch (const std::exception& exception)
        {
            message = std::string("selenite: ") + exception.what();
            failed = true;
        }
        catch (...)
        {
            message = "selenite: unknown error";
            failed = true;
        }
        if (failed)
        {
            report_error(message);
            lua_pushlstring(L, message.data(), message.size());
        }
    }
    if (failed)
    {
        lua_error(L);
        return 0;
    }
    return result;
}

// For a niche community called garry's mod to test LJ compatibility
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    #ifdef _WIN32
        #define GMOD_DLL_EXPORT extern "C" __declspec(dllexport)
    #else
        #define GMOD_DLL_EXPORT extern "C" __attribute__((visibility("default")))
    #endif

    #if defined(__linux__)
        #if defined(__x86_64__) || defined(_M_X64)
            #define GM_BINARY "bin/linux64/lua_shared.so"
            #define GM_BINARY_SECONDARY "garrysmod/bin/lua_shared_srv.so"
        #elif defined(__i386__) || defined(_M_IX86)
            #define GM_BINARY "bin/linux32/lua_shared.so"
            #define GM_BINARY_SECONDARY "garrysmod/bin/lua_shared_srv.so"
        #endif
    #else
        #if defined(__x86_64__) || defined(_M_X64)
            #define GM_BINARY "bin/win64/lua_shared.dll"
            #define GM_BINARY_SECONDARY "garrysmod/bin/lua_shared.dll"
        #elif defined(__i386__) || defined(_M_IX86)
            #define GM_BINARY "bin/lua_shared.dll"
            #define GM_BINARY_SECONDARY "garrysmod/bin/lua_shared.dll"
        #endif
    #endif

GMOD_DLL_EXPORT int gmod13_open([[maybe_unused]] lua_State* L)
{
    ensure_static_unwind_tables();
    bool failed = false;
    {
        std::string message;
        try
        {
            std::string err;
            if (!dyn_sol::is_loaded() && !dyn_sol::handle_from_self(&err) && !dyn_sol::handle_from_path(GM_BINARY, &err)
                && !dyn_sol::handle_from_path(GM_BINARY_SECONDARY, &err))
            {
                message = "selenite: unable to fetch lua binary - " + err;
                failed = true;
            }
            else
            {
                std::string capability_error;
                if (!dyn_sol::capability_check(&capability_error))
                {
                    message = "selenite: " + capability_error;
                    failed = true;
                }
                else
                {
                    selenite::module_open(L);
                }
            }
        }
        catch (const std::exception& exception)
        {
            message = std::string("selenite: ") + exception.what();
            failed = true;
        }
        catch (...)
        {
            message = "selenite: unknown error";
            failed = true;
        }
        if (failed)
        {
            report_error(message);
            lua_pushlstring(L, message.data(), message.size());
        }
    }
    if (failed)
    {
        lua_error(L);
        return 0;
    }
    return 0;
}

GMOD_DLL_EXPORT int gmod13_close([[maybe_unused]] lua_State* L)
{
    return selenite::module_close(L);
}
#endif
