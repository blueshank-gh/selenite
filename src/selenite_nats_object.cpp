#include "selenite_nats.hpp"
#include "selenite_socket_stream.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_SODIUM
    #include <sodium.h>
#elif defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <bcrypt.h>
#endif

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
    #include <openssl/evp.h>
#endif

#include "selenite_lua_util.hpp"
#include "selenite_nats_internal.hpp"

namespace selenite
{
    using namespace lua_util;
    using namespace nats_detail;

    namespace nats_detail
    {
        int object_handle_new(lua_State* L);

        std::shared_ptr<NatsObjectState> check_object(lua_State* L, int index)
        {
            return static_cast<StateBox<NatsObjectState>*>(luaL_checkudata(L, index, "selenite.nats.object_store"))->state;
        }

        void nats_objectop_luau_dtor(lua_State*, void* memory)
        {
            NatsObjectOpBox* box = static_cast<NatsObjectOpBox*>(memory);
            std::shared_ptr<NatsObjectOp> op = std::move(box->op);
            box->~NatsObjectOpBox();
            if (!op)
            {
                return;
            }
            auto cleanup = [op](lua_State* L) { op->release(L); };
            if (op->runtime)
            {
                op->runtime->defer_gc_cleanup(std::move(cleanup));
            }
            else
            {
                cleanup(nullptr);
            }
        }

        void push_objectop_userdata(lua_State* L, const std::shared_ptr<NatsObjectOp>& op)
        {
            void* memory = new_userdata_box<NatsObjectOpBox>(L, &nats_objectop_luau_dtor);
            new (memory) NatsObjectOpBox{ op };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.objectop");
            lua_setmetatable(L, -2);
            op->self_ref = register_self_reference(L, -1, true);
        }

        int nats_objectop_gc(lua_State* L)
        {
            NatsObjectOpBox* box = static_cast<NatsObjectOpBox*>(luaL_checkudata(L, 1, "selenite.nats.objectop"));
            if (box != nullptr)
            {
                if (box->op)
                {
                    box->op->release(L);
                }
                box->~NatsObjectOpBox();
            }
            return 0;
        }

        int nats_objectop_await_thunk(lua_State* L)
        {
            NatsObjectOpBox* box = static_cast<NatsObjectOpBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.objectop"));
            if (!box->op || box->op->finished.load())
            {
                return 0;
            }
            luaL_checktype(L, 1, LUA_TFUNCTION);
            lua_pushvalue(L, 1);
            box->op->resume_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            box->op->start();
            return 0;
        }

