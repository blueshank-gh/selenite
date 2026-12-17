#include "dyn_sol/dyn_sol_core.hpp"

#include <cstdio>
#include <cstring>
#include <string>

static void print_list(const char* label, const std::vector<std::string>& names)
{
    if (names.empty())
    {
        return;
    }
    std::printf("%s", label);
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        std::printf("%s%s", (i == 0) ? "" : ", ", names[i].c_str());
    }
    std::printf("\n");
}

static const char* base_name(const char* path)
{
    const char* base = path;
    for (const char* p = path; p != nullptr && *p != '\0'; ++p)
    {
        if (*p == '/' || *p == '\\')
        {
            base = p + 1;
        }
    }
    return base;
}

static int run_discover(const char* path)
{
    std::string err;
    if (!dyn_sol::load_from_path(path, &err) || !dyn_sol::is_loaded())
    {
        std::printf("FAIL: could not preload %s: %s\n", path, err.c_str());
        return 1;
    }

    dyn_sol::unload();
    std::string wrong = "no_such_directory/";
    wrong += base_name(path);
    if (!dyn_sol::handle_from_path(wrong.c_str(), &err) || !dyn_sol::is_loaded())
    {
        std::printf("FAIL: basename discovery failed for %s via %s: %s\n", path, wrong.c_str(), err.c_str());
        return 1;
    }
    std::printf("OK: basename discovery resolved %s through a wrong path\n", base_name(path));

    dyn_sol::unload();
    if (!dyn_sol::handle_from_self(&err) || !dyn_sol::is_loaded())
    {
        std::printf("FAIL: self discovery failed for %s: %s\n", path, err.c_str());
        return 1;
    }
    std::printf("OK: self discovery resolved %s from a loaded module\n", base_name(path));

    std::string capability;
    if (dyn_sol::capability_check(&capability))
    {
        std::printf("capability: OK\n");
    }
    else
    {
        std::printf("FAIL: capability: %s\n", capability.c_str());
        return 1;
    }

    return 0;
}

int main(int argc, char** argv)
{
    const char* path = nullptr;
    bool discover = false;

    dyn_sol::unload();
    std::string before_load;
    if (dyn_sol::capability_check(&before_load))
    {
        std::printf("FAIL: capability check passed without a bound Lua runtime\n");
        return 1;
    }
    std::printf("OK: capability check fails before load: %s\n", before_load.c_str());

    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--lua") == 0 && i + 1 < argc)
        {
            path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--discover") == 0)
        {
            discover = true;
        }
        else if (argv[i][0] != '-')
        {
            path = argv[i];
        }
    }

    if (path == nullptr || path[0] == '\0')
    {
        std::printf("SKIP: no Lua shared library discovered or provided (set SELENITE_TEST_LUA)\n");
        return 0;
    }

    if (discover)
    {
        return run_discover(path);
    }

    std::string err;
    bool bound = dyn_sol::load_from_path(path, &err);

    if (!dyn_sol::is_loaded())
    {
        std::printf("FAIL: could not resolve core Lua symbols from %s: %s\n", path, err.c_str());
        return 1;
    }

    std::printf("OK: resolved core Lua symbols from %s\n", path);

    if (!bound)
    {
        std::printf("NOTE: version-specific symbols unresolved: %s\n", err.c_str());
    }

    print_list("unresolved: ", dyn_sol::unresolved_symbols());

    std::string capability;
    if (dyn_sol::capability_check(&capability))
    {
        std::printf("capability: OK\n");
    }
    else
    {
        std::printf("FAIL: capability: %s\n", capability.c_str());
        return 1;
    }

    return 0;
}
