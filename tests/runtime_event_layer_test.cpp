#include "selenite_http.hpp"
#include "selenite_runtime.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace selenite
{
    struct HttpClient::Impl
    {
    };

    HttpClient::~HttpClient() = default;

    void HttpClient::shutdown()
    {
    }

    void rtc_cleanup_if_idle()
    {
    }
} // namespace selenite

namespace
{
    int failures = 0;

    void check(bool condition, const char* message)
    {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++failures;
        }
    }

    int record_callback(lua_State* L)
    {
        auto* log = static_cast<std::vector<std::string>*>(lua_touserdata(L, lua_upvalueindex(1)));
        if (log == nullptr)
        {
            return 0;
        }
        const int nargs = lua_gettop(L);
        std::string entry;
        if (nargs >= 2 && lua_type(L, 2) == LUA_TSTRING)
        {
            std::size_t length = 0;
            const char* value = lua_tolstring(L, 2, &length);
            entry.assign(value != nullptr ? value : "", value != nullptr ? length : 0);
        }
        else if (nargs >= 2 && lua_type(L, 2) == LUA_TTABLE)
        {
            lua_getfield(L, 2, "code");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                entry.assign(value != nullptr ? value : "", value != nullptr ? length : 0);
            }
            lua_pop(L, 1);
            lua_getfield(L, 2, "message");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                if (value != nullptr)
                {
                    entry.push_back(':');
                    entry.append(value, length);
                }
            }
            lua_pop(L, 1);
        }
        if (nargs >= 3 && lua_type(L, 3) == LUA_TTABLE)
        {
            lua_getfield(L, 3, "host");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, -1, &length);
                if (value != nullptr)
                {
                    entry.push_back('@');
                    entry.append(value, length);
                }
            }
            lua_pop(L, 1);
            lua_getfield(L, 3, "port");
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                entry.push_back(':');
                entry += std::to_string(static_cast<long long>(lua_tointeger(L, -1)));
            }
            lua_pop(L, 1);
        }
        log->push_back(std::move(entry));
        return 0;
    }

    int make_callback(lua_State* L, std::vector<std::string>* log)
    {
        lua_pushlightuserdata(L, log);
        lua_pushcclosure(L, &record_callback, 1);
        return luaL_ref(L, LUA_REGISTRYINDEX);
    }

    int make_self_reference(lua_State* L)
    {
        lua_newtable(L);
        int ref = selenite::register_self_reference(L, -1, false);
        lua_pop(L, 1);
        return ref;
    }

    std::shared_ptr<selenite::Handle> make_test_handle(selenite::Runtime& runtime, lua_State* L, std::uint64_t id, std::vector<std::string>* log)
    {
        auto handle = std::make_shared<selenite::Handle>(runtime.io, selenite::handle_kind::tcp_socket);
        handle->id = id;
        handle->runtime = runtime.shared_from_this();
        handle->self_ref = make_self_reference(L);
        handle->on_data_ref = make_callback(L, log);
        handle->on_close_ref = make_callback(L, log);
        handle->on_error_ref = make_callback(L, log);
        runtime.add_handle(handle);
        return handle;
    }

    selenite::StabilizedEvent data_event(const selenite::Handle& handle, std::string data)
    {
        selenite::SocketDataEvent event;
        event.target = selenite::make_event_target(handle);
        event.data = std::move(data);
        return selenite::make_stabilized_event(std::move(event));
    }

    selenite::StabilizedEvent data_event(const selenite::EventTarget& target, std::string data)
    {
        selenite::SocketDataEvent event;
        event.target = target;
        event.data = std::move(data);
        return selenite::make_stabilized_event(std::move(event));
    }

    struct TestAuxHandle : selenite::AuxHandle
    {
        std::vector<std::string>* log = nullptr;
        int dispatches = 0;

        void stop_transport() override
        {
        }

        void release_refs(lua_State*) override
        {
        }

        bool dispatch_event(selenite::Runtime&, const std::shared_ptr<selenite::AuxHandle>&, selenite::EventPayload& payload, lua_State*) override
        {
            ++dispatches;
            if (log != nullptr)
            {
                if (auto* event = std::get_if<selenite::GenericEvent>(&payload))
                {
                    log->push_back(event->name);
                }
            }
            return true;
        }
    };

    struct TestLifetimeTarget : selenite::EventTargetBase
    {
        std::vector<std::string>* log = nullptr;
        int dispatches = 0;

        bool dispatch_event(
            selenite::Runtime&, const std::shared_ptr<selenite::EventTargetBase>&, selenite::EventPayload& payload, lua_State*) override
        {
            ++dispatches;
            if (log != nullptr)
            {
                if (auto* event = std::get_if<selenite::GenericEvent>(&payload))
                {
                    log->push_back(event->name);
                }
            }
            return true;
        }
    };

    selenite::StabilizedEvent generic_event(const selenite::EventTarget& target, std::string name)
    {
        selenite::GenericEvent event;
        event.target = target;
        event.name = std::move(name);
        return selenite::make_stabilized_event(std::move(event));
    }

    std::string lua_basename(const char* path)
    {
        std::string text = path != nullptr ? path : "";
        std::size_t slash = text.find_last_of("/\\");
        return slash == std::string::npos ? text : text.substr(slash + 1);
    }

    bool is_compatible_runtime(const std::string& name)
    {
#if defined(DYN_SOL_USE_LUAU)
        std::string lower = name;
        for (char& c : lower)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return lower.find("luau") != std::string::npos;
#else
        if (name.find("55") != std::string::npos || name.find("54") != std::string::npos || name.find("53") != std::string::npos
            || name.find("52") != std::string::npos)
        {
            return false;
        }
        return name.find("jit") != std::string::npos || name.find("51") != std::string::npos;
#endif
    }

    void cleanup_registry_refs(lua_State* L, selenite::Handle& handle)
    {
        selenite::unref_all(L, handle);
    }
} // namespace

