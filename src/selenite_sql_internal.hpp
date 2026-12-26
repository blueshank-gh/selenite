#pragma once

#include "selenite_sql.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace selenite
{
    namespace sql_detail
    {
        constexpr std::size_t k_sql_read_buffer = 65536;
        constexpr std::size_t k_sql_default_max_packet_bytes = 16 * 1024 * 1024;
        constexpr std::size_t k_sql_default_max_result_bytes = 64 * 1024 * 1024;
        constexpr std::size_t k_sql_default_max_rows = 100000;
        constexpr std::size_t k_sql_default_max_columns = 1024;
        constexpr std::size_t k_sql_max_pending_requests = 4096;
        constexpr std::size_t k_sql_max_query_bytes = 64 * 1024 * 1024;
        constexpr long k_sql_default_connect_timeout_ms = 30000;
        constexpr long k_sql_default_command_timeout_ms = 30000;
        constexpr long k_sql_default_reconnect_delay_ms = 250;
        constexpr long k_sql_max_reconnect_delay_ms = 30000;
        constexpr long k_sql_default_port_postgres = 5432;
        constexpr long k_sql_default_port_mysql = 3306;

        struct SqlError
        {
            std::string code;
            std::string message;
            std::string driver;
            std::string sqlstate;
            long errno_value = 0;
            bool has_errno = false;
            std::string severity;
            std::string detail;
            std::string hint;
            std::string position;
            std::string where;
            std::string schema;
            std::string table;
            std::string column;
            std::string data_type;
            std::string constraint;
        };

        enum class SqlValueKind
        {
            null_value,
            boolean,
            integer,
            number,
            text,
            bytes
        };

        struct SqlValue
        {
            SqlValueKind kind = SqlValueKind::null_value;
            bool boolean = false;
            std::int64_t integer = 0;
            double number = 0.0;
            std::string text;
        };

        struct SqlColumn
        {
            std::string name;
            std::string type;
            std::string format;
            std::string table;
            std::string schema;
            std::int64_t type_id = 0;
            std::int64_t table_id = 0;
            std::int64_t column_id = 0;
            bool has_type_id = false;
            bool has_table_id = false;
            bool has_column_id = false;
            bool unsigned_flag = false;
            bool binary_flag = false;
            bool has_unsigned = false;
            bool has_binary = false;
            std::uint32_t decimals = 0;
            bool has_decimals = false;
            std::uint64_t length = 0;
            bool has_length = false;
        };

        struct SqlNotice
        {
            std::string severity;
            std::string sqlstate;
            std::string message;
            std::string detail;
            std::string hint;
        };

        struct SqlResult
        {
            std::vector<SqlColumn> columns;
            std::vector<std::vector<SqlValue>> rows;
            std::uint64_t row_count = 0;
            bool has_affected_rows = false;
            std::uint64_t affected_rows = 0;
            bool has_last_insert_id = false;
            std::uint64_t last_insert_id = 0;
            std::string command;
            std::string transaction_status;
            std::vector<SqlNotice> notices;
            bool has_results = false;
            std::vector<SqlResult> results;
        };

        struct SqlParam
        {
            enum class Kind
            {
                null_value,
                boolean,
                integer,
                number,
                text,
                bytes
            };

            Kind kind = Kind::null_value;
            bool boolean = false;
            std::int64_t integer = 0;
            double number = 0.0;
            std::string text;
        };

        struct SqlQueryOptions
        {
            long timeout_ms = k_sql_default_command_timeout_ms;
            bool row_mode_named = true;
            bool decode = true;
            std::uint64_t max_rows = 0;
            bool has_max_rows = false;
            std::uint64_t max_result_bytes = 0;
            bool has_max_result_bytes = false;
            int on_response_ref = LUA_NOREF;
            int on_error_ref = LUA_NOREF;
        };

        enum class SqlSslMode
        {
            disable,
            prefer,
            require
        };

        struct SqlClientOptions
        {
            std::string host;
            int port = 0;
            bool has_username = false;
            std::string username;
            bool has_password = false;
            std::string password;
            bool has_database = false;
            std::string database;
            SqlSslMode ssl_mode = SqlSslMode::prefer;
            bool verify_tls = true;
            std::string server_name;
            std::string ca_pem;
            std::string cert_pem;
            std::string key_pem;
            bool multi_statements = false;
            long connect_timeout_ms = k_sql_default_connect_timeout_ms;
            long command_timeout_ms = k_sql_default_command_timeout_ms;
            bool reconnect = false;
            long reconnect_delay_ms = k_sql_default_reconnect_delay_ms;
            long max_reconnect_attempts = 0;
            long reconnect_jitter_ms = 0;
            std::size_t max_packet_bytes = k_sql_default_max_packet_bytes;
            std::size_t max_result_bytes = k_sql_default_max_result_bytes;
            std::size_t max_rows = k_sql_default_max_rows;
            std::size_t max_columns = k_sql_default_max_columns;
        };

        struct SqlUrlParts
        {
            std::string scheme;
            bool has_username = false;
            std::string username;
            bool has_password = false;
            std::string password;
            std::string host;
            bool has_port = false;
            int port = 0;
            std::string path;
            std::vector<std::pair<std::string, std::string>> query;
        };

        bool sql_parse_url(const std::string& url, SqlUrlParts& out, std::string& error);
        bool sql_parse_ssl_mode(const std::string& value, bool postgres_style, SqlSslMode& out);
        const char* sql_ssl_mode_name(SqlSslMode mode);

        bool sql_parse_options_table(lua_State* L, int options_index, long default_timeout_ms, SqlQueryOptions& out);
        bool sql_parse_lifecycle_options(
            lua_State* L, int options_index, long default_timeout_ms, long& timeout_ms, int& on_response_ref, int& on_error_ref);
        void sql_release_query_refs(lua_State* L, SqlQueryOptions& options);
        bool sql_parse_query_args(
            lua_State* L, int first_optional_index, long default_timeout_ms, std::vector<SqlParam>& params, SqlQueryOptions& options,
            bool& has_params);
        bool sql_read_common_client_options(lua_State* L, int options_index, SqlClientOptions& out);
        std::string sql_validate_tls(const SqlClientOptions& options);

        void sql_push_error(lua_State* L, const SqlError& error, std::uint64_t handle = 0);
        void sql_push_notice(lua_State* L, const SqlNotice& notice);
        void sql_push_result(lua_State* L, const SqlResult& result, bool row_mode_named);
        bool sql_escape_postgres_string(const std::string& input, bool standard_conforming_strings, std::string& out);
        void sql_escape_mysql_string(const std::string& input, bool no_backslash_escapes, std::string& out);
    } // namespace sql_detail
} // namespace selenite
