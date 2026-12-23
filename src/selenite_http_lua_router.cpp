#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        HttpRouterState* test_http_router_state(lua_State* L, int index)
        {
            if (lua_type(L, index) != LUA_TUSERDATA)
            {
                return nullptr;
            }
            if (!lua_getmetatable(L, index))
            {
                return nullptr;
            }
            luaL_getmetatable(L, "selenite.http.router");
            bool match = lua_rawequal(L, -1, -2) != 0;
            lua_pop(L, 2);
            if (!match)
            {
                return nullptr;
            }
            HttpRouterBox* box = static_cast<HttpRouterBox*>(lua_touserdata(L, index));
            return box != nullptr ? &box->state : nullptr;
        }

        void release_http_route_entry(lua_State* L, RouterEntry& entry)
        {
            for (int ref : entry.middleware_refs)
            {
                unref_ref(L, ref);
            }
            entry.middleware_refs.clear();
            for (int ref : entry.error_middleware_refs)
            {
                unref_ref(L, ref);
            }
            entry.error_middleware_refs.clear();
            unref_ref(L, entry.ref);
            entry.ref = LUA_NOREF;
        }

        void store_http_route(lua_State* L, const std::shared_ptr<HttpServerState>& state, RouterEntry&& entry)
        {
            for (auto& existing : state->routes)
            {
                if (existing.method == entry.method && existing.path == entry.path)
                {
                    release_http_route_entry(L, existing);
                    existing = std::move(entry);
                    return;
                }
            }
            state->routes.push_back(std::move(entry));
        }

        bool remove_http_route(lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& method, const std::string& path)
        {
            if (!state || state->closed.load())
            {
                return false;
            }
            const std::string route_method = ascii_upper(method);
            for (auto it = state->routes.begin(); it != state->routes.end(); ++it)
            {
                if (it->method == route_method && it->path == path)
                {
                    release_http_route_entry(L, *it);
                    state->routes.erase(it);
                    return true;
                }
            }
            return false;
        }

        void append_copied_handler(lua_State* L, int ref, std::vector<int>& target)
        {
            int copied = copy_lua_handler(L, ref);
            if (copied != LUA_NOREF)
            {
                target.push_back(copied);
            }
        }

        std::string join_http_router_path(const std::string& mount_path, const std::string& route_path)
        {
            std::string base = normalize_http_path_prefix(mount_path);
            if (base == "/")
            {
                base.clear();
            }
            std::string right = normalize_http_path_prefix(route_path);
            if (right.empty() || right == "/")
            {
                return base.empty() ? std::string("/") : base;
            }
            if (base.empty())
            {
                return right;
            }
            return base + right;
        }

        void mount_http_router(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& method, const std::string& path, int first_function,
            int router_index, const HttpRouterState& router)
        {
            if (!state || state->closed.load())
            {
                return;
            }
            const std::string mount_method = ascii_upper(method);
            for (const auto& route : router.routes)
            {
                std::string effective;
                if (mount_method == "*")
                {
                    effective = route.method;
                }
                else if (route.method == "*" || route.method == mount_method)
                {
                    effective = mount_method;
                }
                else
                {
                    continue;
                }
                RouterEntry entry;
                entry.method = std::move(effective);
                entry.path = join_http_router_path(path, route.path);
                entry.specificity = route_specificity(entry.path);
                entry.literal_path = entry.path.find_first_of("{}:?*") == std::string::npos;
                entry.any_method = entry.method == "*";
                entry.handler_arity = route.handler_arity;
                entry.handler_vararg = route.handler_vararg;
                for (int index = first_function; index < router_index; ++index)
                {
                    lua_pushvalue(L, index);
                    entry.middleware_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
                }
                for (const auto& middleware : router.middlewares)
                {
                    if (path_matches_prefix(route.path, middleware.prefix))
                    {
                        append_copied_handler(L, middleware.ref, entry.middleware_refs);
                    }
                }
                for (const auto& middleware : router.error_middlewares)
                {
                    if (path_matches_prefix(route.path, middleware.prefix))
                    {
                        append_copied_handler(L, middleware.ref, entry.error_middleware_refs);
                    }
                }
                for (int middleware_ref : route.middleware_refs)
                {
                    append_copied_handler(L, middleware_ref, entry.middleware_refs);
                }
                entry.ref = copy_lua_handler(L, route.ref);
                if (entry.ref == LUA_NOREF)
                {
                    release_http_route_entry(L, entry);
                    continue;
                }
                store_http_route(L, state, std::move(entry));
            }
        }

        void register_http_route(
            lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& method, const std::string& path, int first_function)
        {
            int last = lua_gettop(L);
            if (last < first_function)
            {
                luaL_checktype(L, first_function, LUA_TFUNCTION);
                return;
            }
            if (lua_is_removal_sentinel(L, last))
            {
                if (last != first_function)
                {
                    luaL_error(L, "route removal does not accept middleware");
                    return;
                }
                remove_http_route(L, state, method, path);
                return;
            }
            HttpRouterState* router = test_http_router_state(L, last);
            if (router != nullptr)
            {
                for (int index = first_function; index < last; ++index)
                {
                    luaL_checktype(L, index, LUA_TFUNCTION);
                }
                mount_http_router(L, state, method, path, first_function, last, *router);
                return;
            }
            for (int index = first_function; index <= last; ++index)
            {
                luaL_checktype(L, index, LUA_TFUNCTION);
            }
            if (!state || state->closed.load())
            {
                return;
            }
            RouterEntry entry;
            entry.method = ascii_upper(method);
            entry.path = path;
            entry.specificity = route_specificity(path);
            entry.literal_path = entry.path.find_first_of("{}:?*") == std::string::npos;
            entry.any_method = entry.method == "*";
            for (int index = first_function; index < last; ++index)
            {
                lua_pushvalue(L, index);
                entry.middleware_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
            }
            entry.handler_arity = lua_function_arity(L, last, &entry.handler_vararg);
            lua_pushvalue(L, last);
            entry.ref = luaL_ref(L, LUA_REGISTRYINDEX);
            store_http_route(L, state, std::move(entry));
        }

        void add_http_middleware(lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& prefix, int function_index)
        {
            luaL_checktype(L, function_index, LUA_TFUNCTION);
            if (!state || state->closed.load())
            {
                return;
            }
            int arity = lua_function_arity(L, function_index);
            lua_pushvalue(L, function_index);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            MiddlewareEntry entry;
            entry.prefix = normalize_http_path_prefix(prefix);
            entry.ref = ref;
            if (arity >= 4)
            {
                state->error_middlewares.push_back(std::move(entry));
            }
            else
            {
                state->middlewares.push_back(std::move(entry));
            }
        }

        int http_server_use(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::string prefix;
            int function_index = 2;
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, 2, &len);
                prefix.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                function_index = 3;
            }
            add_http_middleware(L, state, prefix, function_index);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_server_add_route(lua_State* L, const char* method)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 2, &path_len);
            register_http_route(L, state, method, std::string(path != nullptr ? path : "", path_len), 3);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_server_route(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 3, &path_len);
            register_http_route(
                L, state, std::string(method != nullptr ? method : "", method_len), std::string(path != nullptr ? path : "", path_len), 4);
            lua_pushvalue(L, 1);
            return 1;
        }

        struct HttpGroupBox
        {
            std::weak_ptr<HttpServerState> state;
            std::string prefix;
        };

        HttpGroupBox* check_http_group(lua_State* L, int index)
        {
            return static_cast<HttpGroupBox*>(luaL_checkudata(L, index, "selenite.http.group"));
        }

        void push_http_group(lua_State* L, const std::shared_ptr<HttpServerState>& state, const std::string& prefix)
        {
            void* memory = new_userdata_box<HttpGroupBox>(L, &simple_box_luau_dtor<HttpGroupBox>);
            new (memory) HttpGroupBox{ state, prefix };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.group");
            lua_setmetatable(L, -2);
        }

        int http_group_gc(lua_State* L)
        {
            HttpGroupBox* box = static_cast<HttpGroupBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~HttpGroupBox();
            }
            return 0;
        }

        int http_server_group(lua_State* L)
        {
            auto state = static_cast<StateBox<HttpServerState>*>(luaL_checkudata(L, 1, "selenite.http.server"))->state;
            std::size_t prefix_len = 0;
            const char* prefix = luaL_checklstring(L, 2, &prefix_len);
            luaL_checktype(L, 3, LUA_TFUNCTION);
            std::string normalized = normalize_http_path_prefix(prefix != nullptr ? std::string(prefix, prefix_len) : std::string());
            lua_pushvalue(L, 3);
            push_http_group(L, state, normalized);
            lua_call(L, 1, 0);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_use(lua_State* L)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::string subprefix;
            int function_index = 2;
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, 2, &len);
                subprefix.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                function_index = 3;
            }
            auto state = box->state.lock();
            if (state)
            {
                std::string prefix = subprefix.empty() ? box->prefix : join_http_path(box->prefix, subprefix);
                add_http_middleware(L, state, prefix, function_index);
            }
            else
            {
                luaL_checktype(L, function_index, LUA_TFUNCTION);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_add_route(lua_State* L, const char* method)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 2, &path_len);
            auto state = box->state.lock();
            std::string joined = join_http_path(box->prefix, std::string(path != nullptr ? path : "", path_len));
            register_http_route(L, state, method, joined, 3);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_route(lua_State* L)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 3, &path_len);
            auto state = box->state.lock();
            std::string joined = join_http_path(box->prefix, std::string(path != nullptr ? path : "", path_len));
            register_http_route(L, state, std::string(method != nullptr ? method : "", method_len), joined, 4);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_group(lua_State* L)
        {
            HttpGroupBox* box = check_http_group(L, 1);
            std::size_t prefix_len = 0;
            const char* prefix = luaL_checklstring(L, 2, &prefix_len);
            luaL_checktype(L, 3, LUA_TFUNCTION);
            auto state = box->state.lock();
            if (state)
            {
                std::string joined = join_http_path(box->prefix, prefix != nullptr ? std::string(prefix, prefix_len) : std::string());
                lua_pushvalue(L, 3);
                push_http_group(L, state, joined);
                lua_call(L, 1, 0);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_group_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "use") == 0)
                {
                    fn = &http_group_use;
                }
                else if (std::strcmp(key, "route") == 0)
                {
                    fn = &http_group_route;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "GET"); };
                }
                else if (std::strcmp(key, "post") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "POST"); };
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "PUT"); };
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "DELETE"); };
                }
                else if (std::strcmp(key, "patch") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "PATCH"); };
                }
                else if (std::strcmp(key, "head") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "HEAD"); };
                }
                else if (std::strcmp(key, "options") == 0)
                {
                    fn = [](lua_State* L) { return http_group_add_route(L, "OPTIONS"); };
                }
                else if (std::strcmp(key, "group") == 0)
                {
                    fn = &http_group_group;
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }

        void clear_http_router_refs(lua_State* L, HttpRouterState& state)
        {
            for (auto& route : state.routes)
            {
                for (int ref : route.middleware_refs)
                {
                    unref_ref(L, ref);
                }
                unref_ref(L, route.ref);
            }
            state.routes.clear();
            for (auto& entry : state.middlewares)
            {
                unref_ref(L, entry.ref);
            }
            state.middlewares.clear();
            for (auto& entry : state.error_middlewares)
            {
                unref_ref(L, entry.ref);
            }
            state.error_middlewares.clear();
        }

        void http_router_luau_dtor(lua_State*, void* memory)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(memory);
            HttpRouterState state = std::move(box->state);
            std::weak_ptr<Runtime> runtime = box->runtime;
            box->~HttpRouterBox();
            auto cleanup = [state = std::move(state)](lua_State* L) mutable { clear_http_router_refs(L, state); };
            if (auto rt = runtime.lock())
            {
                rt->defer_gc_cleanup(std::move(cleanup));
            }
            else
            {
                cleanup(nullptr);
            }
        }

        int http_router_new(lua_State* L)
        {
            void* memory = new_userdata_box<HttpRouterBox>(L, &http_router_luau_dtor);
            new (memory) HttpRouterBox{ {}, get_runtime(L) };
            luaL_getmetatable(L, "selenite.http.router");
            lua_setmetatable(L, -2);
            return 1;
        }

        int http_router_gc(lua_State* L)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                clear_http_router_refs(L, box->state);
                box->~HttpRouterBox();
            }
            return 0;
        }

        int http_router_use(lua_State* L)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(luaL_checkudata(L, 1, "selenite.http.router"));
            std::string prefix;
            int function_index = 2;
            if (lua_type(L, 2) == LUA_TSTRING)
            {
                std::size_t len = 0;
                const char* value = lua_tolstring(L, 2, &len);
                prefix.assign(value != nullptr ? value : "", value != nullptr ? len : 0);
                function_index = 3;
            }
            luaL_checktype(L, function_index, LUA_TFUNCTION);
            int arity = lua_function_arity(L, function_index);
            lua_pushvalue(L, function_index);
            MiddlewareEntry entry;
            entry.prefix = normalize_http_path_prefix(prefix);
            entry.ref = luaL_ref(L, LUA_REGISTRYINDEX);
            if (arity >= 4)
            {
                box->state.error_middlewares.push_back(std::move(entry));
            }
            else
            {
                box->state.middlewares.push_back(std::move(entry));
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        void register_http_router_route(lua_State* L, HttpRouterState& state, const std::string& method, const std::string& path, int first_function)
        {
            int last = lua_gettop(L);
            if (last < first_function)
            {
                luaL_checktype(L, first_function, LUA_TFUNCTION);
                return;
            }
            if (lua_is_removal_sentinel(L, last))
            {
                if (last != first_function)
                {
                    luaL_error(L, "route removal does not accept middleware");
                    return;
                }
                const std::string route_method = ascii_upper(method);
                for (auto it = state.routes.begin(); it != state.routes.end(); ++it)
                {
                    if (it->method == route_method && it->path == path)
                    {
                        for (int ref : it->middleware_refs)
                        {
                            unref_ref(L, ref);
                        }
                        unref_ref(L, it->ref);
                        state.routes.erase(it);
                        return;
                    }
                }
                return;
            }
            for (int index = first_function; index <= last; ++index)
            {
                luaL_checktype(L, index, LUA_TFUNCTION);
            }
            HttpRouterRouteEntry entry;
            entry.method = ascii_upper(method);
            entry.path = path;
            for (int index = first_function; index < last; ++index)
            {
                lua_pushvalue(L, index);
                entry.middleware_refs.push_back(luaL_ref(L, LUA_REGISTRYINDEX));
            }
            entry.handler_arity = lua_function_arity(L, last, &entry.handler_vararg);
            lua_pushvalue(L, last);
            entry.ref = luaL_ref(L, LUA_REGISTRYINDEX);
            for (auto& existing : state.routes)
            {
                if (existing.method == entry.method && existing.path == entry.path)
                {
                    for (int ref : existing.middleware_refs)
                    {
                        unref_ref(L, ref);
                    }
                    unref_ref(L, existing.ref);
                    existing = std::move(entry);
                    return;
                }
            }
            state.routes.push_back(std::move(entry));
        }

        int http_router_add_route(lua_State* L, const char* method)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(luaL_checkudata(L, 1, "selenite.http.router"));
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 2, &path_len);
            register_http_router_route(L, box->state, method, std::string(path != nullptr ? path : "", path_len), 3);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_router_route(lua_State* L)
        {
            HttpRouterBox* box = static_cast<HttpRouterBox*>(luaL_checkudata(L, 1, "selenite.http.router"));
            std::size_t method_len = 0;
            const char* method = luaL_checklstring(L, 2, &method_len);
            std::size_t path_len = 0;
            const char* path = luaL_checklstring(L, 3, &path_len);
            register_http_router_route(
                L, box->state, std::string(method != nullptr ? method : "", method_len), std::string(path != nullptr ? path : "", path_len), 4);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_router_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "use") == 0)
                {
                    fn = &http_router_use;
                }
                else if (std::strcmp(key, "route") == 0)
                {
                    fn = &http_router_route;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "GET"); };
                }
                else if (std::strcmp(key, "post") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "POST"); };
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "PUT"); };
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "DELETE"); };
                }
                else if (std::strcmp(key, "patch") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "PATCH"); };
                }
                else if (std::strcmp(key, "head") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "HEAD"); };
                }
                else if (std::strcmp(key, "options") == 0)
                {
                    fn = [](lua_State* L) { return http_router_add_route(L, "OPTIONS"); };
                }
            }
            if (fn != nullptr)
            {
                lua_pushcclosure(L, fn, 0);
            }
            else
            {
                lua_pushnil(L);
            }
            return 1;
        }
    } // namespace net_detail

    int http_router(lua_State* L)
    {
        return http_router_new(L);
    }

} // namespace selenite
