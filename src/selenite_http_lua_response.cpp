#include "selenite_net_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace net_detail;

    namespace net_detail
    {
        struct HttpDrainWaiter : EventTargetBase
        {
            std::weak_ptr<Runtime> runtime;
            std::weak_ptr<HttpResponse> response;
            int resume_ref = LUA_NOREF;

            bool dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L) override;
        };
    } // namespace net_detail

    namespace net_detail
    {
        struct HttpResponseBox
        {
            std::shared_ptr<HttpResponse> response;
            std::weak_ptr<Runtime> runtime;
        };
    } // namespace net_detail

    namespace net_detail
    {
        void finish_http_drain_waiter(lua_State* L, const std::shared_ptr<HttpDrainWaiter>& waiter, bool invoke)
        {
            if (!waiter)
            {
                return;
            }
            if (auto response = waiter->response.lock())
            {
                if (response->drain_waiter == waiter)
                {
                    response->drain_waiter.reset();
                }
            }
            int resume_ref = waiter->resume_ref;
            waiter->resume_ref = LUA_NOREF;
            if (auto rt = waiter->runtime.lock())
            {
                rt->retire_event_target(waiter);
            }
            else
            {
                waiter->closed.store(true);
            }
            if (resume_ref == LUA_NOREF || resume_ref == LUA_REFNIL || L == nullptr)
            {
                return;
            }
            if (!invoke)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, resume_ref);
                return;
            }
            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, resume_ref);
            luaL_unref(L, LUA_REGISTRYINDEX, resume_ref);
            lua_pushboolean(L, 1);
            pcall_callback(L, 1, 0, "http drain");
            lua_settop(L, top);
        }

        bool HttpDrainWaiter::dispatch_event(Runtime& runtime, const std::shared_ptr<EventTargetBase>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            if (std::holds_alternative<StreamDrainEvent>(payload))
            {
                finish_http_drain_waiter(L, std::static_pointer_cast<HttpDrainWaiter>(self), true);
                return true;
            }
            return false;
        }
    } // namespace net_detail

    namespace net_detail
    {
        std::size_t http_response_max_response_bytes(const std::shared_ptr<HttpResponse>& response)
        {
            if (!response)
            {
                return 0;
            }
            if (auto state = response->server_state.lock())
            {
                return state->tunables.max_response_bytes;
            }
            return response->max_response_bytes;
        }

        bool http_response_expose_errors(const std::shared_ptr<HttpResponse>& response)
        {
            if (!response)
            {
                return false;
            }
            if (auto state = response->server_state.lock())
            {
                return state->tunables.expose_errors;
            }
            return response->expose_errors;
        }
    } // namespace net_detail

    namespace net_detail
    {
        void http_response_luau_dtor(lua_State*, void* memory)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(memory);
            std::shared_ptr<HttpResponse> response = std::move(box->response);
            std::weak_ptr<Runtime> runtime = box->runtime;
            box->~HttpResponseBox();
            if (!response)
            {
                return;
            }
            auto cleanup = [response](lua_State* L) { finish_http_drain_waiter(L, response->drain_waiter, false); };
            if (auto rt = runtime.lock())
            {
                rt->defer_gc_cleanup(std::move(cleanup));
            }
            else
            {
                cleanup(nullptr);
            }
        }

        void push_http_response_userdata(lua_State* L, const std::shared_ptr<HttpResponse>& response)
        {
            void* memory = new_userdata_box<HttpResponseBox>(L, &http_response_luau_dtor);
            new (memory) HttpResponseBox{ response, get_runtime(L) };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.http.response");
            lua_setmetatable(L, -2);
        }

        int http_response_gc(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->response)
                {
                    finish_http_drain_waiter(L, box->response->drain_waiter, false);
                }
                box->~HttpResponseBox();
            }
            return 0;
        }

        int http_response_status(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            long long status = check_lua_int64(L, 2);
            if (status < 100 || status > 599)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            box->response->status = static_cast<int>(status);
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_header(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t name_len = 0;
            std::size_t value_len = 0;
            const char* name = luaL_checklstring(L, 2, &name_len);
            const char* value = luaL_checklstring(L, 3, &value_len);
            std::string header_name(name, name_len);
            std::string header_value(value, value_len);
            if (!valid_host_name(header_name) || !valid_field_value(header_value))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            box->response->headers.emplace_back(std::move(header_name), std::move(header_value));
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_headers(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            luaL_checktype(L, 2, LUA_TTABLE);
            lua_pushnil(L);
            while (lua_next(L, 2) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t name_len = 0;
                std::size_t value_len = 0;
                const char* name = lua_tolstring(L, -2, &name_len);
                const char* value = lua_tolstring(L, -1, &value_len);
                std::string header_name(name != nullptr ? name : "", name != nullptr ? name_len : 0);
                std::string header_value(value != nullptr ? value : "", value != nullptr ? value_len : 0);
                lua_pop(L, 1);
                if (!valid_host_name(header_name) || !valid_field_value(header_value))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                set_or_replace_header(box->response->headers, header_name, header_value);
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        bool finalize_http_response(lua_State* L, const std::shared_ptr<HttpResponse>& response)
        {
            if (!response)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return false;
            }
            if (!response->exchange || response->exchange->is_closed() || response->exchange->is_finished())
            {
                response->finished = true;
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return false;
            }
            response->finished = true;
            response->started = true;
            if (response->defer_send)
            {
                response->deferred = true;
                return true;
            }
            int status = response->status;
            if (status < 100 || status > 599)
            {
                status = 200;
            }
            if (!response->exchange->send(status, std::move(response->headers), std::move(response->body)))
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return false;
            }
            response->exchange.reset();
            return true;
        }

        int http_response_send(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t len = 0;
            const char* body = luaL_checklstring(L, 2, &len);
            const std::size_t max_response_bytes = http_response_max_response_bytes(box->response);
            if (max_response_bytes > 0 && len > max_response_bytes)
            {
                box->response->status = 500;
                box->response->body = http_response_expose_errors(box->response) ? "response exceeds max_response_bytes" : "internal server error";
                set_or_replace_header(box->response->headers, "content-type", "text/plain");
                if (!finalize_http_response(L, box->response))
                {
                    return 2;
                }
                lua_pushnil(L);
                lua_pushstring(L, "response_too_large");
                return 2;
            }
            box->response->body.assign(body, len);
            if (!finalize_http_response(L, box->response))
            {
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_json(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::string text;
            std::string error;
            if (!json_encode_value(L, 2, false, true, text, error))
            {
                box->response->status = 500;
                box->response->body = http_response_expose_errors(box->response) ? "json encode error: " + error : "internal server error";
                set_or_replace_header(box->response->headers, "content-type", "text/plain");
                if (!finalize_http_response(L, box->response))
                {
                    return 2;
                }
                lua_pushnil(L);
                lua_pushstring(L, "json_error");
                return 2;
            }
            const std::size_t max_response_bytes = http_response_max_response_bytes(box->response);
            if (max_response_bytes > 0 && text.size() > max_response_bytes)
            {
                box->response->status = 500;
                box->response->body = http_response_expose_errors(box->response) ? "json response exceeds max_response_bytes"
                                                                                 : "internal server error";
                set_or_replace_header(box->response->headers, "content-type", "text/plain");
                if (!finalize_http_response(L, box->response))
                {
                    return 2;
                }
                lua_pushnil(L);
                lua_pushstring(L, "json_too_large");
                return 2;
            }
            set_or_replace_header(box->response->headers, "content-type", "application/json");
            box->response->body = std::move(text);
            if (!finalize_http_response(L, box->response))
            {
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_redirect(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t url_len = 0;
            const char* url = luaL_checklstring(L, 2, &url_len);
            std::string location(url, url_len);
            if (!valid_field_value(location))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            int status = box->response->request_method == "POST" ? 303 : 302;
            if (!lua_isnoneornil(L, 3))
            {
                const long long parsed_status = check_lua_int64(L, 3);
                if (parsed_status < 300 || parsed_status > 399)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                status = static_cast<int>(parsed_status);
            }
            set_or_replace_header(box->response->headers, "location", location);
            box->response->status = status;
            if (!finalize_http_response(L, box->response))
            {
                return 2;
            }
            lua_pushvalue(L, 1);
            return 1;
        }

        bool build_cookie_header(
            lua_State* L, const std::string& cookie_name, const std::string& cookie_value, int options_index, std::string& header)
        {
            header = cookie_name;
            header += '=';
            header += cookie_value;
            if (lua_isnoneornil(L, options_index))
            {
                return true;
            }
            if (!lua_istable(L, options_index))
            {
                return false;
            }
            std::string path;
            std::string domain;
            if (table_string(L, options_index, "path", path))
            {
                if (!valid_field_value(path) || path.find(';') != std::string::npos)
                {
                    return false;
                }
                header += "; Path=";
                header += path;
            }
            if (table_string(L, options_index, "domain", domain))
            {
                if (!valid_field_value(domain) || domain.find(';') != std::string::npos)
                {
                    return false;
                }
                header += "; Domain=";
                header += domain;
            }
            lua_getfield(L, options_index, "max_age");
            if (!lua_isnil(L, -1))
            {
                long long max_age = 0;
                if (!lua_to_int64(L, -1, max_age))
                {
                    lua_pop(L, 1);
                    return false;
                }
                header += "; Max-Age=";
                header += std::to_string(max_age);
            }
            lua_pop(L, 1);
            lua_getfield(L, options_index, "expires");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) == LUA_TNUMBER)
                {
                    long long expires_at = 0;
                    std::string formatted;
                    if (lua_to_int64(L, -1, expires_at))
                    {
                        formatted = http_date_string(expires_at);
                    }
                    if (formatted.empty())
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    header += "; Expires=";
                    header += formatted;
                }
                else if (lua_type(L, -1) == LUA_TSTRING)
                {
                    std::size_t len = 0;
                    const char* text = lua_tolstring(L, -1, &len);
                    std::string formatted(text != nullptr ? text : "", text != nullptr ? len : 0);
                    if (!valid_field_value(formatted) || formatted.find(';') != std::string::npos)
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    header += "; Expires=";
                    header += formatted;
                }
                else
                {
                    lua_pop(L, 1);
                    return false;
                }
            }
            lua_pop(L, 1);
            auto append_flag = [&](const char* field, const char* suffix) -> bool {
                lua_getfield(L, options_index, field);
                bool ok = true;
                if (!lua_isnil(L, -1))
                {
                    if (lua_type(L, -1) != LUA_TBOOLEAN)
                    {
                        ok = false;
                    }
                    else if (lua_toboolean(L, -1))
                    {
                        header += suffix;
                    }
                }
                lua_pop(L, 1);
                return ok;
            };
            if (!append_flag("secure", "; Secure") || !append_flag("http_only", "; HttpOnly"))
            {
                return false;
            }
            lua_getfield(L, options_index, "same_site");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    return false;
                }
                std::size_t len = 0;
                const char* text = lua_tolstring(L, -1, &len);
                std::string same_site = ascii_lower(std::string(text != nullptr ? text : "", text != nullptr ? len : 0));
                if (same_site == "strict")
                {
                    header += "; SameSite=Strict";
                }
                else if (same_site == "lax")
                {
                    header += "; SameSite=Lax";
                }
                else if (same_site == "none")
                {
                    header += "; SameSite=None";
                }
                else
                {
                    lua_pop(L, 1);
                    return false;
                }
            }
            lua_pop(L, 1);
            return true;
        }

        int http_response_cookie(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t name_len = 0;
            std::size_t value_len = 0;
            const char* name = luaL_checklstring(L, 2, &name_len);
            const char* value = luaL_checklstring(L, 3, &value_len);
            std::string cookie_name(name, name_len);
            std::string cookie_value(value, value_len);
            if (!valid_host_name(cookie_name) || !valid_cookie_value(cookie_value))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string header;
            if (!build_cookie_header(L, cookie_name, cookie_value, 4, header))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            box->response->headers.emplace_back("set-cookie", std::move(header));
            lua_pushvalue(L, 1);
            return 1;
        }

        int http_response_write(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::size_t len = 0;
            const char* data = luaL_checklstring(L, 2, &len);
            if (!box->response->exchange || box->response->exchange->is_closed())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!box->response->started)
            {
                int status = box->response->status;
                if (status < 100 || status > 599)
                {
                    status = 200;
                }
                if (!box->response->exchange->start_stream(status, box->response->headers))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                box->response->started = true;
            }
            if (!box->response->exchange->write_chunk(std::string(data, len)))
            {
                lua_pushnil(L);
                lua_pushstring(L, box->response->exchange->is_closed() ? "closed" : "queue_full");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int http_response_finish(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            std::string final_chunk;
            if (!lua_isnoneornil(L, 2))
            {
                std::size_t len = 0;
                const char* data = luaL_checklstring(L, 2, &len);
                final_chunk.assign(data, len);
            }
            if (!box->response->exchange || box->response->exchange->is_closed())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (!box->response->started)
            {
                int status = box->response->status;
                if (status < 100 || status > 599)
                {
                    status = 200;
                }
                if (!box->response->exchange->start_stream(status, box->response->headers))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                box->response->started = true;
            }
            box->response->finished = true;
            if (!box->response->exchange->finish_stream(final_chunk))
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int http_response_drain_thunk(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.http.response"));
            if (!box->response || !box->response->exchange)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            if (!lua_isfunction(L, 1))
            {
                return 0;
            }
            lua_pushvalue(L, 1);
            int resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_pop(L, 1);
            finish_http_drain_waiter(L, box->response->drain_waiter, false);
            auto waiter = std::make_shared<HttpDrainWaiter>();
            waiter->runtime = get_runtime(L);
            waiter->resume_ref = resume_ref;
            waiter->response = box->response;
            if (!waiter->runtime.lock() || !waiter->runtime.lock()->add_event_target(waiter))
            {
                luaL_unref(L, LUA_REGISTRYINDEX, resume_ref);
                return 0;
            }
            box->response->drain_waiter = waiter;
            auto exchange = box->response->exchange;
            std::weak_ptr<HttpDrainWaiter> weak_waiter = waiter;
            exchange->set_drain_callback([weak_waiter]() {
                auto locked = weak_waiter.lock();
                if (!locked || locked->closed.load())
                {
                    return;
                }
                auto rt = locked->runtime.lock();
                if (!rt || rt->closed.load())
                {
                    return;
                }
                StreamDrainEvent event;
                event.target = make_event_target(*locked);
                rt->post_completion_event(make_stabilized_event(std::move(event)));
            });
            return 0;
        }

        int http_response_drain(lua_State* L)
        {
            HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
            if (!box->response || box->response->finished)
            {
                lua_pushnil(L);
                lua_pushstring(L, "finished");
                return 2;
            }
            if (!box->response->exchange || box->response->exchange->is_closed())
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (box->response->exchange->is_drain_ready())
            {
                lua_pushboolean(L, 1);
                return 1;
            }
            lua_pushvalue(L, 1);
            lua_pushcclosure(L, &http_response_drain_thunk, 1);
            return lua_yield(L, 1);
        }

        int http_response_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "status") == 0)
                {
                    fn = &http_response_status;
                }
                else if (std::strcmp(key, "header") == 0)
                {
                    fn = &http_response_header;
                }
                else if (std::strcmp(key, "headers") == 0)
                {
                    fn = &http_response_headers;
                }
                else if (std::strcmp(key, "send") == 0)
                {
                    fn = &http_response_send;
                }
                else if (std::strcmp(key, "json") == 0)
                {
                    fn = &http_response_json;
                }
                else if (std::strcmp(key, "redirect") == 0)
                {
                    fn = &http_response_redirect;
                }
                else if (std::strcmp(key, "cookie") == 0)
                {
                    fn = &http_response_cookie;
                }
                else if (std::strcmp(key, "write") == 0)
                {
                    fn = &http_response_write;
                }
                else if (std::strcmp(key, "finish") == 0)
                {
                    fn = &http_response_finish;
                }
                else if (std::strcmp(key, "drain") == 0)
                {
                    fn = &http_response_drain;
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

    int http_session_register_hook(lua_State* L)
    {
        if (!lua_isfunction(L, 2))
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
        std::shared_ptr<HttpChainState> chain = box != nullptr && box->response ? box->response->chain.lock() : nullptr;
        if (!chain || chain->cancelled || chain->refs_released)
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        lua_pushvalue(L, 2);
        int ref = luaL_ref(L, LUA_REGISTRYINDEX);
        chain->completion_hooks.push_back(ref);
        if (chain->response)
        {
            chain->response->defer_send = true;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    int http_session_set_cookie(lua_State* L)
    {
        HttpResponseBox* box = static_cast<HttpResponseBox*>(luaL_checkudata(L, 1, "selenite.http.response"));
        if (!box->response)
        {
            lua_pushnil(L);
            lua_pushstring(L, "closed");
            return 2;
        }
        std::shared_ptr<HttpResponse> response = box->response;
        if ((response->finished || response->started) && !response->deferred)
        {
            lua_pushnil(L);
            lua_pushstring(L, "finished");
            return 2;
        }
        std::size_t name_len = 0;
        std::size_t value_len = 0;
        const char* name = luaL_checklstring(L, 2, &name_len);
        const char* value = luaL_checklstring(L, 3, &value_len);
        std::string cookie_name(name, name_len);
        std::string cookie_value(value, value_len);
        if (!valid_host_name(cookie_name) || !valid_cookie_value(cookie_value))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::string header;
        if (!build_cookie_header(L, cookie_name, cookie_value, 4, header))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        std::string prefix = ascii_lower(cookie_name);
        prefix += '=';
        auto& headers = response->headers;
        for (auto it = headers.begin(); it != headers.end();)
        {
            if (ascii_lower(it->first) == "set-cookie" && ascii_lower(it->second).compare(0, prefix.size(), prefix) == 0)
            {
                it = headers.erase(it);
            }
            else
            {
                ++it;
            }
        }
        headers.emplace_back("set-cookie", std::move(header));
        lua_pushboolean(L, 1);
        return 1;
    }

} // namespace selenite
