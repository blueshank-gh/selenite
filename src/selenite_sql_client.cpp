#include "selenite_sql_client_internal.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace selenite
{
    using namespace lua_util;

    namespace sql_detail
    {
        SqlError sql_make_error(const std::string& code, const std::string& message, const std::string& driver)
        {
            SqlError error;
            error.code = code;
            error.message = message;
            error.driver = driver;
            return error;
        }

        void SqlAuxBase::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, await.on_response_ref);
            unref_ref(L, await.on_error_ref);
            await.on_response_ref = LUA_NOREF;
            await.on_error_ref = LUA_NOREF;
        }

        bool SqlAuxBase::dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (!std::holds_alternative<SqlRequestCompletionEvent>(payload))
            {
                return false;
            }
            auto handle = std::static_pointer_cast<SqlAuxBase>(self);
            if (handle->closed.load())
            {
                handle->release_refs(L);
                return true;
            }
            SqlAwaitCompletion completion;
            {
                std::lock_guard<std::mutex> lock(handle->await.mutex);
                completion = handle->await.completion;
            }
            auto cleanup = [&]() { handle->release_refs(L); };
            if (completion.kind == SqlAwaitCompletion::Kind::success)
            {
                if (handle->aux_kind() == SqlAuxKind::request)
                {
                    auto request = std::static_pointer_cast<SqlRequest>(handle);
                    if (auto client = request->client.lock())
                    {
                        for (const SqlNotice& notice : completion.result.notices)
                        {
                            invoke_aux_self(L, client, client->on_notice_ref, [&](lua_State* L) {
                                sql_push_notice(L, notice);
                                return 1;
                            });
                        }
                    }
                }
                if (handle->await.on_response_ref != LUA_NOREF && handle->await.on_response_ref != LUA_REFNIL)
                {
                    const int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, handle->await.on_response_ref);
                    if (handle->success_is_true())
                    {
                        lua_pushboolean(L, 1);
                    }
                    else
                    {
                        sql_push_result(L, completion.result, handle->row_mode_named());
                    }
                    pcall_callback(L, 1, 0, "sql response");
                    lua_settop(L, top);
                }
            }
            else if (completion.kind == SqlAwaitCompletion::Kind::error)
            {
                if (handle->await.on_error_ref != LUA_NOREF && handle->await.on_error_ref != LUA_REFNIL)
                {
                    const int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, handle->await.on_error_ref);
                    sql_push_error(L, completion.error, static_cast<std::uint64_t>(handle->id));
                    pcall_callback(L, 1, 0, "sql error");
                    lua_settop(L, top);
                }
                else if (handle->await.on_response_ref != LUA_NOREF && handle->await.on_response_ref != LUA_REFNIL)
                {
                    const int top = lua_gettop(L);
                    lua_rawgeti(L, LUA_REGISTRYINDEX, handle->await.on_response_ref);
                    lua_pushnil(L);
                    sql_push_error(L, completion.error, static_cast<std::uint64_t>(handle->id));
                    pcall_callback(L, 2, 0, "sql response");
                    lua_settop(L, top);
                }
            }
            cleanup();
            if (auto rt = handle->runtime.lock())
            {
                rt->remove_aux_handle(handle->id, L);
            }
            return true;
        }

        void sql_push_aux_result(lua_State* L, const std::shared_ptr<SqlAuxBase>& handle, const SqlResult& result)
        {
            if (handle->success_is_true())
            {
                lua_pushboolean(L, 1);
            }
            else
            {
                sql_push_result(L, result, handle->row_mode_named());
            }
        }

        void sql_push_aux_error(lua_State* L, const std::shared_ptr<SqlAuxBase>& handle, const SqlError& error)
        {
            sql_push_error(L, error, static_cast<std::uint64_t>(handle->id));
        }

        namespace
        {
            void settle_handle(const std::shared_ptr<SqlAuxBase>& handle, SqlAwaitCompletion::Kind kind, SqlResult result, const SqlError& error)
            {
                if (!handle)
                {
                    return;
                }
                if (handle->await.finished.exchange(true))
                {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(handle->await.mutex);
                    handle->await.completion.kind = kind;
                    handle->await.completion.resumed = false;
                    if (kind == SqlAwaitCompletion::Kind::success)
                    {
                        handle->await.completion.result = std::move(result);
                    }
                    else
                    {
                        handle->await.completion.error = error;
                    }
                }
                if (handle->closed.load())
                {
                    return;
                }
                if (auto rt = handle->runtime.lock())
                {
                    if (!rt->closed.load())
                    {
                        SqlRequestCompletionEvent event;
                        event.target = make_event_target(*handle);
                        rt->post_completion_event(make_stabilized_event(std::move(event)));
                    }
                }
            }
        } // namespace

        void sql_settle_success(const std::shared_ptr<SqlAuxBase>& handle, SqlResult result)
        {
            settle_handle(handle, SqlAwaitCompletion::Kind::success, std::move(result), SqlError{});
        }

        void sql_settle_error(const std::shared_ptr<SqlAuxBase>& handle, const SqlError& error)
        {
            settle_handle(handle, SqlAwaitCompletion::Kind::error, SqlResult{}, error);
        }

        void SqlRequest::invalidate(const SqlError& error)
        {
            sql_settle_error(shared_from_this(), error);
        }

        void SqlRequest::stop_transport()
        {
            await.finished.store(true);
        }

        void SqlStatement::set_failure(const SqlError& error)
        {
            std::lock_guard<std::mutex> lock(failure_mutex);
            failure = error;
            has_failure = true;
        }

        bool SqlStatement::get_failure(SqlError& out)
        {
            std::lock_guard<std::mutex> lock(failure_mutex);
            if (!has_failure)
            {
                return false;
            }
            out = failure;
            return true;
        }

        void SqlStatement::invalidate(const SqlError& error)
        {
            status.store(closed);
            set_failure(error);
            if (!await.finished.load())
            {
                sql_settle_error(shared_from_this(), error);
            }
        }

        void SqlStatement::stop_transport()
        {
            await.finished.store(true);
            const int old_status = status.exchange(closed);
            if ((old_status == preparing || old_status == ready) && !close_queued.exchange(true))
            {
                if (auto c = client.lock())
                {
                    SqlCommand command;
                    command.kind = SqlCommand::Kind::statement_close;
                    command.statement = shared_from_this();
                    c->submit_command(std::move(command), false);
                }
            }
        }

        void SqlTransaction::set_failure(const SqlError& error)
        {
            std::lock_guard<std::mutex> lock(failure_mutex);
            failure = error;
            has_failure = true;
        }

        bool SqlTransaction::get_failure(SqlError& out)
        {
            std::lock_guard<std::mutex> lock(failure_mutex);
            if (!has_failure)
            {
                return false;
            }
            out = failure;
            return true;
        }

        void SqlTransaction::invalidate(const SqlError& error)
        {
            set_failure(error);
            status.store(failed);
            if (!await.finished.load())
            {
                sql_settle_error(shared_from_this(), error);
            }
        }

        void SqlTransaction::stop_transport()
        {
            await.finished.store(true);
            int expected = starting;
            bool should_rollback = false;
            if (status.load() == active)
            {
                expected = active;
                should_rollback = true;
            }
            else if (status.load() == starting)
            {
                expected = starting;
                should_rollback = true;
            }
            if (should_rollback && status.compare_exchange_strong(expected, ending))
            {
                if (!rollback_queued.exchange(true))
                {
                    if (auto c = client.lock())
                    {
                        SqlCommand command;
                        command.kind = SqlCommand::Kind::rollback;
                        command.transaction = shared_from_this();
                        c->submit_command(std::move(command), false);
                    }
                }
            }
        }

        bool sql_command_is_cancelled(const SqlCommand& command)
        {
            return command.request && (command.request->closed.load() || command.request->await.finished.load());
        }

        void sql_cancel_command_handles(SqlCommand& command, const SqlError& error)
        {
            if (command.request && !command.request->closed.load())
            {
                sql_settle_error(command.request, error);
            }
        }

        SqlClientState::SqlClientState(RuntimeIoBinding io_binding)
            : binding(std::move(io_binding))
            , connect_timer(binding.io())
            , reconnect_timer(binding.io())
            , command_timer(binding.io())
        {
        }

        SqlClientState::~SqlClientState()
        {
            io_closed.store(true);
            if (stream)
            {
                stream->close();
                stream.reset();
            }
            driver.reset();
        }

        void SqlClientState::io_set_info(const std::string& key, const std::string& value)
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            for (auto& entry : info)
            {
                if (entry.first == key)
                {
                    entry.second.text = value;
                    entry.second.is_unsigned = false;
                    entry.second.number = 0;
                    return;
                }
            }
            SqlInfoValue info_value;
            info_value.text = value;
            info.emplace_back(key, std::move(info_value));
        }

        void SqlClientState::io_set_info_unsigned(const std::string& key, unsigned long long value)
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            SqlInfoValue info_value;
            info_value.text = std::to_string(value);
            info_value.is_unsigned = true;
            info_value.number = value;
            for (auto& entry : info)
            {
                if (entry.first == key)
                {
                    entry.second = std::move(info_value);
                    return;
                }
            }
            info.emplace_back(key, std::move(info_value));
        }

        void SqlClientState::io_set_parameter(const std::string& key, const std::string& value)
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            for (auto& entry : parameters)
            {
                if (entry.first == key)
                {
                    entry.second = value;
                    return;
                }
            }
            parameters.emplace_back(key, value);
        }

        void SqlClientState::io_set_transaction_status(const char* status)
        {
            if (status == nullptr)
            {
                tx_status_code.store(0);
                return;
            }
            if (std::strcmp(status, "transaction") == 0)
            {
                tx_status_code.store(1);
            }
            else if (std::strcmp(status, "failed") == 0)
            {
                tx_status_code.store(2);
            }
            else
            {
                tx_status_code.store(0);
            }
        }

        void SqlClientState::io_set_no_backslash_escapes(bool enabled)
        {
            no_backslash_escapes.store(enabled);
        }

        const SqlClientOptions& SqlClientState::io_options() const
        {
            return options;
        }

        bool SqlClientState::io_tls_available() const
        {
#if SELENITE_ENABLE_TLS
            return static_cast<bool>(tls_context);
#else
            return false;
#endif
        }

        bool SqlClientState::io_tls_active() const
        {
            return tls_active.load();
        }

        bool SqlClientState::io_multi_statements() const
        {
            return options.multi_statements;
        }

        void SqlClientState::register_statement(const std::shared_ptr<SqlStatement>& statement)
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            statements.erase(
                std::remove_if(statements.begin(), statements.end(), [](const std::weak_ptr<SqlStatement>& weak) { return weak.expired(); }),
                statements.end());
            statements.push_back(statement);
        }

        void SqlClientState::register_transaction(const std::shared_ptr<SqlTransaction>& transaction)
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            transactions.erase(
                std::remove_if(transactions.begin(), transactions.end(), [](const std::weak_ptr<SqlTransaction>& weak) { return weak.expired(); }),
                transactions.end());
            transactions.push_back(transaction);
        }

        void SqlClientState::remove_statement(const std::shared_ptr<SqlStatement>& statement)
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            statements.erase(
                std::remove_if(
                    statements.begin(), statements.end(),
                    [&](const std::weak_ptr<SqlStatement>& weak) {
                        auto locked = weak.lock();
                        return !locked || locked.get() == statement.get();
                    }),
                statements.end());
        }

        void SqlClientState::remove_transaction(const std::shared_ptr<SqlTransaction>& transaction)
        {
            std::lock_guard<std::mutex> lock(handles_mutex);
            transactions.erase(
                std::remove_if(
                    transactions.begin(), transactions.end(),
                    [&](const std::weak_ptr<SqlTransaction>& weak) {
                        auto locked = weak.lock();
                        return !locked || locked.get() == transaction.get();
                    }),
                transactions.end());
        }

        void SqlClientState::invalidate_all_handles(const SqlError& error)
        {
            std::vector<std::weak_ptr<SqlStatement>> statement_list;
            std::vector<std::weak_ptr<SqlTransaction>> transaction_list;
            {
                std::lock_guard<std::mutex> lock(handles_mutex);
                statement_list.swap(statements);
                transaction_list.swap(transactions);
            }
            for (auto& weak : statement_list)
            {
                if (auto statement = weak.lock())
                {
                    statement->invalidate(error);
                }
            }
            for (auto& weak : transaction_list)
            {
                if (auto transaction = weak.lock())
                {
                    transaction->invalidate(error);
                }
            }
            transaction_busy.store(false);
        }

        void SqlClientState::post_error_event(const SqlError& error)
        {
            auto rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            SqlError stored = error;
            if (stored.driver.empty())
            {
                stored.driver = driver_name;
            }
            {
                std::lock_guard<std::mutex> lock(error_mutex);
                client_error = stored;
            }
            SqlClientErrorEvent event;
            event.target = make_event_target(*this);
            event.code = stored.code;
            event.message = stored.message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void SqlClientState::post_disconnect_event(const SqlError& error)
        {
            auto rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            SqlError stored = error;
            if (stored.driver.empty())
            {
                stored.driver = driver_name;
            }
            {
                std::lock_guard<std::mutex> lock(error_mutex);
                disconnect_error = stored;
            }
            SqlClientDisconnectEvent event;
            event.target = make_event_target(*this);
            event.code = stored.code;
            event.message = stored.message;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        void SqlClientState::post_connect_event(bool reconnect_flag)
        {
            auto rt = runtime.lock();
            if (!rt || rt->closed.load() || closed.load())
            {
                return;
            }
            SqlClientConnectEvent event;
            event.target = make_event_target(*this);
            event.reconnect = reconnect_flag;
            rt->post_event(make_stabilized_event(std::move(event)));
        }

        bool SqlClientState::dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>& self, EventPayload& payload, lua_State* L)
        {
            if (closed.load())
            {
                return true;
            }
            auto client = std::static_pointer_cast<SqlClientState>(self);
            if (std::holds_alternative<SqlClientErrorEvent>(payload))
            {
                SqlError error;
                {
                    std::lock_guard<std::mutex> lock(client->error_mutex);
                    error = client->client_error;
                }
                invoke_aux_self(L, self, client->on_error_ref, [&](lua_State* L) {
                    sql_push_error(L, error, static_cast<std::uint64_t>(client->id));
                    return 1;
                });
                return true;
            }
            if (auto* event = std::get_if<SqlClientConnectEvent>(&payload))
            {
                invoke_aux_self(L, self, event->reconnect ? client->on_reconnect_ref : client->on_connect_ref, nullptr);
                return true;
            }
            if (std::holds_alternative<SqlClientDisconnectEvent>(payload))
            {
                SqlError error;
                {
                    std::lock_guard<std::mutex> lock(client->error_mutex);
                    error = client->disconnect_error;
                }
                invoke_aux_self(L, self, client->on_disconnect_ref, [&](lua_State* L) {
                    sql_push_error(L, error, static_cast<std::uint64_t>(client->id));
                    return 1;
                });
                return true;
            }
            return false;
        }

        void SqlClientState::close_socket()
        {
            connect_generation.fetch_add(1, std::memory_order_relaxed);
            connect_timer.cancel();
            reconnect_timer.cancel();
            command_timer.cancel();
            command_timer_armed = false;
            tls_upgrading.store(false);
            tls_callback = nullptr;
            if (stream)
            {
                stream->close();
                stream.reset();
            }
        }

        void SqlClientState::io_send(std::string data)
        {
            if (io_closed.load() || closed.load() || !stream || data.empty())
            {
                return;
            }
            outbound.append_owned(std::move(data));
            if (!outbound.in_flight())
            {
                do_write();
            }
        }

        void SqlClientState::do_write()
        {
            if (io_closed.load() || closed.load() || !stream || !outbound.begin_write())
            {
                return;
            }
            constexpr std::size_t k_coalesce_limit = 64 * 1024;
            const std::size_t slice = outbound.next_slice_size(k_coalesce_limit);
            const std::uint64_t generation = outbound.generation();
            auto self = shared_from_this();
            const std::uint64_t connect_gen = connect_generation.load();
            stream->async_write(
                asio::buffer(outbound.active_data(), slice), [self, generation, connect_gen](const asio::error_code& ec, std::size_t n) {
                    if (connect_gen != self->connect_generation.load())
                    {
                        return;
                    }
                    if (generation != self->outbound.generation())
                    {
                        self->outbound.complete_write(n, generation);
                        if (!self->io_closed.load() && !self->closed.load() && self->stream && self->outbound.has_pending())
                        {
                            self->do_write();
                        }
                        return;
                    }
                    if (ec)
                    {
                        if (ec == asio::error::operation_aborted)
                        {
                            self->outbound.complete_write(0, generation);
                            return;
                        }
                        self->outbound.discard_all();
                        if (self->io_closed.load() || self->closed.load())
                        {
                            return;
                        }
                        const bool was_connected = self->connected.load();
                        SqlError error = sql_make_error(was_connected ? "connection_closed" : "connect_error", ec.message(), self->driver_name);
                        self->terminate(error, was_connected, was_connected);
                        return;
                    }
                    if (self->io_closed.load() || self->closed.load())
                    {
                        self->outbound.complete_write(n, generation);
                        return;
                    }
                    if (self->outbound.complete_write(n, generation))
                    {
                        self->do_write();
                    }
                });
        }

        void SqlClientState::start_read()
        {
            if (io_closed.load() || closed.load() || !stream || tls_upgrading.load())
            {
                return;
            }
            auto self = shared_from_this();
            const std::uint64_t connect_gen = connect_generation.load();
            stream->async_read_some(asio::buffer(read_buffer), [self, connect_gen](const asio::error_code& ec, std::size_t n) {
                if (connect_gen != self->connect_generation.load() || self->io_closed.load() || self->closed.load())
                {
                    return;
                }
                if (ec)
                {
                    if (ec == asio::error::operation_aborted)
                    {
                        return;
                    }
                    const bool was_connected = self->connected.load();
                    SqlError error = sql_make_error(was_connected ? "connection_closed" : "connect_error", ec.message(), self->driver_name);
                    self->terminate(error, was_connected, true);
                    return;
                }
                auto active_driver = self->driver;
                if (!active_driver)
                {
                    return;
                }
                std::string parse_error;
                if (!active_driver->on_data(self->read_buffer.data(), n, parse_error))
                {
                    SqlError error = sql_make_error("protocol_error", parse_error.empty() ? "protocol error" : parse_error, self->driver_name);
                    self->terminate(error, self->connected.load(), false);
                    return;
                }
                if (!self->io_closed.load() && !self->closed.load() && !self->tls_upgrading.load() && self->stream)
                {
                    self->start_read();
                }
            });
        }

        void SqlClientState::start_connect()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            auto self = shared_from_this();
            auto rt = runtime.lock();
            if (!rt)
            {
                SqlError error = sql_make_error("internal", "no runtime", driver_name);
                terminate(error, false, false);
                return;
            }
            terminating.store(false);
            connected.store(false);
            io_closed.store(false);
            tls_active.store(false);
            tls_upgrading.store(false);
            link_status.store(k_sql_link_connecting);
            ever_connected = ever_connected && reconnecting;
            if (!reconnecting)
            {
                reconnect_attempts = 0;
            }
            outbound.discard_all();
            outbound.reset_generation();
            command_in_flight = false;
            if (!commands.empty())
            {
                commands.clear();
            }
            {
                std::lock_guard<std::mutex> lock(info_mutex);
                info.clear();
                parameters.clear();
            }
            driver = factory ? std::shared_ptr<SqlDriverSession>(factory(*this)) : nullptr;
            if (!driver)
            {
                SqlError error = sql_make_error("internal", "missing SQL driver", driver_name);
                terminate(error, false, false);
                return;
            }
            const std::uint64_t connect_gen = connect_generation.fetch_add(1, std::memory_order_relaxed) + 1;
            if (options.connect_timeout_ms > 0)
            {
                connect_timer.expires_after(std::chrono::milliseconds(options.connect_timeout_ms));
                connect_timer.async_wait([self, connect_gen](const asio::error_code& ec) {
                    if (ec || self->connected.load() || self->io_closed.load() || self->closed.load()
                        || self->connect_generation.load() != connect_gen)
                    {
                        return;
                    }
                    SqlError error = sql_make_error("timeout", "connect timeout", self->driver_name);
                    self->terminate(error, false, true);
                });
            }
            auto socket = std::make_shared<asio::ip::tcp::socket>(binding.io());
            auto resolver = std::make_shared<asio::ip::tcp::resolver>(binding.io());
            const std::string host_value = options.host;
            const std::string service = std::to_string(options.port);
            resolver->async_resolve(
                host_value, service,
                [self, socket, resolver, connect_gen](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                    if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != connect_gen)
                    {
                        return;
                    }
                    if (ec)
                    {
                        SqlError error = sql_make_error("dns_error", ec.message(), self->driver_name);
                        self->terminate(error, false, true);
                        return;
                    }
                    asio::async_connect(
                        *socket, results, [self, socket, connect_gen](const asio::error_code& connect_ec, const asio::ip::tcp::endpoint&) {
                            if (self->closed.load() || self->io_closed.load() || self->connect_generation.load() != connect_gen)
                            {
                                return;
                            }
                            if (connect_ec)
                            {
                                SqlError error = sql_make_error("connect_error", connect_ec.message(), self->driver_name);
                                self->terminate(error, false, true);
                                return;
                            }
                            asio::error_code option_ec;
                            socket->set_option(asio::ip::tcp::no_delay(true), option_ec);
                            self->after_tcp_connect(std::move(*socket));
                        });
                });
        }

        void SqlClientState::after_tcp_connect(asio::ip::tcp::socket socket)
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            const std::string server_name = options.server_name.empty() ? options.host : options.server_name;
            stream = std::make_shared<SocketStream>(
                std::move(socket),
#if SELENITE_ENABLE_TLS
                nullptr,
#endif
                true, options.verify_tls, server_name);
            start_read();
            auto active_driver = driver;
            if (active_driver)
            {
                active_driver->start(*this);
            }
        }

        void SqlClientState::io_start_tls(std::function<void(const std::shared_ptr<SqlError>&)> callback)
        {
            if (io_closed.load() || closed.load() || !stream)
            {
                auto error = std::make_shared<SqlError>(sql_make_error("connection_closed", "connection closed", driver_name));
                if (callback)
                {
                    callback(error);
                }
                return;
            }
#if SELENITE_ENABLE_TLS
            if (tls_active.load())
            {
                if (callback)
                {
                    callback(nullptr);
                }
                return;
            }
            if (!tls_context || !stream->can_upgrade_client_tls())
            {
                auto error = std::make_shared<SqlError>(sql_make_error(
                    tls_context ? "tls_error" : "tls_unavailable", tls_context ? "TLS upgrade unavailable" : "TLS unavailable", driver_name));
                if (callback)
                {
                    callback(error);
                }
                return;
            }
            tls_upgrading.store(true);
            tls_callback = std::move(callback);
            const std::uint64_t connect_gen = connect_generation.load();
            auto self = shared_from_this();
            const std::string server_name = options.server_name.empty() ? options.host : options.server_name;
            stream->async_upgrade_client_tls(
                tls_context, options.verify_tls, server_name, tls_session, [self, connect_gen](const asio::error_code& ec) {
                    if (connect_gen != self->connect_generation.load() || self->io_closed.load() || self->closed.load())
                    {
                        return;
                    }
                    self->tls_upgrading.store(false);
                    auto cb = std::move(self->tls_callback);
                    self->tls_callback = nullptr;
                    auto driver_keep = self->driver;
                    if (ec)
                    {
                        auto error = std::make_shared<SqlError>(sql_make_error("tls_error", ec.message(), self->driver_name));
                        if (cb)
                        {
                            cb(error);
                        }
                        if (!self->io_closed.load() && !self->closed.load())
                        {
                            self->terminate(*error, self->connected.load(), false);
                        }
                        return;
                    }
                    self->tls_active.store(true);
                    if (cb)
                    {
                        cb(nullptr);
                    }
                    if (!self->io_closed.load() && !self->closed.load() && !self->tls_upgrading.load() && self->stream)
                    {
                        self->start_read();
                    }
                });
#else
            auto driver_keep = driver;
            auto error = std::make_shared<SqlError>(sql_make_error("tls_unavailable", "TLS unavailable", driver_name));
            if (callback)
            {
                callback(error);
            }
            terminate(*error, connected.load(), false);
#endif
        }

        void SqlClientState::io_finish_connect()
        {
            if (io_closed.load() || closed.load())
            {
                return;
            }
            connect_timer.cancel();
            if (connected.exchange(true))
            {
                return;
            }
            ever_connected = true;
            const bool reconnect_flag = was_reconnect;
            was_reconnect = false;
            reconnecting = false;
            reconnect_attempts = 0;
            terminating.store(false);
            link_status.store(k_sql_link_connected);
            post_connect_event(reconnect_flag);
            pump_commands();
        }

        void SqlClientState::io_fail_connect(const SqlError& error)
        {
            terminate(error, false, false);
        }

        void SqlClientState::io_fail(const SqlError& error)
        {
            const bool was_connected = connected.load();
            const bool retryable = error.code == "connection_closed" || error.code == "timeout";
            terminate(error, was_connected, retryable);
        }

        void SqlClientState::io_complete_command(SqlCommandOutcome outcome)
        {
            complete_current_command(std::move(outcome));
        }

        void SqlClientState::arm_command_timer(std::uint64_t generation)
        {
            if (current_command.timeout_ms <= 0)
            {
                command_timer_armed = false;
                return;
            }
            command_timer_armed = true;
            command_timer.expires_after(std::chrono::milliseconds(current_command.timeout_ms));
            auto self = shared_from_this();
            command_timer.async_wait([self, generation](const asio::error_code& ec) {
                if (ec || self->io_closed.load() || self->closed.load() || !self->command_in_flight || self->command_generation != generation)
                {
                    return;
                }
                SqlError error = sql_make_error("timeout", "query timeout", self->driver_name);
                self->terminate(error, self->connected.load(), true);
            });
        }

        bool SqlClientState::submit_command(SqlCommand command, bool enforce_limit)
        {
            if (closed.load() || io_closed.load())
            {
                return false;
            }
            if (enforce_limit)
            {
                const std::size_t count = pending_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (count > k_sql_max_pending_requests)
                {
                    pending_count.fetch_sub(1, std::memory_order_relaxed);
                    return false;
                }
            }
            else
            {
                pending_count.fetch_add(1, std::memory_order_relaxed);
            }
            auto self = shared_from_this();
            asio::post(binding.io(), [self, command = std::move(command)]() mutable { self->on_owner_command(std::move(command)); });
            return true;
        }

        void SqlClientState::on_owner_command(SqlCommand command)
        {
            if (io_closed.load() || closed.load() || !connected.load())
            {
                pending_count.fetch_sub(1, std::memory_order_relaxed);
                const bool is_closed = closed.load();
                SqlError error = sql_make_error(
                    is_closed ? "closed" : "connection_closed", is_closed ? "client is closed" : "connection is not open", driver_name);
                SqlCommandOutcome outcome;
                outcome.ok = false;
                outcome.error = error;
                switch (command.kind)
                {
                    case SqlCommand::Kind::query:
                    case SqlCommand::Kind::execute:
                    case SqlCommand::Kind::commit:
                    case SqlCommand::Kind::rollback:
                        if ((command.kind == SqlCommand::Kind::commit || command.kind == SqlCommand::Kind::rollback) && command.transaction)
                        {
                            command.transaction->set_failure(error);
                            command.transaction->status.store(SqlTransaction::closed);
                            transaction_busy.store(false);
                        }
                        if (command.request)
                        {
                            sql_settle_error(command.request, error);
                        }
                        break;
                    case SqlCommand::Kind::prepare:
                        if (command.statement)
                        {
                            command.statement->set_failure(error);
                            command.statement->status.store(SqlStatement::failed);
                            sql_settle_error(command.statement, error);
                        }
                        break;
                    case SqlCommand::Kind::statement_close:
                        break;
                    case SqlCommand::Kind::begin:
                        if (command.transaction)
                        {
                            command.transaction->set_failure(error);
                            command.transaction->status.store(SqlTransaction::failed);
                            sql_settle_error(command.transaction, error);
                        }
                        transaction_busy.store(false);
                        break;
                }
                return;
            }
            commands.push_back(std::move(command));
            pump_commands();
        }

        void SqlClientState::fail_command_handles(SqlCommand& command, const SqlError& error, bool)
        {
            if (command.request && !command.request->closed.load())
            {
                sql_settle_error(command.request, error);
            }
        }

        void SqlClientState::fail_queued_commands(const SqlError& error)
        {
            while (!commands.empty())
            {
                SqlCommand command = std::move(commands.front());
                commands.pop_front();
                pending_count.fetch_sub(1, std::memory_order_relaxed);
                fail_command_handles(command, error, false);
            }
        }

        void SqlClientState::pump_commands()
        {
            if (pumping_commands)
            {
                return;
            }
            pumping_commands = true;

            struct ResetPumping
            {
                bool& flag;

                ~ResetPumping()
                {
                    flag = false;
                }
            } reset{ pumping_commands };

            while (!command_in_flight && !commands.empty() && connected.load() && !io_closed.load() && !closed.load() && driver)
            {
                SqlCommand command = std::move(commands.front());
                commands.pop_front();
                pending_count.fetch_sub(1, std::memory_order_relaxed);
                if (sql_command_is_cancelled(command))
                {
                    continue;
                }
                if (command.kind == SqlCommand::Kind::prepare && command.statement)
                {
                    if (command.statement->status.load() == SqlStatement::closed)
                    {
                        continue;
                    }
                }
                if (command.kind == SqlCommand::Kind::execute && command.statement)
                {
                    const int status = command.statement->status.load();
                    if (status == SqlStatement::closed)
                    {
                        if (command.request)
                        {
                            sql_settle_error(command.request, sql_make_error("closed", "statement is closed", driver_name));
                        }
                        continue;
                    }
                    if (status == SqlStatement::failed)
                    {
                        SqlError error;
                        if (!command.statement->get_failure(error))
                        {
                            error = sql_make_error("closed", "statement failed", driver_name);
                        }
                        if (command.request)
                        {
                            sql_settle_error(command.request, error);
                        }
                        continue;
                    }
                    if (status == SqlStatement::ready && command.params.size() != command.statement->param_count.load())
                    {
                        if (command.request)
                        {
                            sql_settle_error(command.request, sql_make_error("invalid_argument", "parameter count mismatch", driver_name));
                        }
                        continue;
                    }
                }
                if ((command.kind == SqlCommand::Kind::query || command.kind == SqlCommand::Kind::commit
                     || command.kind == SqlCommand::Kind::rollback)
                    && command.transaction)
                {
                    const int status = command.transaction->status.load();
                    if (status == SqlTransaction::failed || status == SqlTransaction::closed)
                    {
                        SqlError error;
                        if (!command.transaction->get_failure(error))
                        {
                            error = sql_make_error("closed", "transaction is closed", driver_name);
                        }
                        if (command.request)
                        {
                            sql_settle_error(command.request, error);
                        }
                        if (command.kind != SqlCommand::Kind::query)
                        {
                            transaction_busy.store(false);
                        }
                        continue;
                    }
                }
                if (command.kind == SqlCommand::Kind::begin && command.transaction)
                {
                    const int status = command.transaction->status.load();
                    if (status == SqlTransaction::failed || status == SqlTransaction::closed)
                    {
                        if (command.transaction && !command.transaction->await.finished.load())
                        {
                            SqlError error;
                            if (!command.transaction->get_failure(error))
                            {
                                error = sql_make_error("closed", "transaction is closed", driver_name);
                            }
                            sql_settle_error(command.transaction, error);
                        }
                        transaction_busy.store(false);
                        continue;
                    }
                }
                current_command = std::move(command);
                command_in_flight = true;
                const std::uint64_t generation = ++command_generation;
                arm_command_timer(generation);
                auto active_driver = driver;
                std::string error_message;
                if (!active_driver || !active_driver->start_command(current_command, error_message))
                {
                    SqlError error = sql_make_error("protocol_error", error_message.empty() ? "command encode failed" : error_message, driver_name);
                    terminate(error, true, false);
                    return;
                }
                if (command_in_flight)
                {
                    break;
                }
            }
        }

        void SqlClientState::complete_current_command(SqlCommandOutcome outcome)
        {
            if (!command_in_flight)
            {
                return;
            }
            command_in_flight = false;
            ++command_generation;
            if (command_timer_armed)
            {
                command_timer.cancel();
                command_timer_armed = false;
            }
            SqlCommand command = std::move(current_command);
            SqlError error = outcome.error;
            if (error.driver.empty())
            {
                error.driver = driver_name;
            }
            if (!outcome.ok && error.code.empty())
            {
                error.code = "sql_error";
            }
            switch (command.kind)
            {
                case SqlCommand::Kind::query:
                case SqlCommand::Kind::execute:
                    if (command.request)
                    {
                        if (outcome.ok)
                        {
                            sql_settle_success(command.request, std::move(outcome.result));
                        }
                        else
                        {
                            sql_settle_error(command.request, error);
                        }
                    }
                    break;
                case SqlCommand::Kind::prepare:
                    if (command.statement)
                    {
                        if (outcome.ok)
                        {
                            if (command.statement->status.load() == SqlStatement::preparing)
                            {
                                command.statement->param_count.store(outcome.param_count);
                                command.statement->column_count.store(outcome.column_count);
                                command.statement->status.store(SqlStatement::ready);
                                sql_settle_success(command.statement, SqlResult{});
                            }
                        }
                        else
                        {
                            command.statement->set_failure(error);
                            if (command.statement->status.load() == SqlStatement::preparing)
                            {
                                command.statement->status.store(SqlStatement::failed);
                                sql_settle_error(command.statement, error);
                            }
                        }
                    }
                    break;
                case SqlCommand::Kind::statement_close:
                    if (command.statement)
                    {
                        if (command.statement->status.load() != SqlStatement::failed)
                        {
                            command.statement->status.store(SqlStatement::closed);
                        }
                    }
                    break;
                case SqlCommand::Kind::begin:
                    if (command.transaction)
                    {
                        if (outcome.ok)
                        {
                            int expected = SqlTransaction::starting;
                            command.transaction->status.compare_exchange_strong(expected, SqlTransaction::active);
                            sql_settle_success(command.transaction, SqlResult{});
                        }
                        else
                        {
                            command.transaction->set_failure(error);
                            command.transaction->status.store(SqlTransaction::failed);
                            transaction_busy.store(false);
                            sql_settle_error(command.transaction, error);
                        }
                    }
                    break;
                case SqlCommand::Kind::commit:
                case SqlCommand::Kind::rollback:
                    if (command.transaction)
                    {
                        command.transaction->status.store(SqlTransaction::closed);
                        transaction_busy.store(false);
                    }
                    if (command.request)
                    {
                        if (outcome.ok)
                        {
                            sql_settle_success(command.request, std::move(outcome.result));
                        }
                        else
                        {
                            sql_settle_error(command.request, error);
                        }
                    }
                    break;
            }
            pump_commands();
        }

        void SqlClientState::terminate(const SqlError& error_in, bool notify_disconnect, bool retryable)
        {
            bool expected = false;
            if (!terminating.compare_exchange_strong(expected, true))
            {
                return;
            }
            const bool was_connected = connected.exchange(false);
            if (was_connected)
            {
                ever_connected = true;
            }
            io_closed.store(true);
            close_socket();
            outbound.discard_all();
            outbound.reset_generation();
            tls_active.store(false);
            SqlError error = error_in;
            if (error.driver.empty())
            {
                error.driver = driver_name;
            }
            if (error.code.empty())
            {
                error.code = "internal";
            }
            SqlError closed_error = sql_make_error("connection_closed", error.message.empty() ? "connection closed" : error.message, driver_name);
            if (command_in_flight)
            {
                command_in_flight = false;
                ++command_generation;
                SqlCommand command = std::move(current_command);
                fail_command_handles(command, error, false);
            }
            fail_queued_commands(closed_error);
            invalidate_all_handles(closed_error);
            transaction_busy.store(false);
            tx_status_code.store(0);
            driver.reset();
            if (closed.load())
            {
                link_status.store(k_sql_link_closed);
                return;
            }
            post_error_event(error);
            if (notify_disconnect && was_connected)
            {
                post_disconnect_event(error);
            }
            if (!retryable || !schedule_reconnect(error.code))
            {
                link_status.store(k_sql_link_disconnected);
            }
            else
            {
                link_status.store(k_sql_link_connecting);
            }
        }

        bool SqlClientState::schedule_reconnect(const std::string& code)
        {
            if (!options.reconnect || closed.load() || !ever_connected)
            {
                return false;
            }
            if (code == "tls_unavailable" || code == "tls_config" || code == "tls_error" || code == "protocol_error" || code == "auth_error"
                || code == "auth_requires_tls" || code == "unsupported" || code == "internal" || code == "invalid_argument" || code == "sql_error")
            {
                return false;
            }
            if (options.max_reconnect_attempts > 0 && reconnect_attempts >= options.max_reconnect_attempts)
            {
                post_error_event(sql_make_error("reconnect_exhausted", "reconnect attempts exhausted", driver_name));
                return false;
            }
            ++reconnect_attempts;
            long delay_ms = options.reconnect_delay_ms;
            for (long i = 1; i < reconnect_attempts && delay_ms < k_sql_max_reconnect_delay_ms; ++i)
            {
                delay_ms = std::min(delay_ms * 2, k_sql_max_reconnect_delay_ms);
            }
            if (options.reconnect_jitter_ms > 0)
            {
                thread_local std::mt19937_64 rng(std::random_device{}());
                std::uniform_int_distribution<long> jitter(0, options.reconnect_jitter_ms);
                delay_ms += jitter(rng);
            }
            reconnecting = true;
            auto self = shared_from_this();
            const std::uint64_t generation = connect_generation.load(std::memory_order_relaxed);
            reconnect_timer.expires_after(std::chrono::milliseconds(delay_ms));
            reconnect_timer.async_wait([self, generation](const asio::error_code& ec) {
                if (ec || self->closed.load() || self->connect_generation.load(std::memory_order_relaxed) != generation)
                {
                    return;
                }
                self->start_reconnect();
            });
            return true;
        }

        void SqlClientState::start_reconnect()
        {
            if (closed.load())
            {
                return;
            }
            was_reconnect = true;
            terminating.store(false);
            io_closed.store(false);
            start_connect();
        }

        void SqlClientState::shutdown_on_io()
        {
            io_closed.store(true);
            connected.store(false);
            link_status.store(k_sql_link_closed);
            close_socket();
            outbound.discard_all();
            outbound.reset_generation();
            tls_active.store(false);
            SqlError closed_error = sql_make_error("connection_closed", "client closed", driver_name);
            if (command_in_flight)
            {
                command_in_flight = false;
                ++command_generation;
                SqlCommand command = std::move(current_command);
                fail_command_handles(command, closed_error, false);
            }
            fail_queued_commands(closed_error);
            invalidate_all_handles(closed_error);
            transaction_busy.store(false);
            tx_status_code.store(0);
            driver.reset();
        }

        void SqlClientState::manual_disconnect()
        {
            if (closed.load())
            {
                return;
            }
            io_closed.store(true);
            connected.store(false);
            close_socket();
            outbound.discard_all();
            outbound.reset_generation();
            tls_active.store(false);
            SqlError closed_error = sql_make_error("connection_closed", "client disconnected", driver_name);
            if (command_in_flight)
            {
                command_in_flight = false;
                ++command_generation;
                SqlCommand command = std::move(current_command);
                fail_command_handles(command, closed_error, false);
            }
            fail_queued_commands(closed_error);
            invalidate_all_handles(closed_error);
            transaction_busy.store(false);
            tx_status_code.store(0);
            driver.reset();
            ever_connected = false;
            reconnecting = false;
            was_reconnect = false;
            reconnect_attempts = 0;
            terminating.store(false);
        }

        void SqlClientState::start_manual_connect()
        {
            if (closed.load())
            {
                return;
            }
            ever_connected = false;
            reconnecting = false;
            was_reconnect = false;
            reconnect_attempts = 0;
            terminating.store(false);
            io_closed.store(false);
            start_connect();
        }

        void SqlClientState::stop_transport()
        {
            auto self = shared_from_this();
            auto rt = runtime.lock();
            if (rt)
            {
                if (binding.io().stopped())
                {
                    shutdown_on_io();
                    return;
                }
                asio::post(binding.io(), [self]() { self->shutdown_on_io(); });
                return;
            }
            shutdown_on_io();
        }

        void SqlClientState::release_refs(lua_State* L)
        {
            unref_self_reference(L, self_ref);
            unref_ref(L, on_connect_ref);
            unref_ref(L, on_disconnect_ref);
            unref_ref(L, on_reconnect_ref);
            unref_ref(L, on_error_ref);
            unref_ref(L, on_notice_ref);
        }

        void sql_client_setup_metatables(lua_State* L)
        {
            if (luaL_newmetatable(L, "selenite.sql.client") != 0)
            {
                lua_pushcclosure(L, &sql_client_index, 0);
                lua_setfield(L, -2, "__index");
                lua_pushcclosure(L, &sql_client_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
            if (luaL_newmetatable(L, "selenite.sql.request") != 0)
            {
                lua_pushcclosure(L, &sql_request_index, 0);
                lua_setfield(L, -2, "__index");
                lua_pushcclosure(L, &sql_request_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
            if (luaL_newmetatable(L, "selenite.sql.statement") != 0)
            {
                lua_pushcclosure(L, &sql_statement_index, 0);
                lua_setfield(L, -2, "__index");
                lua_pushcclosure(L, &sql_statement_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
            if (luaL_newmetatable(L, "selenite.sql.transaction") != 0)
            {
                lua_pushcclosure(L, &sql_transaction_index, 0);
                lua_setfield(L, -2, "__index");
                lua_pushcclosure(L, &sql_transaction_gc, 0);
                lua_setfield(L, -2, "__gc");
            }
            lua_pop(L, 1);
        }

        void sql_read_client_callbacks(lua_State* L, int options_index, SqlConnectConfig& config)
        {
            if (options_index <= 0 || lua_isnoneornil(L, options_index) || !lua_istable(L, options_index))
            {
                return;
            }
            config.on_connect_ref = take_handler(L, options_index, "on_connect");
            config.on_disconnect_ref = take_handler(L, options_index, "on_disconnect");
            config.on_reconnect_ref = take_handler(L, options_index, "on_reconnect");
            config.on_error_ref = take_handler(L, options_index, "on_error");
            config.on_notice_ref = take_handler(L, options_index, "on_notice");
        }

        int push_sql_client(lua_State* L, SqlConnectConfig config)
        {
            auto runtime = get_runtime(L);
            if (!runtime)
            {
                unref_ref(L, config.on_connect_ref);
                unref_ref(L, config.on_disconnect_ref);
                unref_ref(L, config.on_reconnect_ref);
                unref_ref(L, config.on_error_ref);
                unref_ref(L, config.on_notice_ref);
                lua_pushnil(L);
                lua_pushstring(L, "no runtime");
                return 2;
            }
            if (config.options.server_name.empty())
            {
                config.options.server_name = config.options.host;
            }
            const std::string tls_error = sql_validate_tls(config.options);
            if (!tls_error.empty())
            {
                unref_ref(L, config.on_connect_ref);
                unref_ref(L, config.on_disconnect_ref);
                unref_ref(L, config.on_reconnect_ref);
                unref_ref(L, config.on_error_ref);
                unref_ref(L, config.on_notice_ref);
                lua_pushnil(L);
                lua_pushstring(L, tls_error.c_str());
                return 2;
            }
            std::shared_ptr<SqlClientState> state = std::make_shared<SqlClientState>(runtime->io_pool.choose_binding());
            state->id = runtime->next_id.fetch_add(1);
            state->runtime = runtime;
            state->driver_name = config.driver;
            state->options = config.options;
            state->factory = std::move(config.factory);
            state->on_connect_ref = config.on_connect_ref;
            state->on_disconnect_ref = config.on_disconnect_ref;
            state->on_reconnect_ref = config.on_reconnect_ref;
            state->on_error_ref = config.on_error_ref;
            state->on_notice_ref = config.on_notice_ref;
#if SELENITE_ENABLE_TLS
            if (state->options.ssl_mode != SqlSslMode::disable)
            {
                std::string tls_create_error;
                state->tls_context = runtime->tls_context_cache
                    ? runtime->tls_context_cache->get(
                          state->options.verify_tls, state->options.ca_pem, state->options.cert_pem, state->options.key_pem, tls_create_error)
                    : make_client_tls_context(
                          state->options.verify_tls, state->options.ca_pem, state->options.cert_pem, state->options.key_pem, tls_create_error);
                if (!state->tls_context || !tls_create_error.empty())
                {
                    unref_ref(L, state->on_connect_ref);
                    unref_ref(L, state->on_disconnect_ref);
                    unref_ref(L, state->on_reconnect_ref);
                    unref_ref(L, state->on_error_ref);
                    unref_ref(L, state->on_notice_ref);
                    lua_pushnil(L);
                    lua_pushstring(L, "tls_config");
                    return 2;
                }
                state->tls_session = std::make_shared<ClientTlsSession>();
            }
#else
            if (state->options.ssl_mode == SqlSslMode::require)
            {
                unref_ref(L, state->on_connect_ref);
                unref_ref(L, state->on_disconnect_ref);
                unref_ref(L, state->on_reconnect_ref);
                unref_ref(L, state->on_error_ref);
                unref_ref(L, state->on_notice_ref);
                lua_pushnil(L);
                lua_pushstring(L, "tls_unavailable");
                return 2;
            }
#endif
            runtime->add_aux_handle(state);
            push_state_userdata(L, state, "selenite.sql.client");
            asio::post(state->binding.io(), [state]() { state->start_connect(); });
            return 1;
        }
    } // namespace sql_detail
} // namespace selenite
