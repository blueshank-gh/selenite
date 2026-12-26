#include "selenite_sql.hpp"
#include "selenite_sql_client_internal.hpp"
#include "selenite_sql_crypto.hpp"
#include "selenite_sql_internal.hpp"
#include "selenite_sql_mysql_protocol.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace selenite
{
    using namespace lua_util;

    namespace
    {
        using namespace sql_detail;
        namespace my = sql_mysql_protocol;

        constexpr const char* k_mysql_driver = "mysql";

        SqlError my_error(const char* code, const std::string& message)
        {
            return sql_make_error(code, message, k_mysql_driver);
        }

        std::string upper_ascii(std::string value)
        {
            for (char& ch : value)
            {
                if (ch >= 'a' && ch <= 'z')
                {
                    ch = static_cast<char>(ch - 'a' + 'A');
                }
            }
            return value;
        }

        std::string first_sql_word(const std::string& sql)
        {
            std::size_t start = 0;
            while (start < sql.size() && (sql[start] == ' ' || sql[start] == '\t' || sql[start] == '\r' || sql[start] == '\n'))
            {
                ++start;
            }
            std::size_t end = start;
            while (end < sql.size())
            {
                const char ch = sql[end];
                if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'))
                {
                    break;
                }
                ++end;
            }
            if (end == start)
            {
                return "RESULT";
            }
            return upper_ascii(sql.substr(start, end - start));
        }

        struct MyConnectConfig
        {
            std::string username;
            std::string password;
            std::string database;
            std::uint8_t charset_id = 45;
            std::string charset_name = "utf8mb4";

            ~MyConnectConfig()
            {
                sql_crypto::secure_zero(password.data(), password.size());
            }
        };

        bool parse_charset(const std::string& value, std::uint8_t& id, std::string& name)
        {
            const std::string lower = [&]() {
                std::string out = value;
                for (char& ch : out)
                {
                    if (ch >= 'A' && ch <= 'Z')
                    {
                        ch = static_cast<char>(ch - 'A' + 'a');
                    }
                }
                return out;
            }();
            if (lower == "utf8mb4")
            {
                id = 45;
                name = "utf8mb4";
                return true;
            }
            if (lower == "utf8")
            {
                id = 33;
                name = "utf8";
                return true;
            }
            if (lower == "latin1")
            {
                id = 8;
                name = "latin1";
                return true;
            }
            if (lower == "binary")
            {
                id = 63;
                name = "binary";
                return true;
            }
            return false;
        }

        struct ServerStatement
        {
            std::uint32_t statement_id = 0;
            std::uint16_t param_count = 0;
            std::uint16_t column_count = 0;
        };

        std::vector<my::Param> convert_params(const std::vector<SqlParam>& params)
        {
            std::vector<my::Param> out;
            out.reserve(params.size());
            for (const SqlParam& source : params)
            {
                my::Param param;
                switch (source.kind)
                {
                    case SqlParam::Kind::null_value:
                        param.kind = my::Param::Kind::null_value;
                        break;
                    case SqlParam::Kind::boolean:
                        param.kind = my::Param::Kind::boolean;
                        param.boolean = source.boolean;
                        break;
                    case SqlParam::Kind::integer:
                        param.kind = my::Param::Kind::integer;
                        param.integer = source.integer;
                        break;
                    case SqlParam::Kind::number:
                        param.kind = my::Param::Kind::number;
                        param.number = source.number;
                        break;
                    case SqlParam::Kind::text:
                        param.kind = my::Param::Kind::text;
                        param.text = source.text;
                        break;
                    case SqlParam::Kind::bytes:
                        param.kind = my::Param::Kind::bytes;
                        param.text = source.text;
                        break;
                }
                out.push_back(std::move(param));
            }
            return out;
        }

        class MyDriverSession : public SqlDriverSession
        {
        public:
            MyDriverSession(SqlClientIo& io, std::shared_ptr<MyConnectConfig> config)
                : io_(&io)
                , config_(std::move(config))
            {
            }

            void start(SqlClientIo& io) override
            {
                io_ = &io;
                inbound_.clear();
                reader_.set_max_payload_bytes(io_->io_options().max_packet_bytes);
                reader_.clear();
                reader_.reset(0);
                aborted_ = false;
                phase_ = Phase::handshake;
                active_ = ActiveCommand{};
                builder_ = Builder{};
                server_statements_.clear();
                switch_count_ = 0;
                io_->io_set_info("server_version", "");
                io_->io_set_info("charset", config_->charset_name);
            }

            bool on_data(const char* data, std::size_t size, std::string& error) override
            {
                if (aborted_)
                {
                    return true;
                }
                if (phase_ == Phase::tls_upgrade)
                {
                    return true;
                }
                inbound_.append(data, size);
                const char* cursor = inbound_.data();
                std::size_t remaining = inbound_.size();
                while (remaining > 0)
                {
                    my::Packet packet;
                    std::string packet_error;
                    const my::PacketReader::Status status = reader_.next(cursor, remaining, packet, packet_error);
                    if (status == my::PacketReader::Status::need_more)
                    {
                        break;
                    }
                    if (status == my::PacketReader::Status::error)
                    {
                        error = packet_error.empty() ? "invalid MySQL packet" : packet_error;
                        return false;
                    }
                    if (!process_packet(packet, error))
                    {
                        return false;
                    }
                    if (aborted_ || phase_ == Phase::tls_upgrade)
                    {
                        remaining = 0;
                        break;
                    }
                }
                const std::size_t consumed = inbound_.size() - remaining;
                if (consumed > 0)
                {
                    inbound_.erase(0, consumed);
                }
                return true;
            }

            bool start_command(const SqlCommand& command, std::string& error) override
            {
                (void)error;
                active_ = ActiveCommand{};
                active_.kind = command.kind;
                active_.decode = command.decode;
                active_.max_rows = command.max_rows;
                active_.max_result_bytes = command.max_result_bytes;
                active_.request = command.request;
                active_.statement = command.statement;
                active_.transaction = command.transaction;
                active_.multi = command.multi;
                active_.one_off = false;
                active_.one_off_closed = false;
                active_.binary_result = false;
                active_.subphase = Subphase::none;
                active_.sql = command.sql;
                active_.params = command.params;
                builder_ = Builder{};
                phase_ = Phase::command;
                reader_.reset(1);
                std::uint8_t next_sequence = 1;
                if (command.kind == SqlCommand::Kind::statement_close)
                {
                    if (command.statement)
                    {
                        const auto found = server_statements_.find(command.statement->serial);
                        if (found != server_statements_.end())
                        {
                            const std::string payload = my::build_stmt_close(found->second.statement_id);
                            send_packet(0, payload);
                            server_statements_.erase(found);
                        }
                    }
                    SqlCommandOutcome outcome;
                    outcome.ok = true;
                    io_->io_complete_command(std::move(outcome));
                    return true;
                }
                if (command.kind == SqlCommand::Kind::prepare)
                {
                    if (!command.statement)
                    {
                        return false;
                    }
                    active_.sql = command.sql;
                    active_.subphase = Subphase::prepare;
                    active_.prepare_for_one_off = false;
                    send_packet(0, my::build_stmt_prepare(command.sql));
                    init_prepare_state();
                    return true;
                }
                if (command.kind == SqlCommand::Kind::execute)
                {
                    if (!command.statement)
                    {
                        return false;
                    }
                    active_.sql = command.statement->sql;
                    const auto found = server_statements_.find(command.statement->serial);
                    if (found == server_statements_.end())
                    {
                        SqlCommandOutcome outcome;
                        outcome.ok = false;
                        outcome.error = my_error("invalid_argument", "statement is not prepared");
                        io_->io_complete_command(std::move(outcome));
                        return true;
                    }
                    if (command.params.size() != found->second.param_count)
                    {
                        SqlCommandOutcome outcome;
                        outcome.ok = false;
                        outcome.error = my_error("invalid_argument", "parameter count mismatch");
                        io_->io_complete_command(std::move(outcome));
                        return true;
                    }
                    const std::string blob = my::encode_execute_params_blob(convert_params(command.params));
                    active_.binary_result = true;
                    active_.subphase = Subphase::one_off_execute;
                    init_result_state();
                    send_packet(0, my::build_stmt_execute(found->second.statement_id, blob));
                    return true;
                }
                if (command.kind == SqlCommand::Kind::query)
                {
                    if (command.has_params)
                    {
                        active_.one_off = true;
                        active_.subphase = Subphase::prepare;
                        active_.prepare_for_one_off = true;
                        send_packet(0, my::build_stmt_prepare(command.sql));
                        init_prepare_state();
                        return true;
                    }
                    active_.subphase = Subphase::result;
                    active_.binary_result = false;
                    init_result_state();
                    send_packet(0, my::build_query(command.sql));
                    return true;
                }
                std::string sql;
                if (command.kind == SqlCommand::Kind::begin)
                {
                    sql = "START TRANSACTION";
                }
                else if (command.kind == SqlCommand::Kind::commit)
                {
                    sql = "COMMIT";
                }
                else if (command.kind == SqlCommand::Kind::rollback)
                {
                    sql = "ROLLBACK";
                }
                active_.sql = sql;
                active_.subphase = Subphase::result;
                active_.binary_result = false;
                init_result_state();
                send_packet(0, my::build_query(sql));
                (void)next_sequence;
                return true;
            }

            void on_command_cancelled(const SqlCommand&) override
            {
            }

            void on_connection_closed() override
            {
                inbound_.clear();
                reader_.clear();
                server_statements_.clear();
                active_ = ActiveCommand{};
                builder_ = Builder{};
                phase_ = Phase::handshake;
                aborted_ = false;
            }

            std::string build_terminate() override
            {
                return my::build_quit();
            }

        private:
            enum class Phase
            {
                handshake,
                tls_upgrade,
                auth,
                ready,
                command
            };

            enum class Subphase
            {
                none,
                prepare,
                result,
                one_off_execute
            };

            enum class PrepareStep
            {
                none,
                header,
                params,
                params_eof,
                columns,
                cols_eof,
                done
            };

            enum class ResultStep
            {
                first_packet,
                columns,
                columns_eof,
                rows
            };

            struct ActiveCommand
            {
                SqlCommand::Kind kind = SqlCommand::Kind::query;
                bool decode = true;
                bool multi = false;
                bool one_off = false;
                bool one_off_closed = false;
                bool binary_result = false;
                std::uint64_t max_rows = 0;
                std::uint64_t max_result_bytes = 0;
                Subphase subphase = Subphase::none;
                bool prepare_for_one_off = false;
                std::string sql;
                std::vector<SqlParam> params;
                std::shared_ptr<SqlRequest> request;
                std::shared_ptr<SqlStatement> statement;
                std::shared_ptr<SqlTransaction> transaction;
                std::uint32_t one_off_statement_id = 0;
            };

            struct Builder
            {
                PrepareStep prepare_step = PrepareStep::none;
                std::uint32_t prepare_statement_id = 0;
                std::uint16_t prepare_param_count = 0;
                std::uint16_t prepare_column_count = 0;
                std::uint16_t prepare_remaining = 0;
                ResultStep result_step = ResultStep::first_packet;
                std::uint64_t pending_columns = 0;
                std::vector<my::Column> columns;
                std::vector<SqlColumn> sql_columns;
                SqlResult current;
                std::vector<SqlResult> results;
                std::uint64_t result_bytes = 0;
                std::uint16_t status_flags = 0;
                bool has_error = false;
                SqlError error;
            };

            SqlClientIo* io_ = nullptr;
            std::shared_ptr<MyConnectConfig> config_;
            my::PacketReader reader_{ k_sql_default_max_packet_bytes };
            std::string inbound_;
            Phase phase_ = Phase::handshake;
            bool aborted_ = false;
            std::uint32_t client_capabilities_ = 0;
            std::uint32_t server_capabilities_ = 0;
            std::string nonce_;
            std::string auth_plugin_;
            int switch_count_ = 0;
            std::unordered_map<std::uint64_t, ServerStatement> server_statements_;
            ActiveCommand active_;
            Builder builder_;

            void send_packet(std::uint8_t sequence, const std::string& payload)
            {
                std::string out;
                my::append_packet(out, sequence, payload);
                io_->io_send(std::move(out));
            }

            std::string compute_auth_response(const std::string& plugin, const std::string& nonce, bool tls_active, std::string& error)
            {
                if (plugin == "mysql_native_password")
                {
                    if (config_->password.empty())
                    {
                        return {};
                    }
                    return my::scramble_native_password(config_->password, nonce);
                }
                if (plugin == "caching_sha2_password")
                {
                    if (config_->password.empty())
                    {
                        return {};
                    }
                    return my::scramble_caching_sha2(config_->password, nonce);
                }
                if (plugin == "mysql_clear_password")
                {
                    if (!tls_active)
                    {
                        error = "auth_requires_tls";
                        return {};
                    }
                    std::string response = config_->password;
                    response.push_back('\0');
                    return response;
                }
                if (plugin == "sha256_password")
                {
                    if (!tls_active)
                    {
                        error = "auth_requires_tls";
                        return {};
                    }
                    std::string response = config_->password;
                    response.push_back('\0');
                    return response;
                }
                error = "unsupported";
                return {};
            }

            void update_status_flags(std::uint16_t flags)
            {
                builder_.status_flags = flags;
                io_->io_set_transaction_status((flags & my::k_server_status_in_trans) != 0 ? "transaction" : "idle");
                io_->io_set_no_backslash_escapes((flags & my::k_server_status_no_backslash_escapes) != 0);
            }

            std::string transaction_status_text() const
            {
                return (builder_.status_flags & my::k_server_status_in_trans) != 0 ? "transaction" : "idle";
            }

            SqlError build_server_error(const my::ErrorPacket& packet)
            {
                SqlError error;
                error.code = "sql_error";
                error.message = packet.message;
                error.driver = k_mysql_driver;
                error.sqlstate = packet.sqlstate;
                error.errno_value = packet.error_number;
                error.has_errno = true;
                return error;
            }

            SqlError build_auth_error(const my::ErrorPacket& packet)
            {
                SqlError error = build_server_error(packet);
                if (error.sqlstate.rfind("28", 0) == 0 || error.message.find("Access denied") != std::string::npos)
                {
                    error.code = "auth_error";
                }
                else
                {
                    error.code = "auth_error";
                }
                return error;
            }

            bool fail_connect(const SqlError& error)
            {
                aborted_ = true;
                io_->io_fail_connect(error);
                return true;
            }

            bool send_handshake_response(std::uint8_t sequence, bool tls_active)
            {
                std::string auth_error;
                const std::string auth_response = compute_auth_response(auth_plugin_, nonce_, tls_active, auth_error);
                if (!auth_error.empty())
                {
                    return fail_connect(my_error(
                        auth_error.c_str(),
                        auth_error == "auth_requires_tls" ? "authentication plugin requires TLS"
                                                          : "unsupported authentication plugin " + auth_plugin_));
                }
                const std::uint64_t max_packet_value = std::min<std::uint64_t>(
                    io_->io_options().max_packet_bytes, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()));
                const std::string response = my::build_handshake_response(
                    client_capabilities_, static_cast<std::uint32_t>(max_packet_value), config_->charset_id, config_->username, auth_response,
                    config_->database, auth_plugin_);
                if (response.empty())
                {
                    return fail_connect(my_error("auth_error", "invalid MySQL authentication response"));
                }
                std::string out;
                const std::uint8_t next_sequence = my::append_packet(out, sequence, response);
                reader_.reset(next_sequence);
                io_->io_send(std::move(out));
                phase_ = Phase::auth;
                return true;
            }

            bool handle_handshake(const my::Packet& packet, std::string& error)
            {
                if (!packet.payload.empty() && static_cast<unsigned char>(packet.payload[0]) == 0xFF)
                {
                    my::ErrorPacket err_packet;
                    std::string parse_error;
                    if (!my::parse_error_packet(packet.payload, err_packet, parse_error))
                    {
                        error = parse_error;
                        return false;
                    }
                    return fail_connect(build_auth_error(err_packet));
                }
                my::Handshake handshake;
                if (!my::parse_handshake(packet.payload, handshake, error))
                {
                    return false;
                }
                server_capabilities_ = handshake.capabilities;
                nonce_ = handshake.auth_plugin_data;
                auth_plugin_ = handshake.auth_plugin_name.empty() ? "mysql_native_password" : handshake.auth_plugin_name;
                const std::uint32_t required = my::k_client_protocol_41 | my::k_client_secure_connection;
                if ((server_capabilities_ & required) != required)
                {
                    return fail_connect(my_error("unsupported", "server does not support MySQL protocol 4.1"));
                }
                std::uint32_t capabilities = my::k_client_long_password | my::k_client_long_flag | my::k_client_protocol_41
                    | my::k_client_transactions | my::k_client_secure_connection | my::k_client_multi_results | my::k_client_ps_multi_results;
                if ((server_capabilities_ & my::k_client_plugin_auth) != 0)
                {
                    capabilities |= my::k_client_plugin_auth;
                    if ((server_capabilities_ & my::k_client_plugin_auth_lenenc) != 0)
                    {
                        capabilities |= my::k_client_plugin_auth_lenenc;
                    }
                }
                else
                {
                    auth_plugin_ = "mysql_native_password";
                }
                if (!config_->database.empty() && (server_capabilities_ & my::k_client_connect_with_db) != 0)
                {
                    capabilities |= my::k_client_connect_with_db;
                }
                if (io_->io_multi_statements() && (server_capabilities_ & my::k_client_multi_statements) != 0)
                {
                    capabilities |= my::k_client_multi_statements;
                }
                const bool want_tls = io_->io_options().ssl_mode != SqlSslMode::disable;
                const bool server_supports_tls = (server_capabilities_ & my::k_client_ssl) != 0;
                const bool tls_available = io_->io_tls_available();
                if (want_tls && io_->io_options().ssl_mode == SqlSslMode::require)
                {
                    if (!tls_available)
                    {
                        return fail_connect(my_error("tls_unavailable", "TLS is unavailable"));
                    }
                    if (!server_supports_tls)
                    {
                        return fail_connect(my_error("tls_error", "server does not support TLS"));
                    }
                }
                const bool use_tls = want_tls && tls_available && server_supports_tls;
                if (use_tls)
                {
                    capabilities |= my::k_client_ssl;
                }
                client_capabilities_ = capabilities;
                io_->io_set_info("server_version", handshake.server_version);
                io_->io_set_info_unsigned("connection_id", handshake.connection_id);
                io_->io_set_info("auth_plugin", auth_plugin_);
                io_->io_set_info_unsigned("capabilities", capabilities);
                if (use_tls)
                {
                    phase_ = Phase::tls_upgrade;
                    const std::uint64_t max_packet_value = std::min<std::uint64_t>(
                        io_->io_options().max_packet_bytes, static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()));
                    const std::string ssl_request = my::build_ssl_request(
                        client_capabilities_, static_cast<std::uint32_t>(max_packet_value), config_->charset_id);
                    std::string out;
                    my::append_packet(out, 1, ssl_request);
                    io_->io_send(std::move(out));
                    io_->io_start_tls([this](const std::shared_ptr<SqlError>& tls_error) {
                        if (aborted_)
                        {
                            return;
                        }
                        if (tls_error)
                        {
                            aborted_ = true;
                            io_->io_fail_connect(*tls_error);
                            return;
                        }
                        inbound_.clear();
                        send_handshake_response(2, true);
                    });
                    return true;
                }
                return send_handshake_response(1, false);
            }

            bool handle_auth_packet(const my::Packet& packet, std::string& error)
            {
                if (packet.payload.empty())
                {
                    error = "empty MySQL authentication packet";
                    return false;
                }
                const std::uint8_t header = static_cast<std::uint8_t>(packet.payload[0]);
                if (header == 0x00)
                {
                    my::OkPacket ok;
                    if (!my::parse_ok_packet(packet.payload, ok, error))
                    {
                        return false;
                    }
                    update_status_flags(ok.status_flags);
                    io_->io_set_info("auth_plugin", auth_plugin_);
                    phase_ = Phase::ready;
                    io_->io_finish_connect();
                    return true;
                }
                if (header == 0xFF)
                {
                    my::ErrorPacket err_packet;
                    if (!my::parse_error_packet(packet.payload, err_packet, error))
                    {
                        return false;
                    }
                    return fail_connect(build_auth_error(err_packet));
                }
                if (header == 0xFE && packet.payload.size() > 1)
                {
                    if (++switch_count_ > 8)
                    {
                        return fail_connect(my_error("auth_error", "too many MySQL auth switches"));
                    }
                    my::AuthSwitch switch_request;
                    if (!my::parse_auth_switch(packet.payload, switch_request, error))
                    {
                        return false;
                    }
                    auth_plugin_ = switch_request.plugin;
                    nonce_ = switch_request.data;
                    std::string auth_error;
                    const std::string response = compute_auth_response(auth_plugin_, nonce_, io_->io_tls_active(), auth_error);
                    if (!auth_error.empty())
                    {
                        return fail_connect(my_error(
                            auth_error.c_str(),
                            auth_error == "auth_requires_tls" ? "authentication plugin requires TLS"
                                                              : "unsupported authentication plugin " + auth_plugin_));
                    }
                    std::string out;
                    const std::uint8_t next_sequence = static_cast<std::uint8_t>(packet.sequence + 1);
                    my::append_packet(out, next_sequence, response);
                    reader_.reset(static_cast<std::uint8_t>(next_sequence + 1));
                    io_->io_send(std::move(out));
                    return true;
                }
                if (header == 0x01 && packet.payload.size() >= 2)
                {
                    const std::uint8_t more = static_cast<std::uint8_t>(packet.payload[1]);
                    if (auth_plugin_ == "caching_sha2_password" && more == 0x03)
                    {
                        return true;
                    }
                    if ((auth_plugin_ == "caching_sha2_password" && more == 0x04) || auth_plugin_ == "sha256_password")
                    {
                        if (!io_->io_tls_active())
                        {
                            return fail_connect(my_error("auth_requires_tls", "MySQL authentication requires TLS"));
                        }
                        std::string response = config_->password;
                        response.push_back('\0');
                        std::string out;
                        const std::uint8_t next_sequence = static_cast<std::uint8_t>(packet.sequence + 1);
                        my::append_packet(out, next_sequence, response);
                        reader_.reset(static_cast<std::uint8_t>(next_sequence + 1));
                        io_->io_send(std::move(out));
                        return true;
                    }
                    return fail_connect(my_error("auth_error", "unsupported MySQL auth continuation"));
                }
                error = "unexpected MySQL authentication packet";
                return false;
            }

            void init_prepare_state()
            {
                builder_.prepare_step = PrepareStep::header;
                builder_.prepare_statement_id = 0;
                builder_.prepare_param_count = 0;
                builder_.prepare_column_count = 0;
                builder_.prepare_remaining = 0;
            }

            void init_result_state()
            {
                builder_.result_step = ResultStep::first_packet;
                builder_.pending_columns = 0;
                builder_.columns.clear();
                builder_.sql_columns.clear();
                builder_.current = SqlResult{};
                builder_.results.clear();
                builder_.result_bytes = 0;
                builder_.has_error = false;
            }

            bool complete_error(const SqlError& error)
            {
                SqlCommandOutcome outcome;
                outcome.ok = false;
                outcome.error = error;
                io_->io_complete_command(std::move(outcome));
                return true;
            }

            void add_result_columns_from(const std::vector<my::Column>& columns, bool binary)
            {
                builder_.sql_columns.clear();
                builder_.sql_columns.reserve(columns.size());
                for (const my::Column& source : columns)
                {
                    SqlColumn column;
                    column.name = source.name;
                    const char* type = my::type_name(source.type_code);
                    column.type = type != nullptr ? type : "unknown";
                    column.type_id = source.type_code;
                    column.has_type_id = true;
                    column.format = binary ? "binary" : "text";
                    column.table = source.table;
                    column.schema = source.schema;
                    column.unsigned_flag = source.unsigned_flag();
                    column.has_unsigned = true;
                    column.binary_flag = source.binary_flag() || source.blob_flag();
                    column.has_binary = true;
                    column.decimals = source.decimals;
                    column.has_decimals = true;
                    column.length = source.column_length;
                    column.has_length = true;
                    builder_.sql_columns.push_back(std::move(column));
                }
            }

            bool push_decoded_row(const std::vector<my::DecodedValue>& decoded, std::string& error)
            {
                if (active_.max_rows > 0 && builder_.current.rows.size() >= active_.max_rows)
                {
                    error = "result exceeds max_rows";
                    return false;
                }
                std::vector<SqlValue> row;
                row.reserve(decoded.size());
                for (const my::DecodedValue& value : decoded)
                {
                    SqlValue converted;
                    switch (value.kind)
                    {
                        case my::DecodedValue::Kind::null_value:
                            converted.kind = SqlValueKind::null_value;
                            break;
                        case my::DecodedValue::Kind::boolean:
                            converted.kind = SqlValueKind::boolean;
                            converted.boolean = value.boolean;
                            break;
                        case my::DecodedValue::Kind::integer:
                            converted.kind = SqlValueKind::integer;
                            converted.integer = value.integer;
                            break;
                        case my::DecodedValue::Kind::number:
                            converted.kind = SqlValueKind::number;
                            converted.number = value.number;
                            break;
                        case my::DecodedValue::Kind::text:
                            converted.kind = SqlValueKind::text;
                            converted.text = value.text;
                            break;
                        case my::DecodedValue::Kind::bytes:
                            converted.kind = SqlValueKind::bytes;
                            converted.text = value.text;
                            break;
                    }
                    if (converted.kind == SqlValueKind::text || converted.kind == SqlValueKind::bytes)
                    {
                        builder_.result_bytes += converted.text.size();
                    }
                    else
                    {
                        builder_.result_bytes += 8;
                    }
                    const std::uint64_t limit = active_.max_result_bytes > 0 ? active_.max_result_bytes : k_sql_default_max_result_bytes;
                    if (builder_.result_bytes > limit)
                    {
                        error = "result exceeds max_result_bytes";
                        return false;
                    }
                    row.push_back(std::move(converted));
                }
                builder_.current.rows.push_back(std::move(row));
                return true;
            }

            void finalize_result_set()
            {
                builder_.current.columns = builder_.sql_columns;
                builder_.current.row_count = builder_.current.rows.size();
                builder_.current.command = first_sql_word(active_.sql);
                builder_.current.transaction_status = transaction_status_text();
                builder_.results.push_back(std::move(builder_.current));
                builder_.current = SqlResult{};
                builder_.columns.clear();
                builder_.sql_columns.clear();
            }

            bool finish_multi_result()
            {
                SqlCommandOutcome outcome;
                outcome.ok = true;
                if (builder_.results.size() == 1)
                {
                    outcome.result = std::move(builder_.results[0]);
                }
                else
                {
                    outcome.result.has_results = true;
                    outcome.result.results = std::move(builder_.results);
                    outcome.result.transaction_status = transaction_status_text();
                }
                io_->io_complete_command(std::move(outcome));
                return true;
            }

            void close_one_off_if_needed()
            {
                if (active_.one_off && !active_.one_off_closed && builder_.prepare_statement_id != 0)
                {
                    active_.one_off_closed = true;
                    send_packet(0, my::build_stmt_close(builder_.prepare_statement_id));
                }
            }

            bool handle_result_packet(const my::Packet& packet, std::string& error)
            {
                if (packet.payload.empty())
                {
                    error = "empty MySQL result packet";
                    return false;
                }
                const std::uint8_t header = static_cast<std::uint8_t>(packet.payload[0]);
                if (builder_.result_step == ResultStep::first_packet)
                {
                    if (header == 0xFF)
                    {
                        my::ErrorPacket err_packet;
                        if (!my::parse_error_packet(packet.payload, err_packet, error))
                        {
                            return false;
                        }
                        close_one_off_if_needed();
                        return complete_error(build_server_error(err_packet));
                    }
                    if (header == 0xFB)
                    {
                        const SqlError error_value = my_error("unsupported", "MySQL LOCAL INFILE is not supported");
                        io_->io_fail(error_value);
                        aborted_ = true;
                        return true;
                    }
                    if (header == 0x00 || (header == 0xFE && packet.payload.size() >= 7))
                    {
                        my::OkPacket ok;
                        if (!my::parse_ok_packet(packet.payload, ok, error))
                        {
                            return false;
                        }
                        update_status_flags(ok.status_flags);
                        SqlResult result;
                        result.command = first_sql_word(active_.sql);
                        result.has_affected_rows = true;
                        result.affected_rows = ok.affected_rows;
                        if (ok.last_insert_id > 0)
                        {
                            result.has_last_insert_id = true;
                            result.last_insert_id = ok.last_insert_id;
                        }
                        result.row_count = 0;
                        result.transaction_status = transaction_status_text();
                        builder_.results.push_back(std::move(result));
                        if ((ok.status_flags & my::k_server_more_results_exists) != 0)
                        {
                            builder_.current = SqlResult{};
                            builder_.result_step = ResultStep::first_packet;
                            return true;
                        }
                        close_one_off_if_needed();
                        return finish_multi_result();
                    }
                    const char* data = packet.payload.data();
                    std::size_t size = packet.payload.size();
                    std::uint64_t column_count = 0;
                    if (!my::read_lenenc_int(data, size, column_count, error))
                    {
                        return false;
                    }
                    if (column_count == 0)
                    {
                        error = "MySQL result set has zero columns";
                        return false;
                    }
                    if (column_count > io_->io_options().max_columns)
                    {
                        error = "result exceeds max_columns";
                        return false;
                    }
                    builder_.pending_columns = column_count;
                    builder_.columns.clear();
                    builder_.sql_columns.clear();
                    builder_.current = SqlResult{};
                    builder_.result_step = ResultStep::columns;
                    return true;
                }
                if (builder_.result_step == ResultStep::columns)
                {
                    my::Column column;
                    if (!my::parse_column_definition(packet.payload, column, error))
                    {
                        error = "MySQL column definition: " + error + " (bytes=" + std::to_string(packet.payload.size()) + ")";
                        return false;
                    }
                    builder_.columns.push_back(std::move(column));
                    --builder_.pending_columns;
                    if (builder_.pending_columns == 0)
                    {
                        builder_.result_step = ResultStep::columns_eof;
                    }
                    return true;
                }
                if (builder_.result_step == ResultStep::columns_eof)
                {
                    if (header == 0xFF)
                    {
                        my::ErrorPacket err_packet;
                        if (!my::parse_error_packet(packet.payload, err_packet, error))
                        {
                            return false;
                        }
                        close_one_off_if_needed();
                        return complete_error(build_server_error(err_packet));
                    }
                    my::EofPacket eof;
                    if (!my::parse_eof_packet(packet.payload, eof, error))
                    {
                        return false;
                    }
                    update_status_flags(eof.status_flags);
                    add_result_columns_from(builder_.columns, active_.binary_result);
                    builder_.current.columns = builder_.sql_columns;
                    builder_.result_step = ResultStep::rows;
                    return true;
                }
                if (builder_.result_step == ResultStep::rows)
                {
                    if (header == 0xFE && my::is_eof_packet(packet.payload))
                    {
                        if (packet.payload.size() == 0)
                        {
                            error = "invalid MySQL EOF packet";
                            return false;
                        }
                        my::EofPacket eof;
                        if (!my::parse_eof_packet(packet.payload, eof, error))
                        {
                            return false;
                        }
                        update_status_flags(eof.status_flags);
                        finalize_result_set();
                        if ((eof.status_flags & my::k_server_more_results_exists) != 0)
                        {
                            builder_.result_step = ResultStep::first_packet;
                            return true;
                        }
                        close_one_off_if_needed();
                        return finish_multi_result();
                    }
                    if (header == 0xFF)
                    {
                        my::ErrorPacket err_packet;
                        if (!my::parse_error_packet(packet.payload, err_packet, error))
                        {
                            return false;
                        }
                        close_one_off_if_needed();
                        return complete_error(build_server_error(err_packet));
                    }
                    std::vector<my::DecodedValue> decoded;
                    if (active_.binary_result)
                    {
                        if (!my::decode_binary_row(packet.payload, builder_.columns, active_.decode, decoded, error))
                        {
                            return false;
                        }
                    }
                    else
                    {
                        if (!my::decode_text_row(packet.payload, builder_.columns, active_.decode, decoded, error))
                        {
                            error = "MySQL text row: " + error + " (bytes=" + std::to_string(packet.payload.size())
                                + ", columns=" + std::to_string(builder_.columns.size()) + ")";
                            return false;
                        }
                    }
                    if (!push_decoded_row(decoded, error))
                    {
                        return false;
                    }
                    return true;
                }
                error = "invalid MySQL result state";
                return false;
            }

            void finish_prepare_success()
            {
                if (active_.kind == SqlCommand::Kind::prepare)
                {
                    if (active_.statement)
                    {
                        ServerStatement statement;
                        statement.statement_id = builder_.prepare_statement_id;
                        statement.param_count = builder_.prepare_param_count;
                        statement.column_count = builder_.prepare_column_count;
                        server_statements_[active_.statement->serial] = statement;
                    }
                    SqlCommandOutcome outcome;
                    outcome.ok = true;
                    outcome.param_count = builder_.prepare_param_count;
                    outcome.column_count = builder_.prepare_column_count;
                    io_->io_complete_command(std::move(outcome));
                    return;
                }
                if (active_.one_off)
                {
                    const std::size_t expected = builder_.prepare_param_count;
                    if (active_.params.size() != expected)
                    {
                        close_one_off_if_needed();
                        SqlCommandOutcome outcome;
                        outcome.ok = false;
                        outcome.error = my_error("invalid_argument", "parameter count mismatch");
                        io_->io_complete_command(std::move(outcome));
                        return;
                    }
                    active_.binary_result = true;
                    active_.subphase = Subphase::one_off_execute;
                    init_result_state();
                    reader_.reset(1);
                    const std::string blob = my::encode_execute_params_blob(convert_params(active_.params));
                    send_packet(0, my::build_stmt_execute(builder_.prepare_statement_id, blob));
                    return;
                }
            }

            bool handle_prepare_packet(const my::Packet& packet, std::string& error)
            {
                if (builder_.prepare_step == PrepareStep::header)
                {
                    if (!packet.payload.empty() && static_cast<unsigned char>(packet.payload[0]) == 0xFF)
                    {
                        my::ErrorPacket err_packet;
                        if (!my::parse_error_packet(packet.payload, err_packet, error))
                        {
                            return false;
                        }
                        return complete_error(build_server_error(err_packet));
                    }
                    my::PrepareResponse response;
                    if (!my::parse_prepare_response(packet.payload, response, error))
                    {
                        return false;
                    }
                    builder_.prepare_statement_id = response.statement_id;
                    builder_.prepare_param_count = response.param_count;
                    builder_.prepare_column_count = response.column_count;
                    builder_.prepare_remaining = response.param_count;
                    builder_.prepare_step = response.param_count > 0 ? PrepareStep::params : PrepareStep::columns;
                    if (response.param_count == 0)
                    {
                        builder_.prepare_remaining = response.column_count;
                        builder_.prepare_step = response.column_count > 0 ? PrepareStep::columns : PrepareStep::done;
                    }
                    if (builder_.prepare_step == PrepareStep::done)
                    {
                        finish_prepare_success();
                    }
                    return true;
                }
                if (builder_.prepare_step == PrepareStep::params)
                {
                    my::Column column;
                    if (!my::parse_column_definition(packet.payload, column, error))
                    {
                        return false;
                    }
                    --builder_.prepare_remaining;
                    if (builder_.prepare_remaining == 0)
                    {
                        builder_.prepare_step = PrepareStep::params_eof;
                    }
                    return true;
                }
                if (builder_.prepare_step == PrepareStep::params_eof)
                {
                    if (!packet.payload.empty() && static_cast<unsigned char>(packet.payload[0]) == 0xFF)
                    {
                        my::ErrorPacket err_packet;
                        if (!my::parse_error_packet(packet.payload, err_packet, error))
                        {
                            return false;
                        }
                        return complete_error(build_server_error(err_packet));
                    }
                    my::EofPacket eof;
                    if (!my::parse_eof_packet(packet.payload, eof, error))
                    {
                        return false;
                    }
                    update_status_flags(eof.status_flags);
                    builder_.prepare_remaining = builder_.prepare_column_count;
                    builder_.prepare_step = builder_.prepare_column_count > 0 ? PrepareStep::columns : PrepareStep::done;
                    if (builder_.prepare_step == PrepareStep::done)
                    {
                        finish_prepare_success();
                    }
                    return true;
                }
                if (builder_.prepare_step == PrepareStep::columns)
                {
                    my::Column column;
                    if (!my::parse_column_definition(packet.payload, column, error))
                    {
                        return false;
                    }
                    --builder_.prepare_remaining;
                    if (builder_.prepare_remaining == 0)
                    {
                        builder_.prepare_step = PrepareStep::cols_eof;
                    }
                    return true;
                }
                if (builder_.prepare_step == PrepareStep::cols_eof)
                {
                    if (!packet.payload.empty() && static_cast<unsigned char>(packet.payload[0]) == 0xFF)
                    {
                        my::ErrorPacket err_packet;
                        if (!my::parse_error_packet(packet.payload, err_packet, error))
                        {
                            return false;
                        }
                        return complete_error(build_server_error(err_packet));
                    }
                    my::EofPacket eof;
                    if (!my::parse_eof_packet(packet.payload, eof, error))
                    {
                        return false;
                    }
                    update_status_flags(eof.status_flags);
                    builder_.prepare_step = PrepareStep::done;
                    finish_prepare_success();
                    return true;
                }
                error = "unexpected MySQL prepare packet";
                return false;
            }

            bool process_packet(const my::Packet& packet, std::string& error)
            {
                if (phase_ == Phase::handshake)
                {
                    return handle_handshake(packet, error);
                }
                if (phase_ == Phase::auth)
                {
                    return handle_auth_packet(packet, error);
                }
                if (phase_ == Phase::command)
                {
                    if (active_.subphase == Subphase::prepare)
                    {
                        return handle_prepare_packet(packet, error);
                    }
                    return handle_result_packet(packet, error);
                }
                return true;
            }
        };

        bool read_charset_option(lua_State* L, int options_index, std::uint8_t& id, std::string& name)
        {
            if (options_index <= 0)
            {
                return true;
            }
            lua_getfield(L, options_index, "charset");
            bool ok = true;
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    ok = false;
                }
                else
                {
                    std::size_t length = 0;
                    const char* text = lua_tolstring(L, -1, &length);
                    ok = parse_charset(std::string(text != nullptr ? text : "", length), id, name);
                }
            }
            lua_pop(L, 1);
            return ok;
        }
    } // namespace

    void sql_mysql_setup_metatables(lua_State*)
    {
    }

    int sql_mysql_connect(lua_State* L)
    {
        std::size_t url_length = 0;
        const char* url_text = luaL_checklstring(L, 1, &url_length);
        std::string url(url_text != nullptr ? url_text : "", url_length);

        SqlUrlParts parts;
        std::string url_error;
        if (!sql_parse_url(url, parts, url_error))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        bool forced_tls = false;
        if (parts.scheme == "mysql" || parts.scheme == "mariadb")
        {
            forced_tls = false;
        }
        else if (parts.scheme == "mysqls" || parts.scheme == "mariadbs")
        {
            forced_tls = true;
        }
        else
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        SqlConnectConfig connect_config;
        connect_config.driver = k_mysql_driver;
        connect_config.options.host = parts.host;
        connect_config.options.port = parts.has_port ? parts.port : static_cast<int>(k_sql_default_port_mysql);
        connect_config.options.has_username = parts.has_username;
        connect_config.options.username = parts.username;
        connect_config.options.has_password = parts.has_password;
        connect_config.options.password = parts.password;
        connect_config.options.has_database = !parts.path.empty();
        connect_config.options.database = parts.path;
        if (forced_tls)
        {
            connect_config.options.ssl_mode = SqlSslMode::require;
        }
        std::uint8_t charset_id = 45;
        std::string charset_name = "utf8mb4";
        for (const auto& entry : parts.query)
        {
            if (entry.first == "ssl-mode" || entry.first == "ssl_mode")
            {
                SqlSslMode mode = SqlSslMode::prefer;
                if (!sql_parse_ssl_mode(entry.second, false, mode))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                if (forced_tls && mode != SqlSslMode::require)
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                connect_config.options.ssl_mode = mode;
            }
            else if (entry.first == "charset")
            {
                if (!parse_charset(entry.second, charset_id, charset_name))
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
        }
        int options_index = 0;
        if (!lua_isnoneornil(L, 2))
        {
            if (!lua_istable(L, 2))
            {
                lua_pushnil(L);
                lua_pushstring(L, "invalid_argument");
                return 2;
            }
            options_index = 2;
        }
        if (!sql_read_common_client_options(L, options_index, connect_config.options))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (!read_charset_option(L, options_index, charset_id, charset_name))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (forced_tls && connect_config.options.ssl_mode != SqlSslMode::require)
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (!connect_config.options.has_username || connect_config.options.username.empty())
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (connect_config.options.server_name.empty())
        {
            connect_config.options.server_name = connect_config.options.host;
        }
        const std::string tls_error = sql_validate_tls(connect_config.options);
        if (!tls_error.empty())
        {
            lua_pushnil(L);
            lua_pushstring(L, tls_error.c_str());
            return 2;
        }
        auto driver_config = std::make_shared<MyConnectConfig>();
        driver_config->username = connect_config.options.username;
        driver_config->password = connect_config.options.password;
        driver_config->database = connect_config.options.database;
        driver_config->charset_id = charset_id;
        driver_config->charset_name = charset_name;
        connect_config.factory = [driver_config](SqlClientIo& io) -> std::unique_ptr<SqlDriverSession> {
            return std::make_unique<MyDriverSession>(io, driver_config);
        };
        sql_read_client_callbacks(L, options_index, connect_config);
        return push_sql_client(L, std::move(connect_config));
    }
} // namespace selenite
