#pragma once

#include "selenite_io_pool.hpp"
#include "selenite_runtime.hpp"
#include "selenite_sql_internal.hpp"
#include "selenite_socket_stream.hpp"
#include "selenite_transport_buffer.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace selenite
{
    namespace sql_detail
    {
        struct SqlRequest;
        struct SqlStatement;
        struct SqlTransaction;

        struct SqlInfoValue
        {
            std::string text;
            bool is_unsigned = false;
            unsigned long long number = 0;
        };

        struct SqlCommand
        {
            enum class Kind
            {
                query,
                prepare,
                execute,
                statement_close,
                begin,
                commit,
                rollback
            };

            Kind kind = Kind::query;
            std::string sql;
            std::vector<SqlParam> params;
            bool has_params = false;
            bool multi = false;
            long timeout_ms = 0;
            bool row_mode_named = true;
            bool decode = true;
            std::uint64_t max_rows = 0;
            std::uint64_t max_result_bytes = 0;
            std::shared_ptr<SqlRequest> request;
            std::shared_ptr<SqlStatement> statement;
            std::shared_ptr<SqlTransaction> transaction;
        };

        struct SqlCommandOutcome
        {
            bool ok = false;
            SqlResult result;
            SqlError error;
            std::uint64_t param_count = 0;
            std::uint64_t column_count = 0;
        };

        class SqlClientIo
        {
        public:
            virtual ~SqlClientIo() = default;
            virtual void io_send(std::string data) = 0;
            virtual void io_start_tls(std::function<void(const std::shared_ptr<SqlError>&)> callback) = 0;
            virtual void io_finish_connect() = 0;
            virtual void io_fail_connect(const SqlError& error) = 0;
            virtual void io_complete_command(SqlCommandOutcome outcome) = 0;
            virtual void io_fail(const SqlError& error) = 0;
            virtual void io_set_info(const std::string& key, const std::string& value) = 0;
            virtual void io_set_info_unsigned(const std::string& key, unsigned long long value) = 0;
            virtual void io_set_parameter(const std::string& key, const std::string& value) = 0;
            virtual void io_set_transaction_status(const char* status) = 0;
            virtual void io_set_no_backslash_escapes(bool enabled) = 0;
            virtual const SqlClientOptions& io_options() const = 0;
            virtual bool io_tls_available() const = 0;
            virtual bool io_tls_active() const = 0;
            virtual bool io_multi_statements() const = 0;
        };

        class SqlDriverSession
        {
        public:
            virtual ~SqlDriverSession() = default;
            virtual void start(SqlClientIo& io) = 0;
            virtual bool on_data(const char* data, std::size_t size, std::string& error) = 0;
            virtual bool start_command(const SqlCommand& command, std::string& error) = 0;

            virtual void on_command_cancelled(const SqlCommand& command)
            {
                (void)command;
            }

            virtual void on_connection_closed() = 0;

            virtual std::string build_terminate()
            {
                return {};
            }
        };

        struct SqlConnectConfig
        {
            SqlClientOptions options;
            std::string driver;
            std::function<std::unique_ptr<SqlDriverSession>(SqlClientIo&)> factory;
            int on_connect_ref = LUA_NOREF;
            int on_disconnect_ref = LUA_NOREF;
            int on_reconnect_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
            int on_notice_ref = LUA_NOREF;
        };

        void sql_client_setup_metatables(lua_State* L);
        void sql_read_client_callbacks(lua_State* L, int options_index, SqlConnectConfig& config);
        int push_sql_client(lua_State* L, SqlConnectConfig config);
    } // namespace sql_detail
} // namespace selenite
