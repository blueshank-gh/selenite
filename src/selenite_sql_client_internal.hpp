#pragma once

#include "selenite_sql_client.hpp"
#include "selenite_lua_util.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include <vector>

#if SELENITE_ENABLE_TLS
    #include <asio/ssl.hpp>
#endif

namespace selenite
{
    namespace sql_detail
    {
        constexpr int k_sql_link_connecting = 0;
        constexpr int k_sql_link_connected = 1;
        constexpr int k_sql_link_closed = 2;
        constexpr int k_sql_link_disconnected = 3;

        struct SqlAwaitCompletion
        {
            enum class Kind
            {
                none,
                success,
                error
            };

            Kind kind = Kind::none;
            bool resumed = false;
            SqlResult result;
            SqlError error;
        };

        struct SqlAwaitState
        {
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            std::mutex mutex;
            SqlAwaitCompletion completion;
            std::atomic<bool> finished{ false };
        };

        enum class SqlAuxKind
        {
            request,
            statement,
            transaction
        };

        struct SqlClientState;

        struct SqlAuxBase : AuxHandle
        {
            SqlAwaitState await;
            virtual SqlAuxKind aux_kind() const = 0;
            virtual bool success_is_true() const = 0;

            virtual bool row_mode_named() const
            {
                return true;
            }

            virtual void invalidate(const SqlError& error) = 0;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>&, EventPayload&, lua_State*) override;
        };

        struct SqlRequest : SqlAuxBase, std::enable_shared_from_this<SqlRequest>
        {
            std::weak_ptr<SqlClientState> client;
            bool row_mode_named_ = true;

            SqlAuxKind aux_kind() const override
            {
                return SqlAuxKind::request;
            }

            bool success_is_true() const override
            {
                return false;
            }

            bool row_mode_named() const override
            {
                return row_mode_named_;
            }

            void invalidate(const SqlError& error) override;
            void stop_transport() override;
        };

        struct SqlStatement : SqlAuxBase, std::enable_shared_from_this<SqlStatement>
        {
            static constexpr int preparing = 0;
            static constexpr int ready = 1;
            static constexpr int failed = 2;
            static constexpr int closed = 3;

            std::weak_ptr<SqlClientState> client;
            std::string sql;
            std::uint64_t serial = 0;
            std::atomic<int> status{ preparing };
            std::atomic<std::uint64_t> param_count{ 0 };
            std::atomic<std::uint64_t> column_count{ 0 };
            std::atomic<bool> close_queued{ false };
            std::mutex failure_mutex;
            SqlError failure;
            bool has_failure = false;

            SqlAuxKind aux_kind() const override
            {
                return SqlAuxKind::statement;
            }

            bool success_is_true() const override
            {
                return true;
            }

            void invalidate(const SqlError& error) override;
            void stop_transport() override;
            void set_failure(const SqlError& error);
            bool get_failure(SqlError& out);
        };

        struct SqlTransaction : SqlAuxBase, std::enable_shared_from_this<SqlTransaction>
        {
            static constexpr int starting = 0;
            static constexpr int active = 1;
            static constexpr int failed = 2;
            static constexpr int ending = 3;
            static constexpr int closed = 4;

            std::weak_ptr<SqlClientState> client;
            std::atomic<int> status{ starting };
            std::atomic<bool> rollback_queued{ false };
            std::mutex failure_mutex;
            SqlError failure;
            bool has_failure = false;

            SqlAuxKind aux_kind() const override
            {
                return SqlAuxKind::transaction;
            }

            bool success_is_true() const override
            {
                return true;
            }

            void invalidate(const SqlError& error) override;
            void stop_transport() override;
            void set_failure(const SqlError& error);
            bool get_failure(SqlError& out);
        };

        struct SqlClientState : AuxHandle, std::enable_shared_from_this<SqlClientState>, SqlClientIo
        {
            explicit SqlClientState(RuntimeIoBinding io_binding);
            ~SqlClientState() override;

            SqlClientOptions options;
            std::string driver_name;
            std::function<std::unique_ptr<SqlDriverSession>(SqlClientIo&)> factory;
            int on_connect_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int on_notice_ref = LUA_NOREF;

            RuntimeIoBinding binding;
            std::shared_ptr<SocketStream> stream;
            asio::steady_timer connect_timer;
            asio::steady_timer reconnect_timer;
            asio::steady_timer command_timer;
            std::atomic<std::uint64_t> connect_generation{ 0 };
            std::atomic<bool> connected{ false };
            std::atomic<bool> io_closed{ false };
            std::atomic<bool> tls_active{ false };
            std::atomic<bool> tls_upgrading{ false };
            std::atomic<int> link_status{ 0 };
            std::atomic<std::size_t> pending_count{ 0 };
            std::atomic<bool> transaction_busy{ false };
            std::atomic<int> tx_status_code{ 0 };
            std::atomic<bool> no_backslash_escapes{ false };
            std::atomic<std::uint64_t> statement_serial_counter{ 1 };
            std::atomic<bool> terminating{ false };

