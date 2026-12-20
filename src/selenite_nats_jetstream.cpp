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
        void push_js_message_userdata(lua_State* L, const std::shared_ptr<NatsJsMessage>& message)
        {
            void* memory = new_userdata_box<NatsJsMessageBox>(L, &simple_box_luau_dtor<NatsJsMessageBox>);
            new (memory) NatsJsMessageBox{ message };
            luaL_getmetatable(L, "selenite.nats.jsmsg");
            lua_setmetatable(L, -2);
        }

        void dispatch_pull_completion(lua_State* L, const std::shared_ptr<NatsPull>& pull)
        {
            NatsAuxGuard aux_guard{ pull->runtime, pull->id };
            if (pull->closed.load())
            {
                return;
            }
            std::vector<NatsPull::Message> messages;
            bool has_error = false;
            std::string error_code;
            std::string error_message;
            std::function<void(const std::vector<NatsPull::Message>&, bool, const std::string&, const std::string&)> native;
            {
                std::lock_guard<std::mutex> lock(pull->mutex);
                messages = std::move(pull->messages);
                pull->messages.clear();
                has_error = pull->has_error;
                error_code = pull->error_code;
                error_message = pull->error_message;
                native = std::move(pull->native_completion);
                pull->native_completion = nullptr;
            }
            if (native)
            {
                native(messages, has_error, error_code, error_message);
                return;
            }
            if (pull->on_done_ref == LUA_NOREF || pull->on_done_ref == LUA_REFNIL)
            {
                return;
            }

            int top = lua_gettop(L);
            lua_rawgeti(L, LUA_REGISTRYINDEX, pull->on_done_ref);
            if (has_error)
            {
                lua_pushnil(L);
                push_nats_error(L, error_code, error_message, pull->id);
                pcall_callback(L, 2, 0, "nats pull");
            }
            else
            {
                lua_createtable(L, static_cast<int>(messages.size()), 0);
                int table = lua_gettop(L);
                int position = 1;
                for (const auto& entry : messages)
                {
                    auto message = std::make_shared<NatsJsMessage>();
                    message->subject = entry.subject;
                    message->reply = entry.reply;
                    message->payload = entry.payload;
                    message->headers = entry.headers;
                    message->client = pull->client;
                    push_js_message_userdata(L, message);
                    lua_rawseti(L, table, position++);
                }
                pcall_callback(L, 1, 0, "nats pull response");
            }
            lua_settop(L, top);
            unref_ref(L, pull->on_done_ref);
        }

        int js_handle_new(lua_State* L);
        int js_stream_names_response(lua_State* L);
        int js_consumer_names_response(lua_State* L);

        int js_await_response(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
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
            json parsed = json::object();
            if (!completion.payload.empty())
            {
                parsed = json::parse(completion.payload, nullptr, false);
                if (parsed.is_discarded())
                {
                    lua_pushnil(L);
                    push_nats_error(L, "invalid_response", "jetstream response is not valid json", request->id);
                    lua_call(L, 2, 0);
                    return 0;
                }
            }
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
            std::string error;
            if (!json_to_lua_value(L, parsed, 0, error))
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", error, request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            lua_call(L, 1, 0);
            return 0;
        }

        int js_await_error(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushnil(L);
            lua_pushvalue(L, 1);
            lua_call(L, 2, 0);
            return 0;
        }

        int js_await_thunk(lua_State* L)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(1));
            int mode = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
            if (!request)
            {
                return 0;
            }
            lua_CFunction response_fn = &js_await_response;
            if (mode == 2)
            {
                response_fn = &kv_get_response;
            }
            else if (mode == 3)
            {
                response_fn = &kv_revision_response;
            }
            else if (mode == 4)
            {
                response_fn = &kv_revision_only_response;
            }
            else if (mode == 5)
            {
                response_fn = &js_stream_names_response;
            }
            else if (mode == 6)
            {
                response_fn = &js_consumer_names_response;
            }

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, response_fn, 2);
            int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, request->on_response_ref);
            request->on_response_ref = response_ref;

            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &js_await_error, 2);
            int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, request->on_error_ref);
            request->on_error_ref = error_ref;

            NatsCompletion completion;
            bool ready = false;
            bool is_response = false;
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                completion = request->completion;
                ready = completion.type != NatsCompletion::kind::none && !completion.resumed;
                is_response = completion.type == NatsCompletion::kind::response;
            }
            if (ready)
            {
                if (is_response)
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_response_ref);
                    lua_pushnil(L);
                    lua_call(L, 1, 0);
                }
                else
                {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, request->on_error_ref);
                    lua_pushnil(L);
                    push_nats_error(L, completion.error_code, completion.error_message, request->id);
                    lua_call(L, 2, 0);
                }
            }
            return 0;
        }

        int js_queue_request(
            lua_State* L, const std::shared_ptr<NatsJsState>& js, const std::string& subject, const std::string& payload, long timeout_ms, int mode,
            const std::string& header_block)
        {
            auto client = js->client.lock();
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
            std::shared_ptr<Runtime> rt = js->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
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

        bool read_table_json(lua_State* L, int index, json& out)
        {
            std::string error;
            return json_lua_to_json(L, index, out, 0, error);
        }

        int js_stream_create(lua_State* L)
        {
            auto js = check_js(L, 1);
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config;
            if (!read_table_json(L, 2, config) || !config.is_object())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto name = config.find("name");
            if (name == config.end() || !name->is_string() || !valid_literal_token(name->get<std::string>()))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string subject = "$JS.API.STREAM.CREATE." + name->get<std::string>();
            return js_queue_request(L, js, subject, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_stream_info(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t length = 0;
            const char* value = luaL_checklstring(L, 2, &length);
            std::string name(value, length);
            if (!valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.STREAM.INFO." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_stream_delete(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t length = 0;
            const char* value = luaL_checklstring(L, 2, &length);
            std::string name(value, length);
            if (!valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.STREAM.DELETE." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_stream_list(lua_State* L)
        {
            auto js = check_js(L, 1);
            return js_queue_request(L, js, "$JS.API.STREAM.LIST", "{}", js->timeout_ms, 1, std::string());
        }

        int js_stream_update(lua_State* L)
        {
            auto js = check_js(L, 1);
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config;
            if (!read_table_json(L, 2, config) || !config.is_object())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            auto name = config.find("name");
            if (name == config.end() || !name->is_string() || !valid_literal_token(name->get<std::string>()))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string subject = "$JS.API.STREAM.UPDATE." + name->get<std::string>();
            return js_queue_request(L, js, subject, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_stream_names(lua_State* L)
        {
            auto js = check_js(L, 1);
            return js_queue_request(L, js, "$JS.API.STREAM.NAMES", "{}", js->timeout_ms, 5, std::string());
        }

        int js_consumer_names(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.NAMES." + stream, std::string(), js->timeout_ms, 6, std::string());
        }

        int js_stream_purge(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 2, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string payload = "{}";
            if (lua_istable(L, 3))
            {
                json options;
                if (!read_table_json(L, 3, options) || !options.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                payload = options.dump();
            }
            return js_queue_request(L, js, "$JS.API.STREAM.PURGE." + name, payload, js->timeout_ms, 1, std::string());
        }

        int js_publish(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            std::size_t payload_len = 0;
            const char* payload_value = luaL_checklstring(L, 3, &payload_len);
            std::string payload(payload_value, payload_len);
            long timeout_ms = js->timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
            }
            return js_queue_request(L, js, subject, payload, timeout_ms, 1, std::string());
        }

        int js_consumer_create(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream) || !lua_istable(L, 3))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config;
            if (!read_table_json(L, 3, config) || !config.is_object())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string name;
            auto name_it = config.find("name");
            if (name_it != config.end() && name_it->is_string())
            {
                name = name_it->get<std::string>();
            }
            if (name.empty())
            {
                auto durable = config.find("durable_name");
                if (durable != config.end() && durable->is_string())
                {
                    name = durable->get<std::string>();
                }
            }
            std::string subject = "$JS.API.CONSUMER.CREATE." + stream;
            if (!name.empty())
            {
                if (!valid_literal_token(name))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                subject += "." + name;
            }
            return js_queue_request(L, js, subject, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_consumer_info(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 3, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(stream) || !valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.INFO." + stream + "." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_consumer_delete(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 3, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(stream) || !valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.DELETE." + stream + "." + name, std::string(), js->timeout_ms, 1, std::string());
        }

        int js_consumer_list(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            return js_queue_request(L, js, "$JS.API.CONSUMER.LIST." + stream, "{}", js->timeout_ms, 1, std::string());
        }

        int js_stream_get_message(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json payload = json::object();
            if (lua_type(L, 3) == LUA_TNUMBER)
            {
                long long seq = 0;
                if (!lua_to_int64(L, 3, seq))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                payload["seq"] = seq;
            }
            else if (lua_istable(L, 3))
            {
                if (!read_table_json(L, 3, payload) || !payload.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            else
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (payload.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long timeout_ms = js->timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
            }
            return js_queue_request(L, js, "$JS.API.STREAM.MSG.GET." + stream, payload.dump(), timeout_ms, 1, std::string());
        }

        int js_stream_delete_message(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            if (!valid_literal_token(stream) || lua_type(L, 3) != LUA_TNUMBER)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long long seq = 0;
            if (!lua_to_int64(L, 3, seq) || seq < 0)
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json payload = json::object();
            payload["seq"] = seq;
            if (lua_istable(L, 4))
            {
                payload["no_erase"] = table_bool(L, 4, "no_erase", false);
            }
            return js_queue_request(L, js, "$JS.API.STREAM.MSG.DELETE." + stream, payload.dump(), js->timeout_ms, 1, std::string());
        }

        int js_durable(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t name_len = 0;
            const char* name_value = luaL_checklstring(L, 3, &name_len);
            std::string name(name_value, name_len);
            if (!valid_literal_token(stream) || !valid_literal_token(name))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            json config = json::object();
            if (lua_istable(L, 4))
            {
                if (!read_table_json(L, 4, config) || !config.is_object())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
            }
            config["durable_name"] = name;
            config["name"] = name;
            return js_queue_request(L, js, "$JS.API.CONSUMER.CREATE." + stream + "." + name, config.dump(), js->timeout_ms, 1, std::string());
        }

        int js_request(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t subject_len = 0;
            const char* subject_value = luaL_checklstring(L, 2, &subject_len);
            std::string subject(subject_value, subject_len);
            if (!valid_literal_subject(subject))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            std::string payload;
            if (lua_type(L, 3) == LUA_TTABLE)
            {
                json value;
                if (!read_table_json(L, 3, value))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                payload = value.dump();
            }
            else if (lua_type(L, 3) == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* value = lua_tolstring(L, 3, &length);
                payload.assign(value != nullptr ? value : "", length);
            }
            else if (!lua_isnoneornil(L, 3))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            long timeout_ms = js->timeout_ms;
            if (lua_istable(L, 4))
            {
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
            }
            return js_queue_request(L, js, subject, payload, timeout_ms, 1, std::string());
        }

        int js_pull_await_on_done(lua_State* L)
        {
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            if (lua_isnil(L, 1))
            {
                lua_pushvalue(L, 2);
                lua_call(L, 2, 0);
            }
            else
            {
                lua_call(L, 1, 0);
            }
            return 0;
        }

        int js_pull_await_thunk(lua_State* L)
        {
            auto pull = check_pull(L, lua_upvalueindex(1));
            if (!pull)
            {
                return 0;
            }
            lua_pushvalue(L, 1);
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushcclosure(L, &js_pull_await_on_done, 2);
            int ref = luaL_ref(L, LUA_REGISTRYINDEX);
            unref_ref(L, pull->on_done_ref);
            pull->on_done_ref = ref;
            if (pull->finished.load())
            {
                dispatch_pull_completion(L, pull);
            }
            return 0;
        }

        std::shared_ptr<NatsPull> nats_start_pull(
            const std::shared_ptr<NatsClientState>& client, const std::shared_ptr<Runtime>& rt, const std::string& stream,
            const std::string& consumer, std::size_t batch, long timeout_ms, long expires_ms, bool no_wait)
        {
            auto pull = std::make_shared<NatsPull>();
            pull->runtime = rt;
            pull->client = client;
            if (!client || !rt)
            {
                return pull;
            }
            pull->id = rt->next_id.fetch_add(1);
            pull->sid = client->next_sid.fetch_add(1);
            pull->inbox = client->inbox_prefix + "." + random_token();
            rt->add_aux_handle(pull);
            pull->batch = batch;
            if (!valid_literal_token(stream) || !valid_literal_token(consumer))
            {
                if (rt->io.stopped())
                {
                    pull->settle_error("invalid_argument", "invalid stream or consumer");
                }
                else
                {
                    asio::post(rt->io, [pull]() { pull->settle_error("invalid_argument", "invalid stream or consumer"); });
                }
                return pull;
            }
            if (client->closed.load() || !client->connected.load() || client->io_closed.load()
                || pull->inbox.size() <= client->inbox_prefix.size() + 1)
            {
                if (rt->io.stopped())
                {
                    pull->settle_error("not_connected", "client is not connected");
                }
                else
                {
                    asio::post(rt->io, [pull]() { pull->settle_error("not_connected", "client is not connected"); });
                }
                return pull;
            }

            long long batch_value = static_cast<long long>(batch);
            json request_json;
            request_json["batch"] = batch_value;
            if (expires_ms > 0)
            {
                request_json["expires"] = static_cast<long long>(expires_ms) * 1000000LL;
            }
            if (no_wait)
            {
                request_json["no_wait"] = true;
            }
            std::string payload = request_json.dump();
            std::string api_subject = "$JS.API.CONSUMER.MSG.NEXT." + stream + "." + consumer;
            std::string sub_line = "SUB " + pull->inbox + " " + std::to_string(pull->sid) + "\r\n";
            std::string pub_line = "PUB " + api_subject + " " + pull->inbox + " " + std::to_string(payload.size()) + "\r\n" + payload + "\r\n";

            auto self = client;
            asio::post(rt->io, [self, pull, timeout_ms, sub_line = std::move(sub_line), pub_line = std::move(pub_line)]() mutable {
                if (self->io_closed.load())
                {
                    pull->settle_error("connection_closed", "connection closed");
                    return;
                }
                NatsIoRoute route;
                route.is_request = false;
                route.pull = pull;
                self->routes[pull->sid] = route;
                self->queue_raw(std::make_shared<std::string>(std::move(sub_line)));
                self->queue_raw(std::make_shared<std::string>(std::move(pub_line)));
                if (timeout_ms > 0)
                {
                    auto timer = std::make_shared<asio::steady_timer>(self->tcp_socket.get_executor());
                    timer->expires_after(std::chrono::milliseconds(timeout_ms));
                    std::weak_ptr<NatsPull> weak_pull = pull;
                    timer->async_wait([self, weak_pull](const asio::error_code& ec) {
                        if (ec || self->io_closed.load())
                        {
                            return;
                        }
                        if (auto active = weak_pull.lock())
                        {
                            active->settle_done(true);
                        }
                    });
                    pull->timer = timer;
                }
            });
            return pull;
        }

        void nats_consumeop_luau_dtor(lua_State*, void* memory)
        {
            NatsConsumeOpBox* box = static_cast<NatsConsumeOpBox*>(memory);
            std::shared_ptr<NatsConsumeOp> op = std::move(box->op);
            box->~NatsConsumeOpBox();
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

        void push_consumeop_userdata(lua_State* L, const std::shared_ptr<NatsConsumeOp>& op)
        {
            void* memory = new_userdata_box<NatsConsumeOpBox>(L, &nats_consumeop_luau_dtor);
            new (memory) NatsConsumeOpBox{ op };
            lua_getfield(L, LUA_REGISTRYINDEX, "selenite.nats.consumeop");
            lua_setmetatable(L, -2);
            op->self_ref = register_self_reference(L, -1, true);
        }

        int nats_consumeop_gc(lua_State* L)
        {
            NatsConsumeOpBox* box = static_cast<NatsConsumeOpBox*>(luaL_checkudata(L, 1, "selenite.nats.consumeop"));
            if (box != nullptr)
            {
                if (box->op)
                {
                    box->op->release(L);
                }
                box->~NatsConsumeOpBox();
            }
            return 0;
        }

        int nats_consumeop_await_thunk(lua_State* L)
        {
            NatsConsumeOpBox* box = static_cast<NatsConsumeOpBox*>(luaL_checkudata(L, lua_upvalueindex(1), "selenite.nats.consumeop"));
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

        int js_consume(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t consumer_len = 0;
            const char* consumer_value = luaL_checklstring(L, 3, &consumer_len);
            std::string consumer(consumer_value, consumer_len);
            if (!valid_literal_token(stream) || !valid_literal_token(consumer))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (!lua_isnoneornil(L, 4) && !lua_istable(L, 4))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            std::string queue;
            std::string deliver_subject;
            int on_message_ref = LUA_NOREF;
            long timeout_ms = js->timeout_ms;
            bool create_consumer = false;
            json config = json::object();
            if (lua_istable(L, 4))
            {
                table_string(L, 4, "queue", queue);
                table_string(L, 4, "deliver_subject", deliver_subject);
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
                on_message_ref = take_handler(L, 4, "on_message");
                lua_getfield(L, 4, "config");
                if (!lua_isnil(L, -1))
                {
                    if (!lua_istable(L, -1) || !read_table_json(L, -1, config) || !config.is_object())
                    {
                        lua_pop(L, 1);
                        unref_ref(L, on_message_ref);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    create_consumer = true;
                }
                lua_pop(L, 1);
            }
            if (!queue.empty() && !valid_subject_token(queue))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (create_consumer)
            {
                if (config.contains("name") && config["name"].is_string() && config["name"].get<std::string>() != consumer)
                {
                    unref_ref(L, on_message_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (config.contains("durable_name") && config["durable_name"].is_string() && config["durable_name"].get<std::string>() != consumer)
                {
                    unref_ref(L, on_message_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                config["name"] = consumer;
                if (deliver_subject.empty() && config.contains("deliver_subject"))
                {
                    if (!config["deliver_subject"].is_string())
                    {
                        unref_ref(L, on_message_ref);
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                    deliver_subject = config["deliver_subject"].get<std::string>();
                }
            }
            if (!deliver_subject.empty() && !valid_literal_subject(deliver_subject))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            auto client = js->client.lock();
            if (!client_ready(L, client))
            {
                unref_ref(L, on_message_ref);
                return 2;
            }
            std::shared_ptr<Runtime> rt = js->runtime.lock();
            if (!rt)
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            auto op = std::make_shared<NatsConsumeOp>();
            op->runtime = rt;
            op->client = client;
            op->stream = stream;
            op->consumer = consumer;
            op->queue = queue;
            op->deliver_subject = deliver_subject;
            op->timeout_ms = timeout_ms;
            op->create_consumer = create_consumer;
            op->config = std::move(config);
            op->on_message_ref = on_message_ref;
            if (!rt->add_event_target(op))
            {
                unref_ref(L, on_message_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            push_consumeop_userdata(L, op);
            lua_pushcclosure(L, &nats_consumeop_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int js_pull(lua_State* L)
        {
            auto js = check_js(L, 1);
            std::size_t stream_len = 0;
            const char* stream_value = luaL_checklstring(L, 2, &stream_len);
            std::string stream(stream_value, stream_len);
            std::size_t consumer_len = 0;
            const char* consumer_value = luaL_checklstring(L, 3, &consumer_len);
            std::string consumer(consumer_value, consumer_len);
            if (!valid_literal_token(stream) || !valid_literal_token(consumer))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }

            long long batch_value = 1;
            long timeout_ms = js->timeout_ms;
            long expires_ms = js->timeout_ms;
            bool no_wait = false;
            if (lua_istable(L, 4))
            {
                batch_value = static_cast<long long>(table_integer(L, 4, "batch", 1));
                timeout_ms = table_integer(L, 4, "timeout_ms", js->timeout_ms);
                expires_ms = table_integer(L, 4, "expires_ms", timeout_ms);
                no_wait = table_bool(L, 4, "no_wait", false);
            }
            if (batch_value < 1)
            {
                batch_value = 1;
            }
            if (batch_value > 1000)
            {
                batch_value = 1000;
            }
            if (timeout_ms < 0)
            {
                timeout_ms = 0;
            }
            if (expires_ms < 0)
            {
                expires_ms = 0;
            }

            auto client = js->client.lock();
            if (!client_ready(L, client))
            {
                return 2;
            }
            std::shared_ptr<Runtime> rt = js->runtime.lock();
            if (!rt)
            {
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }

            auto pull = nats_start_pull(client, rt, stream, consumer, static_cast<std::size_t>(batch_value), timeout_ms, expires_ms, no_wait);

            push_state_userdata(L, pull, "selenite.nats.pull");
            unref_self_reference(L, pull->self_ref);
            lua_pushvalue(L, -1);
            lua_pushcclosure(L, &js_pull_await_thunk, 1);
            return lua_yield(L, 1);
        }

        int js_names_response(lua_State* L, const char* field)
        {
            auto request = request_from_upvalue(L, lua_upvalueindex(2));
            NatsCompletion completion;
            if (!request || !claim_completion(*request, completion))
            {
                return 0;
            }
            lua_pushvalue(L, lua_upvalueindex(1));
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
            json parsed = json::parse(completion.payload, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", "jetstream response is not valid json", request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            auto error = parsed.find("error");
            if (error != parsed.end() && !error->is_null())
            {
                lua_pushnil(L);
                push_api_error(L, *error);
                lua_call(L, 2, 0);
                return 0;
            }
            auto names = parsed.find(field);
            if (names == parsed.end() || !names->is_array())
            {
                lua_pushnil(L);
                push_nats_error(L, "invalid_response", "jetstream response has no name list", request->id);
                lua_call(L, 2, 0);
                return 0;
            }
            lua_createtable(L, static_cast<int>(names->size()), 0);
            int position = 1;
            for (const auto& name : *names)
            {
                if (name.is_string())
                {
                    push_string(L, name.get<std::string>());
                    lua_rawseti(L, -2, position++);
                }
            }
            lua_call(L, 1, 0);
            return 0;
        }

        int js_stream_names_response(lua_State* L)
        {
            return js_names_response(L, "streams");
        }

        int js_consumer_names_response(lua_State* L)
        {
            return js_names_response(L, "consumers");
        }

        int js_handle_new(lua_State* L)
        {
            auto client = static_cast<StateBox<NatsClientState>*>(luaL_checkudata(L, 1, "selenite.nats.client"))->state;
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
            auto js = std::make_shared<NatsJsState>();
            js->id = rt->next_id.fetch_add(1);
            js->runtime = rt;
            js->client = client;
            if (lua_istable(L, 2))
            {
                js->timeout_ms = table_integer(L, 2, "timeout_ms", k_nats_default_request_timeout_ms);
            }
            push_state_userdata(L, js, "selenite.nats.jetstream");
            unref_self_reference(L, js->self_ref);
            return 1;
        }

        int nats_js_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "stream_create") == 0)
                {
                    fn = &js_stream_create;
                }
                else if (std::strcmp(key, "stream_info") == 0)
                {
                    fn = &js_stream_info;
                }
                else if (std::strcmp(key, "stream_delete") == 0)
                {
                    fn = &js_stream_delete;
                }
                else if (std::strcmp(key, "stream_list") == 0)
                {
                    fn = &js_stream_list;
                }
                else if (std::strcmp(key, "stream_update") == 0)
                {
                    fn = &js_stream_update;
                }
                else if (std::strcmp(key, "stream_names") == 0)
                {
                    fn = &js_stream_names;
                }
                else if (std::strcmp(key, "stream_purge") == 0)
                {
                    fn = &js_stream_purge;
                }
                else if (std::strcmp(key, "consumer_names") == 0)
                {
                    fn = &js_consumer_names;
                }
                else if (std::strcmp(key, "publish") == 0)
                {
                    fn = &js_publish;
                }
                else if (std::strcmp(key, "consumer_create") == 0)
                {
                    fn = &js_consumer_create;
                }
                else if (std::strcmp(key, "consumer_info") == 0)
                {
                    fn = &js_consumer_info;
                }
                else if (std::strcmp(key, "consumer_delete") == 0)
                {
                    fn = &js_consumer_delete;
                }
                else if (std::strcmp(key, "consumer_list") == 0)
                {
                    fn = &js_consumer_list;
                }
                else if (std::strcmp(key, "stream_get_message") == 0)
                {
                    fn = &js_stream_get_message;
                }
                else if (std::strcmp(key, "stream_delete_message") == 0)
                {
                    fn = &js_stream_delete_message;
                }
                else if (std::strcmp(key, "durable") == 0)
                {
                    fn = &js_durable;
                }
                else if (std::strcmp(key, "request") == 0)
                {
                    fn = &js_request;
                }
                else if (std::strcmp(key, "consume") == 0)
                {
                    fn = &js_consume;
                }
                else if (std::strcmp(key, "pull") == 0)
                {
                    fn = &js_pull;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto js = check_js(L, 1);
                        push_lua_unsigned(L, static_cast<unsigned long long>(js->id));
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

        int nats_js_gc(lua_State* L)
        {
            return state_gc<NatsJsState>(L);
        }

        int nats_pull_gc(lua_State* L)
        {
            return state_gc<NatsPull>(L);
        }

        int nats_pull_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr && std::strcmp(key, "id") == 0)
            {
                fn = [](lua_State* L) {
                    auto pull = check_pull(L, 1);
                    push_lua_unsigned(L, static_cast<unsigned long long>(pull->id));
                    return 1;
                };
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

        int nats_js_message_ack(lua_State* L)
        {
            auto box = static_cast<NatsJsMessageBox*>(luaL_checkudata(L, 1, "selenite.nats.jsmsg"));
            if (!box->message)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (box->message->reply.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "no_reply");
                return 2;
            }
            auto client = box->message->client.lock();
            bool ok = nats_publish_raw(client, box->message->reply, "+ACK");
            if (!ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_js_message_nack(lua_State* L)
        {
            auto box = static_cast<NatsJsMessageBox*>(luaL_checkudata(L, 1, "selenite.nats.jsmsg"));
            if (!box->message)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            if (box->message->reply.empty())
            {
                lua_pushnil(L);
                lua_pushstring(L, "no_reply");
                return 2;
            }
            auto client = box->message->client.lock();
            bool ok = nats_publish_raw(client, box->message->reply, "-NAK");
            if (!ok)
            {
                lua_pushnil(L);
                lua_pushstring(L, "closed");
                return 2;
            }
            lua_pushboolean(L, 1);
            return 1;
        }

        int nats_js_message_index(lua_State* L)
        {
            auto box = static_cast<NatsJsMessageBox*>(luaL_checkudata(L, 1, "selenite.nats.jsmsg"));
            if (!box->message)
            {
                lua_pushnil(L);
                return 1;
            }
            const char* key = lua_tolstring(L, 2, nullptr);
            if (key != nullptr)
            {
                if (std::strcmp(key, "subject") == 0)
                {
                    push_string(L, box->message->subject);
                    return 1;
                }
                if (std::strcmp(key, "payload") == 0)
                {
                    push_string(L, box->message->payload);
                    return 1;
                }
                if (std::strcmp(key, "reply") == 0)
                {
                    push_string(L, box->message->reply);
                    return 1;
                }
                if (std::strcmp(key, "headers") == 0)
                {
                    push_header_table(L, box->message->headers);
                    return 1;
                }
                if (std::strcmp(key, "ack") == 0)
                {
                    lua_pushcclosure(L, &nats_js_message_ack, 0);
                    return 1;
                }
                if (std::strcmp(key, "nack") == 0)
                {
                    lua_pushcclosure(L, &nats_js_message_nack, 0);
                    return 1;
                }
            }
            lua_pushnil(L);
            return 1;
        }

        int nats_js_message_gc(lua_State* L)
        {
            NatsJsMessageBox* box = static_cast<NatsJsMessageBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~NatsJsMessageBox();
            }
            return 0;
        }

    } // namespace nats_detail

} // namespace selenite