        int object_yield(lua_State* L, const std::shared_ptr<NatsObjectOp>& op)
        {
            std::shared_ptr<Runtime> rt = op->runtime;
            if (!rt || !rt->add_event_target(op))
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_objectop_userdata(L, op);
            lua_pushcclosure(L, &nats_objectop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int object_create(lua_State* L)
        {
            auto obj = check_object(L, 1);
            json config = json::object();
            if (!lua_isnoneornil(L, 2))
            {
                if (!lua_istable(L, 2) || !read_table_json(L, 2, config) || !config.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            config["name"] = obj->stream;
            if (!config.contains("subjects"))
            {
                config["subjects"] = json::array({ "$O." + obj->bucket + ".C.>", "$O." + obj->bucket + ".M.>" });
            }
            if (!config.contains("allow_rollup_hdrs"))
            {
                config["allow_rollup_hdrs"] = true;
            }
            if (!config.contains("allow_direct"))
            {
                config["allow_direct"] = true;
            }
            if (!config.contains("discard"))
            {
                config["discard"] = "new";
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::create;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->timeout_ms = obj->timeout_ms;
            op->config = std::move(config);
            return object_yield(L, op);
        }

        int object_put(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::size_t data_len = 0;
            const char* data_value = luaL_checklstring(L, 3, &data_len);
            std::string data(data_value, data_len);
            std::size_t chunk_size = obj->chunk_size;
            json meta = json::object();
            bool options_ok = true;
            if (!lua_isnoneornil(L, 4) && !lua_istable(L, 4))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (lua_istable(L, 4))
            {
                long configured = table_integer(L, 4, "chunk_size", static_cast<long>(obj->chunk_size));
                if (configured > 0)
                {
                    chunk_size = static_cast<std::size_t>(configured);
                }
                std::string description;
                if (table_string(L, 4, "description", description))
                {
                    meta["description"] = description;
                }
                lua_getfield(L, 4, "headers");
                if (!lua_isnil(L, -1))
                {
                    if (!lua_istable(L, -1))
                    {
                        options_ok = false;
                        lua_pop(L, 1);
                    }
                    else
                    {
                        json headers = json::object();
                        bool headers_ok = true;
                        lua_pushnil(L);
                        while (lua_next(L, -2) != 0)
                        {
                            if (lua_type(L, -2) != LUA_TSTRING)
                            {
                                headers_ok = false;
                                lua_pop(L, 2);
                                break;
                            }
                            std::size_t key_len = 0;
                            const char* key_value = lua_tolstring(L, -2, &key_len);
                            if (key_value == nullptr || !valid_header_name(key_value, key_len))
                            {
                                headers_ok = false;
                                lua_pop(L, 2);
                                break;
                            }
                            json values = json::array();
                            if (lua_type(L, -1) == LUA_TSTRING)
                            {
                                std::size_t value_len = 0;
                                const char* value_text = lua_tolstring(L, -1, &value_len);
                                values.push_back(std::string(value_text != nullptr ? value_text : "", value_len));
                            }
                            else if (lua_istable(L, -1))
                            {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
                                int count = static_cast<int>(lua_rawlen(L, -1));
#else
                                int count = static_cast<int>(lua_objlen(L, -1));
#endif
                                for (int index = 1; index <= count; ++index)
                                {
                                    lua_rawgeti(L, -1, index);
                                    if (lua_type(L, -1) != LUA_TSTRING)
                                    {
                                        headers_ok = false;
                                        lua_pop(L, 1);
                                        break;
                                    }
                                    std::size_t value_len = 0;
                                    const char* value_text = lua_tolstring(L, -1, &value_len);
                                    values.push_back(std::string(value_text != nullptr ? value_text : "", value_len));
                                    lua_pop(L, 1);
                                }
                            }
                            else
                            {
                                headers_ok = false;
                            }
                            if (!headers_ok)
                            {
                                lua_pop(L, 2);
                                break;
                            }
                            headers[std::string(key_value, key_len)] = std::move(values);
                            lua_pop(L, 1);
                        }
                        lua_pop(L, 1);
                        if (!headers_ok)
                        {
                            options_ok = false;
                        }
                        else
                        {
                            meta["headers"] = std::move(headers);
                        }
                    }
                }
                else
                {
                    lua_pop(L, 1);
                }
                lua_getfield(L, 4, "metadata");
                if (lua_istable(L, -1))
                {
                    json value;
                    std::string error;
                    if (!json_lua_to_json(L, -1, value, 0, error))
                    {
                        options_ok = false;
                    }
                    else
                    {
                        meta["metadata"] = std::move(value);
                    }
                }
                lua_pop(L, 1);
            }
            if (!options_ok || chunk_size == 0 || data.size() > 512ULL * 1024 * 1024)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::put;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->chunk_size = chunk_size;
            op->value = std::move(data);
            op->nuid = random_token();
            if (op->nuid.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "internal");
                return 2;
            }
            op->chunks_total = op->value.empty() ? 0 : op->value.size() / chunk_size + (op->value.size() % chunk_size != 0 ? 1 : 0);
            if (op->chunks_total > 100000)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            op->chunk_subject = "$O." + obj->bucket + ".C." + op->nuid;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            auto digest = sha256_digest(reinterpret_cast<const unsigned char*>(op->value.data()), op->value.size());
            op->meta = std::move(meta);
            op->meta["name"] = name;
            op->meta["bucket"] = obj->bucket;
            op->meta["nuid"] = op->nuid;
            op->meta["size"] = static_cast<unsigned long long>(op->value.size());
            op->meta["chunks"] = static_cast<unsigned long long>(op->chunks_total);
            op->meta["digest"] = "SHA-256=" + base64url_encode_padded(digest.data(), digest.size());
            return object_yield(L, op);
        }

        int object_get(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::get;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            if (lua_istable(L, 3))
            {
                op->show_deleted = table_bool(L, 3, "show_deleted", false);
            }
            return object_yield(L, op);
        }

        int object_info(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::info;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            if (lua_istable(L, 3))
            {
                op->show_deleted = table_bool(L, 3, "show_deleted", false);
            }
            return object_yield(L, op);
        }

        int object_delete(lua_State* L)
        {
            auto obj = check_object(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (name.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::delete_object;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->name = name;
            op->timeout_ms = obj->timeout_ms;
            op->meta_subject = "$O." + obj->bucket + ".M."
                + base64url_encode_padded(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            return object_yield(L, op);
        }

        int object_list(lua_State* L)
        {
            auto obj = check_object(L, 1);
            auto client = obj->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = obj->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsObjectOp>();
            op->runtime = rt;
            op->client = client;
            op->type = NatsObjectOp::kind::list;
            op->bucket = obj->bucket;
            op->stream = obj->stream;
            op->timeout_ms = obj->timeout_ms;
            if (lua_istable(L, 2))
            {
                op->show_deleted = table_bool(L, 2, "show_deleted", false);
            }
            return object_yield(L, op);
        }

        int object_handle_new(lua_State* L)
        {
            auto client = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
            std::size_t bucket_len = 0;
            const char* bucket_value = luaL_checklstring(L, 2, &bucket_len);
            std::string bucket(bucket_value, bucket_len);
            if (!valid_bucket_name(bucket))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = client->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto obj = std::make_shared<NatsObjectState>();
            obj->id = rt->next_id.fetch_add(1);
            obj->runtime = rt;
            obj->client = client;
            obj->bucket = bucket;
            obj->stream = "OBJ_" + bucket;
            if (lua_istable(L, 3))
            {
                obj->timeout_ms = table_integer(L, 3, "timeout_ms", k_nats_default_request_timeout_ms);
                long configured_chunk = table_integer(L, 3, "chunk_size", 128 * 1024);
                if (configured_chunk > 0)
                {
                    obj->chunk_size = static_cast<std::size_t>(configured_chunk);
                }
            }
            push_state_userdata(L, obj, "selenite.nats.object_store");
            unref_self_reference(L, obj->self_ref);
            return 1;
        }

        int nats_object_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "create") == 0)
                {
                    fn = &object_create;
                }
                else if (std::strcmp(key, "put") == 0)
                {
                    fn = &object_put;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = &object_get;
                }
                else if (std::strcmp(key, "info") == 0)
                {
                    fn = &object_info;
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = &object_delete;
                }
                else if (std::strcmp(key, "list") == 0)
                {
                    fn = &object_list;
                }
                else if (std::strcmp(key, "bucket") == 0)
                {
                    fn = [](lua_State* L) {
                        auto obj = check_object(L, 1);
                        push_string(L, obj->bucket);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto obj = check_object(L, 1);
                        push_lua_unsigned(L, static_cast<unsigned long long>(obj->id));
                        return 1;
                    };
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

        int nats_object_gc(lua_State* L)
        {
            return state_gc<NatsObjectState>(L);
        }

    } // namespace nats_detail

} // namespace selenite