            bool ever_connected = false;
            bool reconnecting = false;
            bool was_reconnect = false;
            long reconnect_attempts = 0;
            bool command_in_flight = false;
            bool pumping_commands = false;
            bool was_connected_generation = false;
            std::uint64_t command_generation = 0;
            std::shared_ptr<SqlDriverSession> driver;
            std::deque<SqlCommand> commands;
            SqlCommand current_command;
            bool command_timer_armed = false;
            std::uint64_t command_timer_deadline_ns = 0;
            std::array<char, k_sql_read_buffer> read_buffer{};
            OutboundBuffer outbound;
            std::function<void(const std::shared_ptr<SqlError>&)> tls_callback;

            std::mutex info_mutex;
            std::vector<std::pair<std::string, SqlInfoValue>> info;
            std::vector<std::pair<std::string, std::string>> parameters;
            std::mutex error_mutex;
            SqlError client_error;
            SqlError disconnect_error;
            std::mutex handles_mutex;
            std::vector<std::weak_ptr<SqlStatement>> statements;
            std::vector<std::weak_ptr<SqlTransaction>> transactions;
#if SELENITE_ENABLE_TLS
            std::shared_ptr<asio::ssl::context> tls_context;
            std::shared_ptr<ClientTlsSession> tls_session;
#endif

            void start_connect();
            void after_tcp_connect(asio::ip::tcp::socket socket);
            void start_read();
            void do_write();
            void close_socket();
            void shutdown_on_io();
            void manual_disconnect();
            void start_manual_connect();
            void terminate(const SqlError& error, bool notify_disconnect, bool retryable);
            bool schedule_reconnect(const std::string& code);
            void start_reconnect();
            void post_error_event(const SqlError& error);
            void post_disconnect_event(const SqlError& error);
            void post_connect_event(bool reconnect);
            void arm_command_timer(std::uint64_t deadline_ns);
            bool submit_command(SqlCommand command, bool enforce_limit);
            void on_owner_command(SqlCommand command);
            void pump_commands();
            void complete_current_command(SqlCommandOutcome outcome);
            void fail_command_handles(SqlCommand& command, const SqlError& error, bool closed_code);
            void fail_queued_commands(const SqlError& error);
            void invalidate_all_handles(const SqlError& error);
            void register_statement(const std::shared_ptr<SqlStatement>& statement);
            void register_transaction(const std::shared_ptr<SqlTransaction>& transaction);
            void remove_statement(const std::shared_ptr<SqlStatement>& statement);
            void remove_transaction(const std::shared_ptr<SqlTransaction>& transaction);

            void io_send(std::string data) override;
            void io_start_tls(std::function<void(const std::shared_ptr<SqlError>&)> callback) override;
            void io_finish_connect() override;
            void io_fail_connect(const SqlError& error) override;
            void io_complete_command(SqlCommandOutcome outcome) override;
            void io_fail(const SqlError& error) override;
            void io_set_info(const std::string& key, const std::string& value) override;
            void io_set_info_unsigned(const std::string& key, unsigned long long value) override;
            void io_set_parameter(const std::string& key, const std::string& value) override;
            void io_set_transaction_status(const char* status) override;
            void io_set_no_backslash_escapes(bool enabled) override;
            const SqlClientOptions& io_options() const override;
            bool io_tls_available() const override;
            bool io_tls_active() const override;
            bool io_multi_statements() const override;

            void stop_transport() override;
            void release_refs(lua_State* L) override;
            bool dispatch_event(Runtime&, const std::shared_ptr<AuxHandle>&, EventPayload&, lua_State*) override;
        };

        SqlError sql_make_error(const std::string& code, const std::string& message, const std::string& driver = {});
        void sql_settle_success(const std::shared_ptr<SqlAuxBase>& handle, SqlResult result);
        void sql_settle_error(const std::shared_ptr<SqlAuxBase>& handle, const SqlError& error);
        void sql_push_aux_result(lua_State* L, const std::shared_ptr<SqlAuxBase>& handle, const SqlResult& result);
        void sql_push_aux_error(lua_State* L, const std::shared_ptr<SqlAuxBase>& handle, const SqlError& error);
        bool sql_command_is_cancelled(const SqlCommand& command);
        void sql_cancel_command_handles(SqlCommand& command, const SqlError& error);

        void sql_client_setup_metatables(lua_State* L);
        int push_sql_client(lua_State* L, SqlConnectConfig config);
        int sql_client_index(lua_State* L);
        int sql_client_gc(lua_State* L);
        int sql_request_index(lua_State* L);
        int sql_request_gc(lua_State* L);
        int sql_statement_index(lua_State* L);
        int sql_statement_gc(lua_State* L);
        int sql_transaction_index(lua_State* L);
        int sql_transaction_gc(lua_State* L);
    } // namespace sql_detail
} // namespace selenite
