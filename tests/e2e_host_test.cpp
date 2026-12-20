#define NOMINMAX
#if defined(_WIN32)
    #include <windows.h>
#else
    #include <dlfcn.h>
    #include <unistd.h>
#endif

#include "dyn_sol/dyn_sol.hpp"

#include <asio.hpp>

#include <array>
#include <cerrno>
#include <cstdio>
#include <deque>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#ifndef SELENITE_HOST_VERSION
    #define SELENITE_HOST_VERSION 51
#endif

namespace
{
    int detect_runtime_version(const std::string& name)
    {
        std::string lower = name;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (lower.find("luau") != std::string::npos)
            return 750;
        if (lower.find("55") != std::string::npos)
            return 55;
        if (lower.find("54") != std::string::npos)
            return 54;
        if (lower.find("53") != std::string::npos)
            return 53;
        if (lower.find("52") != std::string::npos)
            return 52;
        if (lower.find("51") != std::string::npos || lower.find("jit") != std::string::npos)
            return 51;
        return 0;
    }

    const char* version_label(int version)
    {
        switch (version)
        {
            case 52:
                return "5.2";
            case 53:
                return "5.3";
            case 54:
                return "5.4";
            case 55:
                return "5.5";
            case 750:
                return "Luau";
            default:
                return "5.1/LuaJIT";
        }
    }

    struct StreamConnection : std::enable_shared_from_this<StreamConnection>
    {
        asio::ip::tcp::socket socket;
        std::string read_buffer;
        std::array<char, 4096> read_storage{};
        std::deque<std::string> writes;
        std::size_t write_index = 0;
        bool writing = false;
        bool headers_done = false;

        explicit StreamConnection(asio::ip::tcp::socket sock)
            : socket(std::move(sock))
        {
        }

        void start()
        {
            read_more();
        }

        void read_more()
        {
            auto self = shared_from_this();
            socket.async_read_some(asio::buffer(read_storage), [self](const asio::error_code& ec, std::size_t bytes) {
                if (ec)
                {
                    self->close();
                    return;
                }
                self->read_buffer.append(self->read_storage.data(), bytes);
                if (self->read_buffer.find("\r\n\r\n") == std::string::npos)
                {
                    if (self->read_buffer.size() > 65536)
                    {
                        self->close();
                        return;
                    }
                    self->read_more();
                    return;
                }
                self->headers_done = true;
                self->queue_response();
            });
        }

        void queue_response()
        {
            writes.push_back(
                "HTTP/1.1 200 OK\r\nx-stream: yes\r\nTransfer-Encoding: chunked\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n");
            writes.push_back("6\r\nalpha-\r\n");
            writes.push_back("5\r\nbeta-\r\n");
            writes.push_back("5\r\ngamma\r\n");
            writes.push_back("0\r\n\r\n");
            write_next();
        }

        void write_next()
        {
            if (writing || writes.empty())
            {
                close();
                return;
            }
            writing = true;
            auto self = shared_from_this();
            asio::async_write(socket, asio::buffer(writes.front()), [self](const asio::error_code& ec, std::size_t) {
                self->writing = false;
                if (ec)
                {
                    self->close();
                    return;
                }
                self->writes.pop_front();
                if (self->writes.empty())
                {
                    self->close();
                    return;
                }
                self->write_next();
            });
        }

        void close()
        {
            asio::error_code ec;
            socket.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
            socket.close(ec);
        }
    };

    struct StreamServer
    {
        asio::io_context io;
        asio::ip::tcp::acceptor acceptor{ io };
        std::thread thread;
        int port = 0;
        bool running = false;

        bool start(const char* host)
        {
            asio::error_code ec;
            asio::ip::address address = asio::ip::make_address(host, ec);
            if (ec)
            {
                return false;
            }
            asio::ip::tcp::endpoint endpoint(address, 0);
            acceptor.open(endpoint.protocol(), ec);
            if (ec)
            {
                return false;
            }
            acceptor.set_option(asio::socket_base::reuse_address(true), ec);
            if (ec)
            {
                return false;
            }
            acceptor.bind(endpoint, ec);
            if (ec)
            {
                return false;
            }
            acceptor.listen(64, ec);
            if (ec)
            {
                return false;
            }
            port = acceptor.local_endpoint(ec).port();
            if (ec || port <= 0)
            {
                return false;
            }
            running = true;
            accept_next();
            thread = std::thread([this]() { io.run(); });
            return true;
        }

        void accept_next()
        {
            acceptor.async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket socket) {
                if (ec)
                {
                    return;
                }
                auto connection = std::make_shared<StreamConnection>(std::move(socket));
                connection->start();
                accept_next();
            });
        }

        void stop()
        {
            if (!running)
            {
                return;
            }
            running = false;
            asio::error_code ec;
            acceptor.close(ec);
            io.stop();
            if (thread.joinable())
            {
                thread.join();
            }
        }

        ~StreamServer()
        {
            stop();
        }
    };
