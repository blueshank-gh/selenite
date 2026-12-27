#include "selenite_sql_client_internal.hpp"
#include "selenite_lua_util.hpp"

#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace selenite
{
    using namespace lua_util;

    namespace sql_detail
    {
        namespace
        {
            std::shared_ptr<SqlClientState> check_client(lua_State* L, int index)
            {
                return static_cast<StateBox<SqlClientState>*>(luaL_checkudata(L, index, "selenite.sql.client"))->state;
            }

            std::shared_ptr<SqlAuxBase> check_aux(lua_State* L, int index, const char* metatable)
            {
                return static_cast<StateBox<SqlAuxBase>*>(luaL_checkudata(L, index, metatable))->state;
            }

            bool aux_has_callbacks(const SqlAuxBase& handle)
            {
                return (handle.await.on_response_ref != LUA_NOREF && handle.await.on_response_ref != LUA_REFNIL)
                    || (handle.await.on_error_ref != LUA_NOREF && handle.await.on_error_ref != LUA_REFNIL);
            }

            void anchor_aux_self(lua_State* L, const std::shared_ptr<SqlAuxBase>& handle, int index)
            {
                if (!handle || handle->await.finished.load())
                {
                    return;
                }
                lua_pushvalue(L, index);
                unref_self_reference(L, handle->self_ref);
                handle->self_ref = register_self_reference(L, -1, false);
                lua_pop(L, 1);
            }

            template<typename T> void push_aux(lua_State* L, const std::shared_ptr<T>& handle, const char* metatable)
            {
                std::shared_ptr<SqlAuxBase> base = handle;
                const bool anchor = base && !base->await.finished.load() && aux_has_callbacks(*base);
                push_state_userdata<SqlAuxBase>(L, base, metatable, !anchor);
            }

            void lua_pusherror_table(lua_State* L, const char* code, const char* message, std::uint64_t handle)
            {
                sql_push_error(L, sql_make_error(code, message, {}), handle);
            }

            std::shared_ptr<SqlAuxBase> upvalue_handle(lua_State* L)
            {
                auto* box = static_cast<StateBox<SqlAuxBase>*>(lua_touserdata(L, lua_upvalueindex(2)));
                return box->state;
            }

            int sql_await_forward_response(lua_State* L)
            {
                auto handle = upvalue_handle(L);
                {
                    std::lock_guard<std::mutex> lock(handle->await.mutex);
                    if (handle->await.completion.resumed)
                    {
                        return 0;
                    }
                    handle->await.completion.resumed = true;
                }
                lua_pushvalue(L, lua_upvalueindex(1));
                lua_pushvalue(L, 1);
                lua_call(L, 1, 0);
                return 0;
            }

            int sql_await_forward_error(lua_State* L)
            {
                auto handle = upvalue_handle(L);
                {
                    std::lock_guard<std::mutex> lock(handle->await.mutex);
                    if (handle->await.completion.resumed)
                    {
                        return 0;
                    }
                    handle->await.completion.resumed = true;
                }
                lua_pushvalue(L, lua_upvalueindex(1));
                lua_pushnil(L);
                lua_pushvalue(L, 1);
                lua_call(L, 2, 0);
                return 0;
            }

            int sql_await_thunk(lua_State* L)
            {
                auto handle = static_cast<StateBox<SqlAuxBase>*>(lua_touserdata(L, lua_upvalueindex(1)))->state;
                luaL_checktype(L, 1, LUA_TFUNCTION);

                lua_pushvalue(L, 1);
                lua_pushvalue(L, lua_upvalueindex(1));
                lua_pushcclosure(L, &sql_await_forward_response, 2);
                const int response_ref = luaL_ref(L, LUA_REGISTRYINDEX);
                unref_ref(L, handle->await.on_response_ref);
                handle->await.on_response_ref = response_ref;

                lua_pushvalue(L, 1);
                lua_pushvalue(L, lua_upvalueindex(1));
                lua_pushcclosure(L, &sql_await_forward_error, 2);
                const int error_ref = luaL_ref(L, LUA_REGISTRYINDEX);
                unref_ref(L, handle->await.on_error_ref);
                handle->await.on_error_ref = error_ref;

                bool ready = false;
                SqlAwaitCompletion completion;
                {
                    std::lock_guard<std::mutex> lock(handle->await.mutex);
                    if (handle->await.completion.kind != SqlAwaitCompletion::Kind::none && !handle->await.completion.resumed)
                    {
                        handle->await.completion.resumed = true;
                        ready = true;
                        completion = handle->await.completion;
                    }
                }
                if (ready)
                {
                    lua_pushvalue(L, 1);
                    if (completion.kind == SqlAwaitCompletion::Kind::success)
                    {
                        sql_push_aux_result(L, handle, completion.result);
                        lua_call(L, 1, 0);
                    }
                    else
                    {
                        lua_pushnil(L);
                        sql_push_aux_error(L, handle, completion.error);
                        lua_call(L, 2, 0);
                    }
                    unref_ref(L, handle->await.on_response_ref);
                    unref_ref(L, handle->await.on_error_ref);
                    handle->await.on_response_ref = LUA_NOREF;
                    handle->await.on_error_ref = LUA_NOREF;
                }
                return 0;
            }

            int sql_aux_await_impl(lua_State* L, const std::shared_ptr<SqlAuxBase>& handle)
            {
                if (!handle)
                {
                    lua_pushnil(L);
                    lua_pusherror_table(L, "closed", "handle is closed", 0);
                    return 2;
                }
                bool ready = false;
                SqlAwaitCompletion completion;
                if (handle->await.finished.load())
                {
                    std::lock_guard<std::mutex> lock(handle->await.mutex);
                    if (handle->await.completion.kind != SqlAwaitCompletion::Kind::none)
                    {
                        ready = true;
                        completion = handle->await.completion;
                    }
                }
                if (ready)
                {
                    if (completion.kind == SqlAwaitCompletion::Kind::success)
                    {
                        sql_push_aux_result(L, handle, completion.result);
                        return 1;
                    }
                    lua_pushnil(L);
                    sql_push_aux_error(L, handle, completion.error);
                    return 2;
                }
                if (handle->closed.load() || handle->await.finished.load())
                {
                    lua_pushnil(L);
                    lua_pusherror_table(L, "closed", "handle is closed", static_cast<std::uint64_t>(handle->id));
                    return 2;
                }
                lua_pushvalue(L, 1);
                lua_pushcclosure(L, &sql_await_thunk, 1);
                return lua_yield(L, 1);
            }

            std::shared_ptr<SqlRequest> make_request(lua_State* L, const std::shared_ptr<SqlClientState>& client, SqlQueryOptions& query_options)
            {
                auto runtime = client->runtime.lock();
                auto request = std::make_shared<SqlRequest>();
                request->id = runtime->next_id.fetch_add(1);
                request->runtime = runtime;
                request->client = client;
                request->row_mode_named_ = query_options.row_mode_named;
                request->await.on_response_ref = query_options.on_response_ref;
                request->await.on_error_ref = query_options.on_error_ref;
                query_options.on_response_ref = LUA_NOREF;
                query_options.on_error_ref = LUA_NOREF;
                runtime->add_aux_handle(request);
                return request;
            }

            int sql_request_await(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.request");
                return sql_aux_await_impl(L, handle);
            }

            int sql_aux_set_handler(lua_State* L, const char* metatable, int SqlAwaitState::* slot)
            {
                auto handle = check_aux(L, 1, metatable);
                if (handle->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                const int ref = lua_capture_optional_handler(L, 2);
                unref_ref(L, handle->await.*slot);
                handle->await.*slot = ref;
                if (ref != LUA_NOREF && ref != LUA_REFNIL)
                {
                    anchor_aux_self(L, handle, 1);
                }
                lua_pushvalue(L, 1);
                return 1;
            }

            int sql_request_cancel(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.request");
                {
                    std::lock_guard<std::mutex> lock(handle->await.mutex);
                    if (handle->await.completion.kind != SqlAwaitCompletion::Kind::none)
                    {
                        lua_pushboolean(L, 0);
                        return 1;
                    }
                }
                if (handle->closed.exchange(true))
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                handle->stop_transport();
                handle->release_refs(L);
                if (auto rt = handle->runtime.lock())
                {
                    rt->remove_aux_handle(handle->id, L);
                }
                lua_pushboolean(L, 1);
                return 1;
            }

            int sql_statement_await(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.statement");
                auto statement = std::static_pointer_cast<SqlStatement>(handle);
                if (!handle->await.finished.load())
                {
                    const int status = statement->status.load();
                    if (status == SqlStatement::failed || status == SqlStatement::closed)
                    {
                        SqlError error;
                        if (!statement->get_failure(error))
                        {
                            error = sql_make_error("closed", "statement is closed", {});
                        }
                        lua_pushnil(L);
                        sql_push_error(L, error, static_cast<std::uint64_t>(handle->id));
                        return 2;
                    }
                }
                return sql_aux_await_impl(L, handle);
            }

            int sql_statement_execute(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.statement");
                auto statement = std::static_pointer_cast<SqlStatement>(handle);
                auto client = statement->client.lock();
                if (!client)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (client->closed.load() || client->io_closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "not_connected");
                    return 2;
                }
                if (statement->status.load() == SqlStatement::closed)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                std::vector<SqlParam> params;
                SqlQueryOptions query_options;
                bool has_params = false;
                if (!sql_parse_query_args(L, 2, client->options.command_timeout_ms, params, query_options, has_params))
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (statement->status.load() == SqlStatement::ready && params.size() != statement->param_count.load())
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (client->pending_count.load(std::memory_order_relaxed) >= k_sql_max_pending_requests)
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                auto request = make_request(L, client, query_options);
                SqlCommand command;
                command.kind = SqlCommand::Kind::execute;
                command.sql = statement->sql;
                command.params = std::move(params);
                command.has_params = has_params;
                command.timeout_ms = query_options.timeout_ms;
                command.row_mode_named = query_options.row_mode_named;
                command.decode = query_options.decode;
                command.max_rows = query_options.has_max_rows ? query_options.max_rows : client->options.max_rows;
                command.max_result_bytes = query_options.has_max_result_bytes ? query_options.max_result_bytes : client->options.max_result_bytes;
                command.statement = statement;
                command.request = request;
                if (!client->submit_command(std::move(command), true))
                {
                    unref_ref(L, request->await.on_response_ref);
                    unref_ref(L, request->await.on_error_ref);
                    request->await.on_response_ref = LUA_NOREF;
                    request->await.on_error_ref = LUA_NOREF;
                    if (auto rt = request->runtime.lock())
                    {
                        rt->remove_aux_handle(request->id, L);
                    }
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                push_aux(L, request, "selenite.sql.request");
                return 1;
            }

            int sql_statement_close(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.statement");
                auto statement = std::static_pointer_cast<SqlStatement>(handle);
                const int old_status = statement->status.exchange(SqlStatement::closed);
                if (old_status == SqlStatement::closed)
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                statement->close_queued.store(true);
                if (!handle->await.finished.load())
                {
                    sql_settle_error(handle, sql_make_error("closed", "statement is closed", {}));
                }
                if (auto client = statement->client.lock())
                {
                    if (!client->closed.load() && !client->io_closed.load() && client->connected.load())
                    {
                        SqlCommand command;
                        command.kind = SqlCommand::Kind::statement_close;
                        command.statement = statement;
                        client->submit_command(std::move(command), false);
                    }
                }
                lua_pushboolean(L, 1);
                return 1;
            }

            int sql_transaction_await(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.transaction");
                auto transaction = std::static_pointer_cast<SqlTransaction>(handle);
                if (!handle->await.finished.load())
                {
                    const int status = transaction->status.load();
                    if (status == SqlTransaction::failed || status == SqlTransaction::closed)
                    {
                        SqlError error;
                        if (!transaction->get_failure(error))
                        {
                            error = sql_make_error("closed", "transaction is closed", {});
                        }
                        lua_pushnil(L);
                        sql_push_error(L, error, static_cast<std::uint64_t>(handle->id));
                        return 2;
                    }
                }
                if (handle->await.finished.load())
                {
                    return sql_aux_await_impl(L, handle);
                }
                if (transaction->status.load() == SqlTransaction::active)
                {
                    lua_pushboolean(L, 1);
                    return 1;
                }
                return sql_aux_await_impl(L, handle);
            }

            int sql_transaction_query(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.transaction");
                auto transaction = std::static_pointer_cast<SqlTransaction>(handle);
                auto client = transaction->client.lock();
                if (!client)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (client->closed.load() || client->io_closed.load() || !client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, client->closed.load() || client->io_closed.load() ? "closed" : "not_connected");
                    return 2;
                }
                const int status = transaction->status.load();
                if (status != SqlTransaction::starting && status != SqlTransaction::active)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (lua_type(L, 2) != LUA_TSTRING)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t sql_len = 0;
                const char* sql_text = lua_tolstring(L, 2, &sql_len);
                if (sql_len > k_sql_max_query_bytes)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::string sql(sql_text, sql_len);
                std::vector<SqlParam> params;
                SqlQueryOptions query_options;
                bool has_params = false;
                if (!sql_parse_query_args(L, 3, client->options.command_timeout_ms, params, query_options, has_params))
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (client->pending_count.load(std::memory_order_relaxed) >= k_sql_max_pending_requests)
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                auto request = make_request(L, client, query_options);
                SqlCommand command;
                command.kind = SqlCommand::Kind::query;
                command.sql = std::move(sql);
                command.params = std::move(params);
                command.has_params = has_params;
                command.multi = client->options.multi_statements && !has_params;
                command.timeout_ms = query_options.timeout_ms;
                command.row_mode_named = query_options.row_mode_named;
                command.decode = query_options.decode;
                command.max_rows = query_options.has_max_rows ? query_options.max_rows : client->options.max_rows;
                command.max_result_bytes = query_options.has_max_result_bytes ? query_options.max_result_bytes : client->options.max_result_bytes;
                command.transaction = transaction;
                command.request = request;
                if (!client->submit_command(std::move(command), true))
                {
                    unref_ref(L, request->await.on_response_ref);
                    unref_ref(L, request->await.on_error_ref);
                    request->await.on_response_ref = LUA_NOREF;
                    request->await.on_error_ref = LUA_NOREF;
                    if (auto rt = request->runtime.lock())
                    {
                        rt->remove_aux_handle(request->id, L);
                    }
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                push_aux(L, request, "selenite.sql.request");
                return 1;
            }

            int sql_transaction_finish(lua_State* L, bool commit)
            {
                auto handle = check_aux(L, 1, "selenite.sql.transaction");
                auto transaction = std::static_pointer_cast<SqlTransaction>(handle);
                auto client = transaction->client.lock();
                if (!client)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (client->closed.load() || client->io_closed.load() || !client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, client->closed.load() || client->io_closed.load() ? "closed" : "not_connected");
                    return 2;
                }
                long timeout_ms = client->options.command_timeout_ms;
                int on_response_ref = LUA_NOREF;
                int on_error_ref = LUA_NOREF;
                if (!sql_parse_lifecycle_options(L, 2, client->options.command_timeout_ms, timeout_ms, on_response_ref, on_error_ref))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                const auto release_options = [&]() {
                    unref_ref(L, on_response_ref);
                    unref_ref(L, on_error_ref);
                };
                int expected = transaction->status.load();
                if (expected != SqlTransaction::starting && expected != SqlTransaction::active)
                {
                    release_options();
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!transaction->status.compare_exchange_strong(expected, SqlTransaction::ending))
                {
                    release_options();
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (client->pending_count.load(std::memory_order_relaxed) >= k_sql_max_pending_requests)
                {
                    transaction->status.store(expected);
                    release_options();
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                auto runtime = client->runtime.lock();
                auto request = std::make_shared<SqlRequest>();
                request->id = runtime->next_id.fetch_add(1);
                request->runtime = runtime;
                request->client = client;
                request->row_mode_named_ = true;
                request->await.on_response_ref = on_response_ref;
                request->await.on_error_ref = on_error_ref;
                on_response_ref = LUA_NOREF;
                on_error_ref = LUA_NOREF;
                runtime->add_aux_handle(request);
                SqlCommand command;
                command.kind = commit ? SqlCommand::Kind::commit : SqlCommand::Kind::rollback;
                command.timeout_ms = timeout_ms;
                command.transaction = transaction;
                command.request = request;
                if (!client->submit_command(std::move(command), true))
                {
                    request->release_refs(L);
                    if (auto rt = request->runtime.lock())
                    {
                        rt->remove_aux_handle(request->id, L);
                    }
                    transaction->status.store(expected);
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                push_aux(L, request, "selenite.sql.request");
                return 1;
            }

            int sql_transaction_close(lua_State* L)
            {
                auto handle = check_aux(L, 1, "selenite.sql.transaction");
                auto transaction = std::static_pointer_cast<SqlTransaction>(handle);
                int expected = transaction->status.load();
                if (expected != SqlTransaction::starting && expected != SqlTransaction::active)
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                if (!transaction->status.compare_exchange_strong(expected, SqlTransaction::ending))
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                transaction->rollback_queued.store(true);
                if (auto client = transaction->client.lock())
                {
                    if (!client->closed.load() && !client->io_closed.load() && client->connected.load())
                    {
                        SqlCommand command;
                        command.kind = SqlCommand::Kind::rollback;
                        command.transaction = transaction;
                        if (!client->submit_command(std::move(command), false))
                        {
                            transaction->status.store(SqlTransaction::closed);
                            client->transaction_busy.store(false);
                        }
                    }
                    else
                    {
                        transaction->status.store(SqlTransaction::closed);
                        client->transaction_busy.store(false);
                    }
                }
                else
                {
                    transaction->status.store(SqlTransaction::closed);
                }
                lua_pushboolean(L, 1);
                return 1;
            }

            int sql_client_query(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "not_connected");
                    return 2;
                }
                if (client->transaction_busy.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "busy");
                    return 2;
                }
                if (lua_type(L, 2) != LUA_TSTRING)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t sql_len = 0;
                const char* sql_text = lua_tolstring(L, 2, &sql_len);
                if (sql_len > k_sql_max_query_bytes)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::string sql(sql_text, sql_len);
                std::vector<SqlParam> params;
                SqlQueryOptions query_options;
                bool has_params = false;
                if (!sql_parse_query_args(L, 3, client->options.command_timeout_ms, params, query_options, has_params))
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (client->pending_count.load(std::memory_order_relaxed) >= k_sql_max_pending_requests)
                {
                    sql_release_query_refs(L, query_options);
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                auto request = make_request(L, client, query_options);
                SqlCommand command;
                command.kind = SqlCommand::Kind::query;
                command.sql = std::move(sql);
                command.params = std::move(params);
                command.has_params = has_params;
                command.multi = client->options.multi_statements && !has_params;
                command.timeout_ms = query_options.timeout_ms;
                command.row_mode_named = query_options.row_mode_named;
                command.decode = query_options.decode;
                command.max_rows = query_options.has_max_rows ? query_options.max_rows : client->options.max_rows;
                command.max_result_bytes = query_options.has_max_result_bytes ? query_options.max_result_bytes : client->options.max_result_bytes;
                command.request = request;
                if (!client->submit_command(std::move(command), true))
                {
                    unref_ref(L, request->await.on_response_ref);
                    unref_ref(L, request->await.on_error_ref);
                    request->await.on_response_ref = LUA_NOREF;
                    request->await.on_error_ref = LUA_NOREF;
                    if (auto rt = request->runtime.lock())
                    {
                        rt->remove_aux_handle(request->id, L);
                    }
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                push_aux(L, request, "selenite.sql.request");
                return 1;
            }

            int sql_client_prepare(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "not_connected");
                    return 2;
                }
                if (client->transaction_busy.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "busy");
                    return 2;
                }
                if (lua_type(L, 2) != LUA_TSTRING)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t sql_len = 0;
                const char* sql_text = lua_tolstring(L, 2, &sql_len);
                if (sql_len > k_sql_max_query_bytes)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                long timeout_ms = client->options.command_timeout_ms;
                int on_response_ref = LUA_NOREF;
                int on_error_ref = LUA_NOREF;
                if (!sql_parse_lifecycle_options(L, 3, client->options.command_timeout_ms, timeout_ms, on_response_ref, on_error_ref))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                const auto release_options = [&]() {
                    unref_ref(L, on_response_ref);
                    unref_ref(L, on_error_ref);
                };
                if (client->pending_count.load(std::memory_order_relaxed) >= k_sql_max_pending_requests)
                {
                    release_options();
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                auto runtime = client->runtime.lock();
                auto statement = std::make_shared<SqlStatement>();
                statement->id = runtime->next_id.fetch_add(1);
                statement->runtime = runtime;
                statement->client = client;
                statement->sql.assign(sql_text, sql_len);
                statement->serial = client->statement_serial_counter.fetch_add(1);
                statement->await.on_response_ref = on_response_ref;
                statement->await.on_error_ref = on_error_ref;
                on_response_ref = LUA_NOREF;
                on_error_ref = LUA_NOREF;
                runtime->add_aux_handle(statement);
                client->register_statement(statement);
                SqlCommand command;
                command.kind = SqlCommand::Kind::prepare;
                command.sql = statement->sql;
                command.timeout_ms = timeout_ms;
                command.statement = statement;
                if (!client->submit_command(std::move(command), true))
                {
                    statement->release_refs(L);
                    statement->status.store(SqlStatement::closed);
                    if (auto rt = statement->runtime.lock())
                    {
                        rt->remove_aux_handle(statement->id, L);
                    }
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                push_aux(L, statement, "selenite.sql.statement");
                return 1;
            }

            int sql_client_transaction(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "not_connected");
                    return 2;
                }
                long timeout_ms = client->options.command_timeout_ms;
                int on_response_ref = LUA_NOREF;
                int on_error_ref = LUA_NOREF;
                if (!sql_parse_lifecycle_options(L, 2, client->options.command_timeout_ms, timeout_ms, on_response_ref, on_error_ref))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                const auto release_options = [&]() {
                    unref_ref(L, on_response_ref);
                    unref_ref(L, on_error_ref);
                };
                bool expected_busy = false;
                if (!client->transaction_busy.compare_exchange_strong(expected_busy, true))
                {
                    release_options();
                    lua_pushnil(L);
                    lua_pushstring(L, "busy");
                    return 2;
                }
                if (client->pending_count.load(std::memory_order_relaxed) >= k_sql_max_pending_requests)
                {
                    client->transaction_busy.store(false);
                    release_options();
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                auto runtime = client->runtime.lock();
                auto transaction = std::make_shared<SqlTransaction>();
                transaction->id = runtime->next_id.fetch_add(1);
                transaction->runtime = runtime;
                transaction->client = client;
                transaction->await.on_response_ref = on_response_ref;
                transaction->await.on_error_ref = on_error_ref;
                on_response_ref = LUA_NOREF;
                on_error_ref = LUA_NOREF;
                runtime->add_aux_handle(transaction);
                client->register_transaction(transaction);
                SqlCommand command;
                command.kind = SqlCommand::Kind::begin;
                command.timeout_ms = timeout_ms;
                command.transaction = transaction;
                if (!client->submit_command(std::move(command), true))
                {
                    transaction->release_refs(L);
                    client->transaction_busy.store(false);
                    transaction->status.store(SqlTransaction::failed);
                    if (auto rt = transaction->runtime.lock())
                    {
                        rt->remove_aux_handle(transaction->id, L);
                    }
                    lua_pushnil(L);
                    lua_pushstring(L, "queue_full");
                    return 2;
                }
                push_aux(L, transaction, "selenite.sql.transaction");
                return 1;
            }

            int sql_client_escape(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "not_connected");
                    return 2;
                }
                if (lua_type(L, 2) != LUA_TSTRING)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                std::size_t input_len = 0;
                const char* input_text = lua_tolstring(L, 2, &input_len);
                if (input_len > k_sql_max_query_bytes)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                const std::string input(input_text, input_len);
                std::string escaped;
                if (client->driver_name == "postgres")
                {
                    bool standard_conforming_strings = true;
                    std::string encoding = "UTF8";
                    {
                        std::lock_guard<std::mutex> lock(client->info_mutex);
                        for (const auto& entry : client->parameters)
                        {
                            if (entry.first == "standard_conforming_strings")
                            {
                                standard_conforming_strings = entry.second != "off";
                            }
                            else if (entry.first == "client_encoding")
                            {
                                encoding = entry.second;
                            }
                        }
                    }
                    if (encoding != "UTF8" && encoding != "UNICODE")
                    {
                        lua_pushnil(L);
                        lua_pushstring(L, "unsupported");
                        return 2;
                    }
                    if (!sql_escape_postgres_string(input, standard_conforming_strings, escaped))
                    {
                        lua_pushnil(L);
                        lua_pushstring(L, "invalid_argument");
                        return 2;
                    }
                }
                else if (client->driver_name == "mysql")
                {
                    sql_escape_mysql_string(input, client->no_backslash_escapes.load(), escaped);
                }
                else
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "internal");
                    return 2;
                }
                lua_pushlstring(L, escaped.data(), escaped.size());
                return 1;
            }

            int sql_client_info(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                if (!client->connected.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "not_connected");
                    return 2;
                }
                lua_createtable(L, 0, 8);
                lua_pushlstring(L, client->driver_name.data(), client->driver_name.size());
                lua_setfield(L, -2, "driver");
                {
                    std::lock_guard<std::mutex> lock(client->info_mutex);
                    for (const auto& entry : client->info)
                    {
                        if (entry.second.is_unsigned)
                        {
                            push_lua_unsigned(L, entry.second.number);
                        }
                        else
                        {
                            lua_pushlstring(L, entry.second.text.data(), entry.second.text.size());
                        }
                        lua_setfield(L, -2, entry.first.c_str());
                    }
                    if (!client->parameters.empty())
                    {
                        lua_createtable(L, 0, static_cast<int>(client->parameters.size()));
                        for (const auto& entry : client->parameters)
                        {
                            lua_pushlstring(L, entry.second.data(), entry.second.size());
                            lua_setfield(L, -2, entry.first.c_str());
                        }
                        lua_setfield(L, -2, "parameters");
                    }
                }
                return 1;
            }

            int sql_client_close(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.exchange(true))
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                client->link_status.store(k_sql_link_closed);
                client->stop_transport();
                client->release_refs(L);
                if (auto rt = client->runtime.lock())
                {
                    rt->remove_aux_handle(client->id, L);
                }
                lua_pushboolean(L, 1);
                return 1;
            }

            int sql_client_connect(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                int expected = k_sql_link_disconnected;
                if (!client->link_status.compare_exchange_strong(expected, k_sql_link_connecting))
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                auto self = client;
                asio::post(client->binding.io(), [self]() { self->start_manual_connect(); });
                lua_pushboolean(L, 1);
                return 1;
            }

            int sql_client_disconnect(lua_State* L)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                int status = client->link_status.load();
                while (status == k_sql_link_connecting || status == k_sql_link_connected)
                {
                    if (client->link_status.compare_exchange_weak(status, k_sql_link_disconnected))
                    {
                        client->connected.store(false);
                        client->io_closed.store(true);
                        client->connect_generation.fetch_add(1, std::memory_order_relaxed);
                        auto self = client;
                        asio::post(client->binding.io(), [self]() { self->manual_disconnect(); });
                        lua_pushboolean(L, 1);
                        return 1;
                    }
                }
                lua_pushboolean(L, 0);
                return 1;
            }

            int sql_client_set_handler(lua_State* L, int SqlClientState::* slot)
            {
                auto client = check_client(L, 1);
                if (client->closed.load())
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "closed");
                    return 2;
                }
                const int ref = lua_capture_optional_handler(L, 2);
                unref_ref(L, client.get()->*slot);
                client.get()->*slot = ref;
                lua_pushvalue(L, 1);
                return 1;
            }
        } // namespace

        int sql_client_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "query") == 0)
                {
                    fn = &sql_client_query;
                }
                else if (std::strcmp(key, "prepare") == 0)
                {
                    fn = &sql_client_prepare;
                }
                else if (std::strcmp(key, "transaction") == 0)
                {
                    fn = &sql_client_transaction;
                }
                else if (std::strcmp(key, "connect") == 0)
                {
                    fn = &sql_client_connect;
                }
                else if (std::strcmp(key, "disconnect") == 0)
                {
                    fn = &sql_client_disconnect;
                }
                else if (std::strcmp(key, "on_connect") == 0)
                {
                    fn = [](lua_State* L) { return sql_client_set_handler(L, &SqlClientState::on_connect_ref); };
                }
                else if (std::strcmp(key, "on_disconnect") == 0)
                {
                    fn = [](lua_State* L) { return sql_client_set_handler(L, &SqlClientState::on_disconnect_ref); };
                }
                else if (std::strcmp(key, "on_reconnect") == 0)
                {
                    fn = [](lua_State* L) { return sql_client_set_handler(L, &SqlClientState::on_reconnect_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return sql_client_set_handler(L, &SqlClientState::on_error_ref); };
                }
                else if (std::strcmp(key, "on_notice") == 0)
                {
                    fn = [](lua_State* L) { return sql_client_set_handler(L, &SqlClientState::on_notice_ref); };
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &sql_client_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto client = check_client(L, 1);
                        push_lua_unsigned(L, static_cast<unsigned long long>(client->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "driver") == 0)
                {
                    fn = [](lua_State* L) {
                        auto client = check_client(L, 1);
                        lua_pushlstring(L, client->driver_name.data(), client->driver_name.size());
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_connected") == 0)
                {
                    fn = [](lua_State* L) {
                        auto client = check_client(L, 1);
                        lua_pushboolean(L, (!client->closed.load() && client->connected.load()) ? 1 : 0);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto client = check_client(L, 1);
                        const char* status = "connecting";
                        const int link = client->link_status.load();
                        if (client->closed.load() || link == k_sql_link_closed)
                        {
                            status = "closed";
                        }
                        else if (link == k_sql_link_disconnected)
                        {
                            status = "disconnected";
                        }
                        else if (link == k_sql_link_connected)
                        {
                            status = "connected";
                        }
                        lua_pushstring(L, status);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "transaction_status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto client = check_client(L, 1);
                        const char* status = "idle";
                        if (client->tx_status_code.load() == 1)
                        {
                            status = "transaction";
                        }
                        else if (client->tx_status_code.load() == 2)
                        {
                            status = "failed";
                        }
                        lua_pushstring(L, status);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "escape") == 0)
                {
                    fn = &sql_client_escape;
                }
                else if (std::strcmp(key, "info") == 0)
                {
                    fn = &sql_client_info;
                }
            }
            if (fn == nullptr)
            {
                lua_pushnil(L);
                return 1;
            }
            lua_pushcclosure(L, fn, 0);
            return 1;
        }

        int sql_client_gc(lua_State* L)
        {
            return state_gc<SqlClientState>(L);
        }

        int sql_request_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "await") == 0)
                {
                    fn = &sql_request_await;
                }
                else if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return sql_aux_set_handler(L, "selenite.sql.request", &SqlAwaitState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return sql_aux_set_handler(L, "selenite.sql.request", &SqlAwaitState::on_error_ref); };
                }
                else if (std::strcmp(key, "cancel") == 0 || std::strcmp(key, "close") == 0)
                {
                    fn = &sql_request_cancel;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = check_aux(L, 1, "selenite.sql.request");
                        push_lua_unsigned(L, static_cast<unsigned long long>(handle->id));
                        return 1;
                    };
                }
            }
            if (fn == nullptr)
            {
                lua_pushnil(L);
                return 1;
            }
            lua_pushcclosure(L, fn, 0);
            return 1;
        }

        int sql_request_gc(lua_State* L)
        {
            return state_gc<SqlAuxBase>(L);
        }

        int sql_statement_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "await") == 0)
                {
                    fn = &sql_statement_await;
                }
                else if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return sql_aux_set_handler(L, "selenite.sql.statement", &SqlAwaitState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return sql_aux_set_handler(L, "selenite.sql.statement", &SqlAwaitState::on_error_ref); };
                }
                else if (std::strcmp(key, "execute") == 0)
                {
                    fn = &sql_statement_execute;
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &sql_statement_close;
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = check_aux(L, 1, "selenite.sql.statement");
                        push_lua_unsigned(L, static_cast<unsigned long long>(handle->id));
                        return 1;
                    };
                }
                else if (std::strcmp(key, "param_count") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = std::static_pointer_cast<SqlStatement>(check_aux(L, 1, "selenite.sql.statement"));
                        push_lua_unsigned(L, handle->param_count.load());
                        return 1;
                    };
                }
                else if (std::strcmp(key, "column_count") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = std::static_pointer_cast<SqlStatement>(check_aux(L, 1, "selenite.sql.statement"));
                        push_lua_unsigned(L, handle->column_count.load());
                        return 1;
                    };
                }
                else if (std::strcmp(key, "sql") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = std::static_pointer_cast<SqlStatement>(check_aux(L, 1, "selenite.sql.statement"));
                        lua_pushlstring(L, handle->sql.data(), handle->sql.size());
                        return 1;
                    };
                }
            }
            if (fn == nullptr)
            {
                lua_pushnil(L);
                return 1;
            }
            lua_pushcclosure(L, fn, 0);
            return 1;
        }

        int sql_statement_gc(lua_State* L)
        {
            return state_gc<SqlAuxBase>(L);
        }

        int sql_transaction_index(lua_State* L)
        {
            const char* key = lua_tolstring(L, 2, nullptr);
            lua_CFunction fn = nullptr;
            if (key != nullptr)
            {
                if (std::strcmp(key, "query") == 0)
                {
                    fn = &sql_transaction_query;
                }
                else if (std::strcmp(key, "commit") == 0)
                {
                    fn = [](lua_State* L) { return sql_transaction_finish(L, true); };
                }
                else if (std::strcmp(key, "rollback") == 0)
                {
                    fn = [](lua_State* L) { return sql_transaction_finish(L, false); };
                }
                else if (std::strcmp(key, "await") == 0)
                {
                    fn = &sql_transaction_await;
                }
                else if (std::strcmp(key, "on_response") == 0)
                {
                    fn = [](lua_State* L) { return sql_aux_set_handler(L, "selenite.sql.transaction", &SqlAwaitState::on_response_ref); };
                }
                else if (std::strcmp(key, "on_error") == 0)
                {
                    fn = [](lua_State* L) { return sql_aux_set_handler(L, "selenite.sql.transaction", &SqlAwaitState::on_error_ref); };
                }
                else if (std::strcmp(key, "close") == 0)
                {
                    fn = &sql_transaction_close;
                }
                else if (std::strcmp(key, "status") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = std::static_pointer_cast<SqlTransaction>(check_aux(L, 1, "selenite.sql.transaction"));
                        const char* status = "starting";
                        switch (handle->status.load())
                        {
                            case SqlTransaction::starting:
                                status = "starting";
                                break;
                            case SqlTransaction::active:
                                status = "active";
                                break;
                            case SqlTransaction::failed:
                                status = "failed";
                                break;
                            case SqlTransaction::ending:
                                status = "ending";
                                break;
                            case SqlTransaction::closed:
                                status = "closed";
                                break;
                        }
                        lua_pushstring(L, status);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "is_active") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = std::static_pointer_cast<SqlTransaction>(check_aux(L, 1, "selenite.sql.transaction"));
                        const int status = handle->status.load();
                        lua_pushboolean(L, (status == SqlTransaction::starting || status == SqlTransaction::active) ? 1 : 0);
                        return 1;
                    };
                }
                else if (std::strcmp(key, "id") == 0)
                {
                    fn = [](lua_State* L) {
                        auto handle = check_aux(L, 1, "selenite.sql.transaction");
                        push_lua_unsigned(L, static_cast<unsigned long long>(handle->id));
                        return 1;
                    };
                }
            }
            if (fn == nullptr)
            {
                lua_pushnil(L);
                return 1;
            }
            lua_pushcclosure(L, fn, 0);
            return 1;
        }

        int sql_transaction_gc(lua_State* L)
        {
            return state_gc<SqlAuxBase>(L);
        }
    } // namespace sql_detail
} // namespace selenite
