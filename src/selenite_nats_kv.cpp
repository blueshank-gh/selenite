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
        int kv_handle_new(lua_State* L);
        bool valid_bucket_name(const std::string& bucket);

        int kv_get_response(lua_State* L);
        int kv_revision_response(lua_State* L);
        int kv_revision_only_response(lua_State* L);

        int kv_queue_request(
            lua_State* L, const std::shared_ptr<NatsKvState>& kv, const std::string& subject, const std::string& payload, int mode,
            const std::string& header_block)
        {
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            if (!valid_subject_token(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            long timeout_ms = kv->timeout_ms;
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            auto request = nats_start_request(client, rt, subject, payload, timeout_ms, header_block);
            push_state_userdata(L, request, "selenite.nats.request");
            request->internal = true;
            unref_self_reference(L, request->self_ref);
            lua_pushinteger(L, mode);
            lua_pushcclosure(L, &js_await_thunk, 2);
            return lua_yield(L, 1);
        }

        void nats_kvop_luau_dtor(lua_State*, void* memory)
        {
            NatsKvOpBox* box = static_cast<NatsKvOpBox*>(memory);
            std::shared_ptr<NatsKvOp> op = std::move(box->op);
            box->~NatsKvOpBox();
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

        void push_kvop_userdata(lua_State* L, const std::shared_ptr<NatsKvOp>& op)
        {
            void* memory = new_userdata_box<NatsKvOpBox>(L, &nats_kvop_luau_dtor);
            new (memory) NatsKvOpBox{ op };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.kvop");
            lua_setmetatable(L, -2);
            op->self_ref = register_self_reference(L, -1, true);
        }

        int nats_kvop_gc(lua_State* L)
        {
            NatsKvOpBox* box = static_cast<NatsKvOpBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                if (box->op)
                {
                    box->op->release(L);
                }
                box->~NatsKvOpBox();
            }
            return 0;
        }

        int nats_kvop_await_thunk(lua_State* L)
        {
            NatsKvOpBox* box = static_cast<NatsKvOpBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.kvop"));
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

        int kv_watch(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::string pattern = ">";
            if (!lua_isnoneornil(L, 2))
            {
                std::size_t length = 0;
                const char* value = luaL_checklstring(L, 2, &length);
                pattern.assign(value, length);
            }
            if (pattern.empty() || !valid_subject_token(pattern))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string queue;
            int on_message_ref = LUA_NOREF;
            if (lua_istable(L, 3))
            {
                table_string(L, 3, "queue", queue);
                on_message_ref = take_handler(L, 3, "on_message");
            }
            if (!queue.empty() && !valid_subject_token(queue))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                unref_ref(L, on_message_ref);
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            std::string prefix = "$KV." + kv->bucket + ".";
            auto sub = nats_subscribe_internal(client, rt, prefix + pattern, queue, on_message_ref, false, prefix);
            push_subscription_userdata(L, sub);
            return 1;
        }

        int kv_put(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            std::size_t value_len = 0;
            const char* value_value = luaL_checklstring(L, 3, &value_len);
            std::string value(value_value, value_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, value, 3, std::string());
        }

        int kv_get(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json request_json;
            request_json["last_by_subj"] = "$KV." + kv->bucket + "." + key;
            return kv_queue_request(L, kv, "$JS.API.DIRECT.GET." + kv->stream, request_json.dump(), 2, std::string());
        }

        int kv_delete(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string headers = "NATS/1.0\r\nKV-Operation: DEL\r\n\r\n";
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, std::string(), 3, headers);
        }

        int kv_revision(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json request_json;
            request_json["last_by_subj"] = "$KV." + kv->bucket + "." + key;
            return kv_queue_request(L, kv, "$JS.API.DIRECT.GET." + kv->stream, request_json.dump(), 4, std::string());
        }

        int kv_cas(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            std::size_t value_len = 0;
            const char* value_value = luaL_checklstring(L, 3, &value_len);
            std::string value(value_value, value_len);
            if (key.empty() || !valid_subject_token(key) || lua_type(L, 4) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long long revision = 0;
            if (!lua_to_int64(L, 4, revision) || revision < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string headers = "NATS/1.0\r\nNats-Expected-Last-Subject-Sequence: " + std::to_string(revision) + "\r\n\r\n";
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, value, 3, headers);
        }

        int kv_purge(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string headers = "NATS/1.0\r\nKV-Operation: PURGE\r\nNats-Rollup: sub\r\n\r\n";
            return kv_queue_request(L, kv, "$KV." + kv->bucket + "." + key, std::string(), 3, headers);
        }

        int kv_keys(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::string filter = ">";
            if (!lua_isnoneornil(L, 2))
            {
                std::size_t filter_len = 0;
                const char* filter_value = luaL_checklstring(L, 2, &filter_len);
                filter.assign(filter_value, filter_len);
            }
            if (filter.empty() || !valid_subject_token(filter))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsKvOp>();
            op->type = NatsKvOp::kind::keys;
            op->client = client;
            op->runtime = rt;
            op->bucket = kv->bucket;
            op->stream = kv->stream;
            op->filter = filter;
            op->timeout_ms = kv->timeout_ms;
            if (!rt->add_event_target(op))
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_kvop_userdata(L, op);
            lua_pushcclosure(L, &nats_kvop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int kv_history(lua_State* L)
        {
            auto kv = check_kv(L, 1);
            std::size_t key_len = 0;
            const char* key_value = luaL_checklstring(L, 2, &key_len);
            std::string key(key_value, key_len);
            if (key.empty() || !valid_subject_token(key))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto client = kv->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = kv->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsKvOp>();
            op->type = NatsKvOp::kind::history;
            op->client = client;
            op->runtime = rt;
            op->bucket = kv->bucket;
            op->stream = kv->stream;
            op->key = key;
            op->timeout_ms = kv->timeout_ms;
            if (!rt->add_event_target(op))
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_kvop_userdata(L, op);
            lua_pushcclosure(L, &nats_kvop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int kv_get_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            auto not_found = [&]() {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "not_found");
                lua_setfield(L, -2, "code");
                lua_pushstring(L, "key not found");
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
            };
            if (completion.status == 404 || completion.status >= 400)
            {
                not_found();
                return 0;
            }
            if (completion.payload.empty() && header_value(completion.headers, "Nats-Sequence").empty())
            {
                not_found();
                return 0;
            }
            if (completion.payload[0] == '{')
            {
                json parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_object())
                {
                    auto found = parsed.find("error");
                    if (found != parsed.end() && found->is_object())
                    {
                        lua_pushnil(L);
                        push_api_error(L, *found);
                        lua_call(L, 2, 0);
                        return 0;
                    }
                }
            }
            std::string kv_op = ascii_lower(header_value(completion.headers, "KV-Operation"));
            if (kv_op == "del" || kv_op == "purge")
            {
                not_found();
                return 0;
            }
            long long revision = 0;
            std::string sequence = header_value(completion.headers, "Nats-Sequence");
            if (!sequence.empty())
            {
                revision = std::strtoll(sequence.c_str(), nullptr, 10);
            }
            push_string(L, completion.payload);
            push_lua_integer(L, revision);
            lua_call(L, 2, 0);
            return 0;
        }

        int kv_revision_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_object())
            {
                auto found = parsed.find("error");
                if (found != parsed.end() && !found->is_null())
                {
                    lua_pushnil(L);
                    push_api_error(L, *found);
                    lua_call(L, 2, 0);
                    return 0;
                }
            }
            if (completion.status >= 300)
            {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "api_error");
                lua_setfield(L, -2, "code");
                lua_pushfstring(L, "jetstream api status %d", completion.status);
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
                return 0;
            }
            if (parsed.is_discarded() || !parsed.is_object())
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", "jetstream response is not valid json", request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            long long seq = 0;
            auto sequence = parsed.find("seq");
            if (sequence != parsed.end() && sequence->is_number())
            {
                seq = sequence->get<long long>();
            }
            push_lua_integer(L, seq);
            lua_call(L, 1, 0);
            return 0;
        }

        int kv_revision_only_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            auto not_found = [&]() {
                lua_pushnil(L);
                lua_createtable(L, 0, 3);
                lua_pushstring(L, "not_found");
                lua_setfield(L, -2, "code");
                lua_pushstring(L, "key not found");
                lua_setfield(L, -2, "message");
                lua_pushstring(L, "nats");
                lua_setfield(L, -2, "module");
                lua_call(L, 2, 0);
            };
            if (completion.status == 404 || completion.status >= 400)
            {
                not_found();
                return 0;
            }
            std::string op = ascii_lower(header_value(completion.headers, "KV-Operation"));
            if (op == "del" || op == "purge")
            {
                not_found();
                return 0;
            }
            std::string sequence = header_value(completion.headers, "Nats-Sequence");
            if (sequence.empty())
            {
                not_found();
                return 0;
            }
            long long revision = std::strtoll(sequence.c_str(), nullptr, 10);
            push_lua_integer(L, revision);
            lua_call(L, 1, 0);
            return 0;
        }

        bool valid_bucket_name(const std::string& bucket)
        {
            return valid_literal_token(bucket);
        }

        int kv_handle_new(lua_State* L)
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
            auto kv = std::make_shared<NatsKvState>();
            kv->id = rt->next_id.fetch_add(1);
            kv->runtime = rt;
            kv->client = client;
            kv->bucket = bucket;
            kv->stream = "KV_" + bucket;
            if (lua_istable(L, 3))
            {
                kv->timeout_ms = table_integer(L, 3, "timeout_ms", k_nats_default_request_timeout_ms);
            }
            push_state_userdata(L, kv, "selenite.nats.kv");
            unref_self_reference(L, kv->self_ref);
            return 1;
        }

        int nats_kv_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "put") == 0)
                {
                    fn = &kv_put;
                }
                else if (std::strcmp(key, "get") == 0)
                {
                    fn = &kv_get;
                }
                else if (std::strcmp(key, "delete") == 0)
                {
                    fn = &kv_delete;
                }
                else if (std::strcmp(key, "keys") == 0)
                {
                    fn = &kv_keys;
                }
                else if (std::strcmp(key, "revision") == 0)
                {
                    fn = &kv_revision;
                }
                else if (std::strcmp(key, "cas") == 0)
                {
                    fn = &kv_cas;
                }
                else if (std::strcmp(key, "purge") == 0)
                {
                    fn = &kv_purge;
                }
                else if (std::strcmp(key, "history") == 0)
                {
                    fn = &kv_history;
                }
                else if (std::strcmp(key, "watch") == 0)
                {
                    fn = &kv_watch;
                }
                else if (std::strcmp(key, "bucket") == 0)
                {
                    fn = [](lua_State* L) {
                        auto kv = check_kv(L, 1);
                        push_string(L, kv->bucket);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto kv = check_kv(L, 1);
                        push_lua_unsigned(L, static_cast<unsigned long long>(kv->id));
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

        int nats_kv_gc(lua_State* L)
        {
            return state_gc<NatsKvState>(L);
        }

    } // namespace nats_detail

} // namespace selenite