int main(int argc, char** argv)
{
    const char* lua_path = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (std::strcmp(argv[i], "--lua") == 0 && i + 1 < argc)
        {
            lua_path = argv[++i];
        }
    }
    if (lua_path == nullptr)
    {
        std::printf("SKIP: no Lua shared library provided\n");
        return 0;
    }
    std::string lua_name = lua_basename(lua_path);
    if (!is_compatible_runtime(lua_name))
    {
        std::printf("SKIP: runtime %s is not Lua 5.1/LuaJIT\n", lua_name.c_str());
        return 0;
    }

    std::string error;
    if (!dyn_sol::load_from_path(lua_path, &error) || !dyn_sol::is_loaded())
    {
        std::printf("FAIL: could not bind Lua from %s: %s\n", lua_path, error.c_str());
        return 1;
    }

    lua_State* L = luaL_newstate();
    if (L == nullptr)
    {
        std::printf("FAIL: luaL_newstate returned null\n");
        return 1;
    }

    {
        std::vector<std::string> log;
        auto runtime = std::make_shared<selenite::Runtime>();
        runtime->owner = L;
        auto first = make_test_handle(*runtime, L, runtime->next_id.fetch_add(1), &log);
        auto second = make_test_handle(*runtime, L, runtime->next_id.fetch_add(1), &log);

        check(runtime->post_event(data_event(*first, "1")), "post first event");
        check(runtime->post_event(data_event(*second, "a")), "post second event");
        check(runtime->post_event(data_event(*first, "2")), "post third event");
        check(runtime->post_event(data_event(*second, "b")), "post fourth event");
        check(runtime->post_event(data_event(*first, "3")), "post fifth event");
        check(runtime->drain(2) == 2, "drain first batch");
        check(log.size() == 2 && log[0] == "1" && log[1] == "a", "first batch order");
        check(runtime->drain(10) == 3, "drain second batch");
        check(log.size() == 5 && log[2] == "2" && log[3] == "b" && log[4] == "3", "per-handle event order preserved across batches");

        log.clear();
        check(runtime->post_event(data_event(*first, "ord-1")), "post ordinary one");
        check(runtime->post_completion_event(data_event(*first, "comp-1")), "post completion one");
        check(runtime->post_event(data_event(*first, "ord-2")), "post ordinary two");
        check(runtime->drain(1) == 1, "drain completion first");
        check(log.size() == 1 && log[0] == "comp-1", "completion priority");
        check(runtime->drain(1) == 1, "drain ordinary one");
        check(log.size() == 2 && log[1] == "ord-1", "ordinary after completion");
        check(runtime->drain(1) == 1, "drain ordinary two");
        check(log.size() == 3 && log[2] == "ord-2", "second ordinary order");

        log.clear();
        selenite::EventTarget closed_target = selenite::make_event_target(*first);
        first->closed.store(true);
        runtime->remove_handle(first->id);
        cleanup_registry_refs(L, *first);
        check(runtime->post_event(data_event(closed_target, "closed-late")), "post closed target event");
        check(runtime->drain(10) == 1, "drain closed target event");
        check(log.empty(), "closed target event dropped");

        auto stale_handle = make_test_handle(*runtime, L, 777, &log);
        selenite::EventTarget stale_target = selenite::make_event_target(*stale_handle);
        stale_handle->closed.store(true);
        runtime->remove_handle(stale_handle->id);
        cleanup_registry_refs(L, *stale_handle);
        auto replacement = make_test_handle(*runtime, L, 777, &log);
        check(replacement->generation != stale_target.generation, "replacement gets new generation");
        check(runtime->post_event(data_event(stale_target, "stale-generation")), "post stale generation event");
        check(runtime->drain(10) == 1, "drain stale generation event");
        check(log.empty(), "stale generation event dropped");
        check(runtime->post_event(data_event(*replacement, "replacement")), "post replacement event");
        check(runtime->drain(10) == 1, "drain replacement event");
        check(log.size() == 1 && log[0] == "replacement", "replacement event delivered");

        selenite::AuxHandle* aux_ptr = nullptr;
        {
            auto aux = std::make_shared<TestAuxHandle>();
            aux->log = &log;
            aux->id = runtime->next_id.fetch_add(1);
            runtime->add_aux_handle(aux);
            aux_ptr = aux.get();
            check(aux->generation != 0, "aux handle generation assigned");
            check(selenite::resolve_aux_event(*runtime, selenite::make_event_target(*aux)) != nullptr, "aux handle resolves");
            selenite::EventTarget wrong = selenite::make_event_target(*aux);
            wrong.generation += 1;
            check(selenite::resolve_aux_event(*runtime, wrong) == nullptr, "aux stale generation rejected");

            log.clear();
            selenite::EventTarget aux_target = selenite::make_event_target(*aux);
            check(runtime->post_event(generic_event(aux_target, "aux-1")), "post aux ordinary one");
            check(runtime->post_completion_event(generic_event(aux_target, "aux-comp")), "post aux completion");
            check(runtime->post_event(generic_event(aux_target, "aux-2")), "post aux ordinary two");
            check(runtime->drain(1) == 1, "drain aux completion first");
            check(log.size() == 1 && log[0] == "aux-comp", "aux completion priority");
            check(runtime->drain(1) == 1, "drain aux ordinary one");
            check(log.size() == 2 && log[1] == "aux-1", "aux ordinary after completion");
            check(runtime->drain(1) == 1, "drain aux ordinary two");
            check(log.size() == 3 && log[2] == "aux-2", "aux per-target order");

            aux->closed.store(true);
            runtime->remove_aux_handle(aux->id);
            int before = aux->dispatches;
            check(runtime->post_event(generic_event(aux_target, "aux-closed-late")), "post closed aux event");
            check(runtime->drain(10) == 1, "drain closed aux event");
            check(aux->dispatches == before && log.size() == 3, "closed aux event dropped before dispatch");
        }
        (void)aux_ptr;

        {
            auto target = std::make_shared<TestLifetimeTarget>();
            target->log = &log;
            check(runtime->add_event_target(target), "register lifetime target");
            check(target->id != 0 && target->generation != 0, "lifetime target token assigned");
            selenite::EventTarget lifetime = selenite::make_event_target(*target);
            check(selenite::resolve_lifetime_event(*runtime, lifetime) == target, "lifetime target resolves");
            selenite::EventTarget wrong = lifetime;
            wrong.generation += 1;
            check(selenite::resolve_lifetime_event(*runtime, wrong) == nullptr, "stale lifetime target rejected");

            log.clear();
            check(runtime->post_event(generic_event(lifetime, "life-1")), "post lifetime ordinary");
            check(runtime->post_completion_event(generic_event(lifetime, "life-comp")), "post lifetime completion");
            check(runtime->post_event(generic_event(lifetime, "life-2")), "post lifetime ordinary two");
            check(runtime->drain(1) == 1, "drain lifetime completion first");
            check(log.size() == 1 && log[0] == "life-comp", "lifetime completion priority");
            check(runtime->drain(1) == 1, "drain lifetime ordinary");
            check(log.size() == 2 && log[1] == "life-1", "lifetime order one");
            check(runtime->drain(1) == 1, "drain lifetime ordinary two");
            check(log.size() == 3 && log[2] == "life-2", "lifetime order two");

            int before = target->dispatches;
            runtime->retire_event_target(target);
            check(target->closed.load(), "retired lifetime target closed");
            check(runtime->post_event(generic_event(lifetime, "life-late")), "post retired lifetime event");
            check(runtime->drain(10) == 1, "drain retired lifetime event");
            check(target->dispatches == before, "retired lifetime event dropped before dispatch");
        }

        runtime->shutdown(L);
    }

    {
        std::vector<std::string> log;
        auto runtime = std::make_shared<selenite::Runtime>();
        runtime->owner = L;
        auto handle = make_test_handle(*runtime, L, runtime->next_id.fetch_add(1), &log);
        selenite::EventTarget target = selenite::make_event_target(*handle);
        auto aux = std::make_shared<TestAuxHandle>();
        aux->log = &log;
        aux->id = runtime->next_id.fetch_add(1);
        runtime->add_aux_handle(aux);
        selenite::EventTarget aux_target = selenite::make_event_target(*aux);
        auto lifetime = std::make_shared<TestLifetimeTarget>();
        lifetime->log = &log;
        check(runtime->add_event_target(lifetime), "register shutdown lifetime target");
        selenite::EventTarget lifetime_target = selenite::make_event_target(*lifetime);
        check(runtime->post_event(data_event(*handle, "pending-ordinary")), "post pending ordinary");
        check(runtime->post_completion_event(data_event(*handle, "pending-completion")), "post pending completion");
        check(runtime->post_event(generic_event(aux_target, "pending-aux")), "post pending aux");
        check(runtime->post_completion_event(generic_event(aux_target, "pending-aux-comp")), "post pending aux completion");
        check(runtime->post_event(generic_event(lifetime_target, "pending-lifetime")), "post pending lifetime");
        check(runtime->post_completion_event(generic_event(lifetime_target, "pending-lifetime-comp")), "post pending lifetime completion");
        check(runtime->post([&log](lua_State*) { log.push_back("pending-legacy"); }), "post pending legacy");
        runtime->shutdown(L);
        check(log.empty(), "shutdown dropped pending callbacks without invoking Lua");
        check(aux->dispatches == 0 && aux->closed.load(), "shutdown cancelled pending aux events");
        check(lifetime->dispatches == 0 && lifetime->closed.load(), "shutdown cancelled pending lifetime events");
        check(runtime->queued_count() == 0, "shutdown cleared ordinary queue");
        check(runtime->stats().completions == 0, "shutdown cleared completion queue");
        check(runtime->handle_count() == 0, "shutdown removed active handles");
        check(!runtime->post_event(data_event(target, "after-shutdown")), "post event rejected after shutdown");
        check(!runtime->post_completion_event(data_event(target, "after-shutdown-comp")), "post completion rejected after shutdown");
        check(!runtime->post_event(generic_event(aux_target, "after-shutdown-aux")), "post aux event rejected after shutdown");
        check(!runtime->post_event(generic_event(lifetime_target, "after-shutdown-life")), "post lifetime event rejected after shutdown");
        check(!runtime->post([&log](lua_State*) { log.push_back("after-shutdown-legacy"); }), "post legacy rejected after shutdown");
        check(runtime->drain(10) == 0, "drain after shutdown does nothing");
        check(log.empty(), "no callback after shutdown");
    }

    lua_close(L);
    if (failures != 0)
    {
        std::printf("runtime_event_layer: %d failures\n", failures);
        return 1;
    }
    std::printf("runtime_event_layer: ok\n");
    return 0;
}