#if defined(_WIN32)
    using library_handle = HMODULE;

    library_handle open_library(const char* path)
    {
        return LoadLibraryA(path);
    }

    void* find_symbol(library_handle handle, const char* name)
    {
        return reinterpret_cast<void*>(GetProcAddress(handle, name));
    }
#else
    using library_handle = void*;

    library_handle open_library(const char* path)
    {
        return dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }

    void* find_symbol(library_handle handle, const char* name)
    {
        return dlsym(handle, name);
    }
#endif

    std::string executable_dir(const char* argv0)
    {
#if defined(_WIN32)
        char buffer[MAX_PATH] = {};
        DWORD len = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
        std::string path(buffer, buffer + (len < MAX_PATH ? len : MAX_PATH));
#else
        char buffer[4096] = {};
        ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        std::string path(buffer, buffer + (len > 0 ? len : 0));
        if (path.empty())
        {
            path = argv0;
        }
#endif
        std::size_t slash = path.find_last_of("/\\");
        if (slash == std::string::npos)
        {
            return ".";
        }
        return path.substr(0, slash);
    }

    const char* env_or_null(const char* name)
    {
        const char* value = std::getenv(name);
        if (value == nullptr || value[0] == '\0')
        {
            return nullptr;
        }
        return value;
    }

    using module_open_function = int (*)(lua_State*);
    module_open_function g_luau_module_open = nullptr;

    int luau_package_loadlib(lua_State* L)
    {
        const char* symbol = lua_tostring(L, 2);
        if (g_luau_module_open != nullptr && symbol != nullptr && std::strcmp(symbol, "luaopen_selenite") == 0)
        {
            lua_pushcclosure(L, g_luau_module_open, 0);
            return 1;
        }
        lua_pushnil(L);
        lua_pushstring(L, "module not found");
        return 2;
    }

    int luau_require(lua_State* L)
    {
        std::size_t len = 0;
        const char* name = luaL_checklstring(L, 1, &len);
        if (name == nullptr)
        {
            lua_pushnil(L);
            return 1;
        }
        int top = lua_gettop(L);
        lua_getglobal(L, "package");
        lua_getfield(L, -1, "loaded");
        int loaded = lua_gettop(L);
        lua_getfield(L, loaded, name);
        if (lua_type(L, -1) != LUA_TNIL)
        {
            return 1;
        }
        lua_pop(L, 1);
        lua_getfield(L, -2, "preload");
        lua_getfield(L, -1, name);
        if (lua_type(L, -1) != LUA_TFUNCTION)
        {
            lua_settop(L, top);
            lua_pushnil(L);
            return 1;
        }
        lua_pushlstring(L, name, len);
        lua_call(L, 1, 1);
        lua_pushvalue(L, -1);
        lua_setfield(L, loaded, name);
        return 1;
    }

    int luau_os_getenv(lua_State* L)
    {
        const char* name = lua_tostring(L, 1);
        if (name == nullptr)
        {
            lua_pushnil(L);
            return 1;
        }
        const char* value = std::getenv(name);
        if (value == nullptr)
        {
            lua_pushnil(L);
        }
        else
        {
            lua_pushstring(L, value);
        }
        return 1;
    }

    int luau_collectgarbage(lua_State* L)
    {
        const char* option = lua_tostring(L, 1);
        if (option == nullptr || std::strcmp(option, "collect") == 0 || std::strcmp(option, "step") == 0)
        {
            lua_gc(L, LUA_GCCOLLECT, 0);
        }
        lua_pushinteger(L, 0);
        return 1;
    }

    int luau_io_file_read(lua_State* L)
    {
        lua_pushvalue(L, lua_upvalueindex(1));
        return 1;
    }

    int luau_io_file_close(lua_State* L)
    {
        return 0;
    }

    int luau_io_open(lua_State* L)
    {
        const char* path = lua_tostring(L, 1);
        if (path == nullptr)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid path");
            return 2;
        }
        FILE* file = std::fopen(path, "rb");
        if (file == nullptr)
        {
            lua_pushnil(L);
            lua_pushstring(L, std::strerror(errno));
            return 2;
        }
        std::string data;
        char buffer[4096];
        for (;;)
        {
            std::size_t got = std::fread(buffer, 1, sizeof(buffer), file);
            if (got > 0)
            {
                data.append(buffer, got);
            }
            if (got < sizeof(buffer))
            {
                break;
            }
        }
        std::fclose(file);
        lua_createtable(L, 0, 2);
        lua_pushlstring(L, data.data(), data.size());
        lua_pushcclosure(L, &luau_io_file_read, 1);
        lua_setfield(L, -2, "read");
        lua_pushcclosure(L, &luau_io_file_close, 0);
        lua_setfield(L, -2, "close");
        return 1;
    }

    void install_luau_shims(lua_State* L)
    {
        int top = lua_gettop(L);
        lua_newtable(L);
        int pkg = lua_gettop(L);
        lua_newtable(L);
        lua_setfield(L, pkg, "preload");
        lua_newtable(L);
        lua_setfield(L, pkg, "loaded");
        lua_pushcclosure(L, &luau_package_loadlib, 0);
        lua_setfield(L, pkg, "loadlib");
        lua_pushvalue(L, pkg);
        lua_setglobal(L, "package");
        lua_pushcclosure(L, &luau_require, 0);
        lua_setglobal(L, "require");
        lua_pushcclosure(L, &luau_collectgarbage, 0);
        lua_setglobal(L, "collectgarbage");
        lua_newtable(L);
        lua_pushcclosure(L, &luau_io_open, 0);
        lua_setfield(L, -2, "open");
        lua_setglobal(L, "io");
        lua_getglobal(L, "os");
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushvalue(L, -1);
            lua_setglobal(L, "os");
        }
        lua_pushcclosure(L, &luau_os_getenv, 0);
        lua_setfield(L, -2, "getenv");
        lua_pop(L, 1);
        lua_settop(L, top);
    }

    bool file_exists(const std::string& path)
    {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (f == nullptr)
        {
            return false;
        }
        std::fclose(f);
        return true;
    }

    std::string guess_module(const std::string& lua_path, const std::string& exe_dir)
    {
        std::string lower = lua_path;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        std::string tag = "vjit";
        if (lower.find("luau") != std::string::npos)
            tag = "vluau";
        else if (lower.find("55") != std::string::npos)
            tag = "v55";
        else if (lower.find("54") != std::string::npos)
            tag = "v54";
        else if (lower.find("53") != std::string::npos)
            tag = "v53";
        else if (lower.find("52") != std::string::npos)
            tag = "v52";
        else if (lower.find("51") != std::string::npos || lower.find("jit") != std::string::npos)
            tag = "vjit";

#if defined(_WIN32)
    #if defined(_WIN64)
        const char* arch = "win64";
    #else
        const char* arch = "win86";
    #endif
        const char* ext = ".dll";
#else
    #if defined(__aarch64__)
        const char* arch = "linuxarm64";
    #elif defined(__arm__)
        const char* arch = "linuxarm";
    #else
        const char* arch = "linux64";
    #endif
        const char* ext = ".so";
#endif
        std::string candidate = exe_dir + "/selenite_" + tag + "_" + arch + ext;
        if (file_exists(candidate))
        {
            return candidate;
        }
        return std::string();
    }
} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    std::string lua_path;
    std::string module_path;
    std::string script_path;
    bool want_stream_server = false;
    bool want_gmod_close = false;
    int cycles = 1;

    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--lua") == 0 && i + 1 < argc)
        {
            lua_path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--module") == 0 && i + 1 < argc)
        {
            module_path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--script") == 0 && i + 1 < argc)
        {
            script_path = argv[++i];
        }
        else if (std::strcmp(argv[i], "--stream-server") == 0)
        {
            want_stream_server = true;
        }
        else if (std::strcmp(argv[i], "--gmod-close") == 0)
        {
            want_gmod_close = true;
        }
        else if (std::strcmp(argv[i], "--cycles") == 0 && i + 1 < argc)
        {
            cycles = std::atoi(argv[++i]);
        }
    }
    if (cycles < 1)
    {
        std::printf("FAIL: --cycles must be positive\n");
        return 1;
    }

    if (lua_path.empty())
    {
        const char* env = env_or_null("SELENITE_TEST_LUA");
        if (env)
            lua_path = env;
    }
    if (module_path.empty())
    {
        const char* env = env_or_null("SELENITE_TEST_MODULE");
        if (env)
            module_path = env;
    }
    if (script_path.empty())
    {
        const char* env = env_or_null("SELENITE_TEST_SCRIPT");
        if (env)
            script_path = env;
    }

    if (lua_path.empty())
    {
        std::printf("SKIP: no Lua shared library provided. Pass --lua, -DSELENITE_TEST_LUA, or SELENITE_TEST_LUA.\n");
        return 0;
    }
    std::string lua_name = lua_path;
    std::size_t lua_name_slash = lua_name.find_last_of("/\\");
    if (lua_name_slash != std::string::npos)
    {
        lua_name = lua_name.substr(lua_name_slash + 1);
    }
    const int runtime_version = detect_runtime_version(lua_name);
    if (runtime_version != 0 && runtime_version != SELENITE_HOST_VERSION)
    {
        std::printf(
            "SKIP: this host and its DynSOL table are built for the Lua %s ABI; %s is a Lua %s runtime.\n", version_label(SELENITE_HOST_VERSION),
            lua_path.c_str(), version_label(runtime_version));
        return 0;
    }
    if (script_path.empty())
    {
        std::printf("FAIL: no script provided. Pass --script or SELENITE_TEST_SCRIPT.\n");
        return 1;
    }

    std::string exe_dir = executable_dir(argv[0]);
    if (module_path.empty())
    {
        module_path = guess_module(lua_path, exe_dir);
    }
    if (module_path.empty())
    {
        std::printf("FAIL: no module provided. Pass --module or SELENITE_TEST_MODULE.\n");
        return 1;
    }

    std::string error;
    if (!dyn_sol::load_from_path(lua_path.c_str(), &error) || !dyn_sol::is_loaded())
    {
        std::printf("FAIL: could not bind Lua from %s: %s\n", lua_path.c_str(), error.c_str());
        return 1;
    }

    std::printf("lua:    %s\n", lua_path.c_str());
    std::printf("module: %s\n", module_path.c_str());
    std::printf("script: %s\n", script_path.c_str());

    StreamServer stream_server;
    if (want_stream_server)
    {
        if (!stream_server.start("127.0.0.1"))
        {
            std::printf("FAIL: could not start the chunked stream server\n");
            return 1;
        }
    }

    library_handle module = open_library(module_path.c_str());
    if (module == nullptr)
    {
        std::printf("FAIL: could not load module %s\n", module_path.c_str());
        stream_server.stop();
        return 1;
    }
    using open_function = module_open_function;
    open_function module_open = reinterpret_cast<open_function>(find_symbol(module, "luaopen_selenite"));
    g_luau_module_open = module_open;
    if (module_open == nullptr)
    {
        std::printf("FAIL: module does not export luaopen_selenite\n");
        stream_server.stop();
        return 1;
    }

    std::ifstream script_stream(script_path, std::ios::binary);
    if (!script_stream)
    {
        std::printf("FAIL: could not open script %s\n", script_path.c_str());
        stream_server.stop();
        return 1;
    }
    std::string script_source((std::istreambuf_iterator<char>(script_stream)), std::istreambuf_iterator<char>());
    std::string chunk_name = "@" + script_path;

    std::printf("lua:    %s\n", lua_path.c_str());
    std::printf("module: %s\n", module_path.c_str());
    std::printf("script: %s\n", script_path.c_str());

    for (int cycle = 0; cycle < cycles; ++cycle)
    {
        lua_State* L = luaL_newstate();
        if (L == nullptr)
        {
            std::printf("FAIL: luaL_newstate returned null\n");
            stream_server.stop();
            return 1;
        }
        luaL_openlibs(L);
#if SELENITE_HOST_VERSION == 750
        install_luau_shims(L);
#endif

        if (want_stream_server)
        {
            lua_pushinteger(L, stream_server.port);
            lua_setglobal(L, "COMM_STREAM_PORT");
        }

        int results = module_open(L);
        if (results != 1)
        {
            std::printf("FAIL: luaopen_selenite did not return the module table\n");
            lua_close(L);
            stream_server.stop();
            return 1;
        }
        lua_pop(L, 1);

        lua_getglobal(L, "selenite");
        bool selenite_present = lua_istable(L, -1) != 0;
        lua_pop(L, 1);
        if (!selenite_present)
        {
            std::printf("FAIL: global selenite table was not installed\n");
            lua_close(L);
            stream_server.stop();
            return 1;
        }

        lua_pushstring(L, module_path.c_str());
        lua_setglobal(L, "SELENITE_MODULE_PATH");

        if (luaL_loadbuffer(L, script_source.data(), script_source.size(), chunk_name.c_str()) != 0)
        {
            const char* message = lua_tolstring(L, -1, nullptr);
            std::printf("FAIL: could not load script: %s\n", message != nullptr ? message : "<non-string error>");
            lua_close(L);
            stream_server.stop();
            return 1;
        }

        int status = lua_pcall(L, 0, 0, 0);
        if (status != 0)
        {
            const char* message = lua_tolstring(L, -1, nullptr);
            std::printf("FAIL: script error: %s\n", message != nullptr ? message : "<non-string error>");
            lua_close(L);
            stream_server.stop();
            return 1;
        }

        if (want_gmod_close)
        {
            using close_function = int (*)(lua_State*);
            close_function module_close = reinterpret_cast<close_function>(find_symbol(module, "gmod13_close"));
            if (cycle == 0)
            {
                std::printf("gmod-close: %s\n", module_close != nullptr ? "invoked" : "not exported");
            }
            if (module_close != nullptr)
            {
                module_close(L);
            }
        }

        lua_close(L);
    }

    stream_server.stop();
    std::printf("E2E_PASS\n");
    return 0;
}
