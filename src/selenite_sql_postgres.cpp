#include "selenite_sql.hpp"
#include "selenite_sql_client_internal.hpp"
#include "selenite_sql_crypto.hpp"
#include "selenite_sql_internal.hpp"
#include "selenite_sql_postgres_protocol.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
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
        namespace pg = sql_postgres_protocol;

        constexpr const char* k_pg_driver = "postgres";

        SqlError pg_error(const char* code, const std::string& message)
        {
            return sql_make_error(code, message, k_pg_driver);
        }

        std::string lower_ascii(std::string value)
        {
            for (char& ch : value)
            {
                if (ch >= 'A' && ch <= 'Z')
                {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            return value;
        }

        std::string format_double(double value)
        {
            if (std::isnan(value))
            {
                return "NaN";
            }
            if (std::isinf(value))
            {
                return value < 0 ? "-Infinity" : "Infinity";
            }
            char buffer[64];
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general);
            if (result.ec == std::errc())
            {
                return std::string(buffer, result.ptr);
            }
            std::ostringstream stream;
            stream.imbue(std::locale::classic());
            stream << std::setprecision(17) << value;
            return stream.str();
        }

        std::string build_startup_message(const std::string& user, const std::string& database, const std::string& application_name)
        {
            std::string body;
            pg::append_i32(body, pg::k_protocol_version_3);
            pg::append_cstring(body, "user");
            pg::append_cstring(body, user);
            pg::append_cstring(body, "database");
            pg::append_cstring(body, database);
            pg::append_cstring(body, "application_name");
            pg::append_cstring(body, application_name);
            pg::append_cstring(body, "client_encoding");
            pg::append_cstring(body, "UTF8");
            body.push_back('\0');
            std::string out;
            out.reserve(body.size() + 4);
            pg::append_i32(out, static_cast<std::int32_t>(body.size() + 4));
            out += body;
            return out;
        }

        std::string append_typed_message(char type, std::string payload)
        {
            if (payload.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max() - 4))
            {
                return {};
            }
            std::string out;
            out.reserve(payload.size() + 5);
            out.push_back(type);
            pg::append_i32(out, static_cast<std::int32_t>(payload.size() + 4));
            out += payload;
            return out;
        }

        std::vector<std::optional<std::string>> encode_params(const std::vector<SqlParam>& params)
        {
            std::vector<std::optional<std::string>> out;
            out.reserve(params.size());
            for (const SqlParam& param : params)
            {
                switch (param.kind)
                {
                    case SqlParam::Kind::null_value:
                        out.emplace_back(std::nullopt);
                        break;
                    case SqlParam::Kind::boolean:
                        out.emplace_back(param.boolean ? "true" : "false");
                        break;
                    case SqlParam::Kind::integer:
                        out.emplace_back(std::to_string(param.integer));
                        break;
                    case SqlParam::Kind::number:
                        out.emplace_back(format_double(param.number));
                        break;
                    case SqlParam::Kind::text:
                        out.emplace_back(param.text);
                        break;
                    case SqlParam::Kind::bytes:
                    {
                        const std::string hex = sql_crypto::hex_encode_lower(
                            reinterpret_cast<const unsigned char*>(param.text.data()), param.text.size());
                        out.emplace_back("\\x" + hex);
                        break;
                    }
                }
            }
            return out;
        }

        std::string build_bind_optional(
            const std::string& portal, const std::string& statement, const std::vector<std::optional<std::string>>& params,
            const std::vector<std::int16_t>& result_formats)
        {
            std::string payload;
            pg::append_cstring(payload, portal);
            pg::append_cstring(payload, statement);
            pg::append_i16(payload, 0);
            pg::append_i16(payload, static_cast<std::int16_t>(params.size()));
            for (const auto& param : params)
            {
                if (!param.has_value())
                {
                    pg::append_i32(payload, -1);
                }
                else
                {
                    if (param->size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
                    {
                        return {};
                    }
                    pg::append_i32(payload, static_cast<std::int32_t>(param->size()));
                    payload += *param;
                }
            }
            pg::append_i16(payload, static_cast<std::int16_t>(result_formats.size()));
            for (const std::int16_t format : result_formats)
            {
                pg::append_i16(payload, format);
            }
            return append_typed_message('B', std::move(payload));
        }

        struct PgConnectConfig
        {
            std::string username;
            std::string password;
            std::string database;
            std::string application_name;
            bool has_password = false;

            ~PgConnectConfig()
            {
                sql_crypto::secure_zero(password.data(), password.size());
            }
        };

        class PgDriverSession : public SqlDriverSession
        {
        public:
            PgDriverSession(SqlClientIo& io, std::shared_ptr<PgConnectConfig> config)
                : io_(&io)
                , config_(std::move(config))
            {
            }

            ~PgDriverSession() override
            {
                scram_.clear();
                if (backend_secret_ != 0)
                {
                    backend_secret_ = 0;
                }
            }

            void start(SqlClientIo& io) override
            {
                io_ = &io;
                inbound_.clear();
                aborted_ = false;
                statement_names_.clear();
                statement_counter_ = 0;
                backend_pid_ = 0;
                backend_secret_ = 0;
                scram_active_ = false;
                io_->io_set_info("application_name", config_->application_name);
                if (io_->io_options().ssl_mode != SqlSslMode::disable && io_->io_tls_available())
                {
                    phase_ = Phase::ssl_reply;
                    io_->io_send(pg::build_ssl_request());
                    return;
                }
                send_startup();
            }

            bool on_data(const char* data, std::size_t size, std::string& error) override
            {
                if (aborted_)
                {
                    return true;
                }
                inbound_.append(data, size);
                if (phase_ == Phase::ssl_reply)
                {
                    if (inbound_.empty())
                    {
                        return true;
                    }
                    const char reply = inbound_[0];
                    inbound_.erase(0, 1);
                    if (reply == 'S')
                    {
                        if (!inbound_.empty())
                        {
                            error = "unexpected data after SSLRequest response";
                            return false;
                        }
                        phase_ = Phase::tls_upgrade;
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
                            send_startup();
                        });
                        return true;
                    }
                    if (reply == 'N')
                    {
                        if (io_->io_options().ssl_mode == SqlSslMode::require)
                        {
                            aborted_ = true;
                            io_->io_fail_connect(pg_error("tls_error", "server does not support TLS"));
                            return true;
                        }
                        send_startup();
                    }
                    else
                    {
                        error = "invalid SSLRequest response";
                        return false;
                    }
                }
                if (phase_ == Phase::tls_upgrade)
                {
                    return true;
                }
                const char* cursor = inbound_.data();
                std::size_t remaining = inbound_.size();
                while (remaining > 0)
                {
                    pg::Frame frame;
                    std::string frame_error;
                    const pg::FrameStatus status = pg::next_frame(cursor, remaining, io_->io_options().max_packet_bytes, frame, frame_error);
                    if (status == pg::FrameStatus::need_more)
                    {
                        break;
                    }
                    if (status == pg::FrameStatus::error)
                    {
                        error = frame_error.empty() ? "invalid Postgres frame" : frame_error;
                        return false;
                    }
                    if (!process_frame(frame, error))
                    {
                        return false;
                    }
                    if (aborted_)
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
                active_.multi = command.multi && !command.has_params;
                active_.row_mode_named = command.row_mode_named;
                active_.decode = command.decode;
                active_.max_rows = command.max_rows;
                active_.max_result_bytes = command.max_result_bytes;
                active_.statement = command.statement;
                active_.request = command.request;
                active_.transaction = command.transaction;
                builder_ = Builder{};
                phase_ = Phase::result;
                std::string payload;
                switch (command.kind)
                {
                    case SqlCommand::Kind::prepare:
                    {
                        if (!command.statement)
                        {
                            return false;
                        }
                        const std::string name = "selenite_sql_" + std::to_string(command.statement->serial) + "_"
                            + std::to_string(++statement_counter_);
                        statement_names_[command.statement->serial] = name;
                        payload += pg::build_parse(name, command.sql, {});
                        payload += pg::build_describe('S', name);
                        payload += pg::build_sync();
                        break;
                    }
                    case SqlCommand::Kind::execute:
                    {
                        if (!command.statement)
                        {
                            return false;
                        }
                        const auto found = statement_names_.find(command.statement->serial);
                        if (found == statement_names_.end())
                        {
                            SqlCommandOutcome outcome;
                            outcome.ok = false;
                            outcome.error = pg_error("invalid_argument", "statement is not prepared");
                            io_->io_complete_command(std::move(outcome));
                            return true;
                        }
                        const auto params = encode_params(command.params);
                        const std::string bind = build_bind_optional("", found->second, params, {});
                        if (bind.empty())
                        {
                            SqlCommandOutcome outcome;
                            outcome.ok = false;
                            outcome.error = pg_error("invalid_argument", "bound parameters exceed message size");
                            io_->io_complete_command(std::move(outcome));
                            return true;
                        }
                        payload = bind;
                        payload += pg::build_describe('P', "");
                        payload += pg::build_execute("", 0);
                        payload += pg::build_sync();
                        break;
                    }
                    case SqlCommand::Kind::query:
                    {
                        if (active_.multi)
                        {
                            payload = pg::build_query(command.sql);
                        }
                        else
                        {
                            const auto params = encode_params(command.params);
                            payload = pg::build_parse("", command.sql, {});
                            const std::string bind = build_bind_optional("", "", params, {});
                            if (bind.empty())
                            {
                                SqlCommandOutcome outcome;
                                outcome.ok = false;
                                outcome.error = pg_error("invalid_argument", "bound parameters exceed message size");
                                io_->io_complete_command(std::move(outcome));
                                return true;
                            }
                            payload += bind;
                            payload += pg::build_describe('P', "");
                            payload += pg::build_execute("", 0);
                            payload += pg::build_sync();
                        }
                        break;
                    }
                    case SqlCommand::Kind::statement_close:
                    {
                        if (!command.statement)
                        {
                            SqlCommandOutcome outcome;
                            outcome.ok = true;
                            io_->io_complete_command(std::move(outcome));
                            return true;
                        }
                        const auto found = statement_names_.find(command.statement->serial);
                        if (found == statement_names_.end())
                        {
                            SqlCommandOutcome outcome;
                            outcome.ok = true;
                            io_->io_complete_command(std::move(outcome));
                            return true;
                        }
                        payload = pg::build_close('S', found->second) + pg::build_sync();
                        break;
                    }
                    case SqlCommand::Kind::begin:
                        payload = pg::build_query("BEGIN");
                        break;
                    case SqlCommand::Kind::commit:
                        payload = pg::build_query("COMMIT");
                        break;
                    case SqlCommand::Kind::rollback:
                        payload = pg::build_query("ROLLBACK");
                        break;
                }
                if (payload.empty())
                {
                    SqlCommandOutcome outcome;
                    outcome.ok = false;
                    outcome.error = pg_error("internal", "failed to encode command");
                    io_->io_complete_command(std::move(outcome));
                    return true;
                }
                if (payload.size() > k_sql_max_query_bytes)
                {
                    SqlCommandOutcome outcome;
                    outcome.ok = false;
                    outcome.error = pg_error("invalid_argument", "command exceeds maximum message size");
                    io_->io_complete_command(std::move(outcome));
                    return true;
                }
                io_->io_send(std::move(payload));
                return true;
            }

            void on_command_cancelled(const SqlCommand&) override
            {
            }

            void on_connection_closed() override
            {
                inbound_.clear();
                statement_names_.clear();
                scram_.clear();
                scram_active_ = false;
                backend_secret_ = 0;
                active_ = ActiveCommand{};
                builder_ = Builder{};
                phase_ = Phase::startup;
            }

            std::string build_terminate() override
            {
                return pg::build_terminate();
            }

        private:
            enum class Phase
            {
                ssl_reply,
                tls_upgrade,
                startup,
                ready,
                result
            };

            struct ActiveCommand
            {
                SqlCommand::Kind kind = SqlCommand::Kind::query;
                bool multi = false;
                bool row_mode_named = true;
                bool decode = true;
                std::uint64_t max_rows = 0;
                std::uint64_t max_result_bytes = 0;
                std::shared_ptr<SqlStatement> statement;
                std::shared_ptr<SqlRequest> request;
                std::shared_ptr<SqlTransaction> transaction;
            };

            struct Builder
            {
                std::vector<SqlColumn> columns;
                std::vector<SqlResult> results;
                SqlResult current;
                std::uint64_t result_bytes = 0;
                std::uint64_t param_count = 0;
                std::uint64_t column_count = 0;
                bool has_error = false;
                SqlError error;
            };

            SqlClientIo* io_ = nullptr;
            std::shared_ptr<PgConnectConfig> config_;
            std::string inbound_;
            Phase phase_ = Phase::startup;
            bool aborted_ = false;
            bool startup_auth_ok_ = false;
            bool scram_active_ = false;
            pg::ScramSha256Client scram_;
            std::uint64_t statement_counter_ = 0;
            std::unordered_map<std::uint64_t, std::string> statement_names_;
            std::int32_t backend_pid_ = 0;
            std::int32_t backend_secret_ = 0;
            ActiveCommand active_;
            Builder builder_;

            void send_startup()
            {
                phase_ = Phase::startup;
                io_->io_send(build_startup_message(config_->username, config_->database, config_->application_name));
            }

            SqlError build_error_from_fields(const pg::ErrorFields& fields, const char* default_code) const
            {
                SqlError error;
                const bool auth_sqlstate = fields.sqlstate.rfind("28", 0) == 0;
                error.code = (default_code != nullptr) ? default_code : (auth_sqlstate ? "auth_error" : "sql_error");
                error.message = fields.message;
                error.driver = k_pg_driver;
                error.sqlstate = fields.sqlstate;
                error.severity = fields.severity_nonlocalized.empty() ? fields.severity : fields.severity_nonlocalized;
                error.detail = fields.detail;
                error.hint = fields.hint;
                error.position = fields.position;
                error.where = fields.where;
                error.schema = fields.schema;
                error.table = fields.table;
                error.column = fields.column;
                error.data_type = fields.data_type;
                error.constraint = fields.constraint;
                return error;
            }

            bool fail_startup(const std::string& code, const std::string& message)
            {
                aborted_ = true;
                io_->io_fail_connect(pg_error(code.c_str(), message));
                return true;
            }

            bool process_startup_frame(const pg::Frame& frame, std::string& error)
            {
                switch (frame.type)
                {
                    case 'R':
                    {
                        pg::AuthMessage auth;
                        if (!pg::parse_auth_message(frame.body, auth, error))
                        {
                            return false;
                        }
                        switch (auth.code)
                        {
                            case 0:
                                startup_auth_ok_ = true;
                                return true;
                            case 3:
                                io_->io_send(pg::build_password_message(config_->password));
                                return true;
                            case 5:
                            {
                                std::array<unsigned char, 4> salt{};
                                if (!pg::parse_auth_md5_salt(auth.data, salt, error))
                                {
                                    return false;
                                }
                                io_->io_send(pg::build_password_message(pg::md5_password(config_->password, config_->username, salt)));
                                return true;
                            }
                            case 10:
                            {
                                std::vector<std::string> mechanisms;
                                if (!pg::parse_auth_sasl_mechanisms(auth.data, mechanisms, error))
                                {
                                    return false;
                                }
                                const bool has_scram = std::find(mechanisms.begin(), mechanisms.end(), "SCRAM-SHA-256") != mechanisms.end();
                                if (!has_scram)
                                {
                                    return fail_startup("unsupported", "server does not offer SCRAM-SHA-256");
                                }
                                std::random_device random;
                                std::mt19937_64 generator(random());
                                std::uniform_int_distribution<unsigned int> distribution(0, 255);
                                std::vector<unsigned char> nonce_bytes(18);
                                for (unsigned char& byte : nonce_bytes)
                                {
                                    byte = static_cast<unsigned char>(distribution(generator));
                                }
                                const std::string nonce = sql_crypto::base64_encode(nonce_bytes.data(), nonce_bytes.size());
                                std::string client_first;
                                std::string scram_error;
                                if (!scram_.begin(config_->password, nonce, client_first, scram_error))
                                {
                                    return fail_startup("auth_error", scram_error.empty() ? "SCRAM start failed" : scram_error);
                                }
                                scram_active_ = true;
                                io_->io_send(pg::build_sasl_initial_response("SCRAM-SHA-256", client_first));
                                return true;
                            }
                            case 11:
                            {
                                if (!scram_active_)
                                {
                                    return fail_startup("auth_error", "unexpected SCRAM continuation");
                                }
                                std::string client_final;
                                std::string scram_error;
                                if (!scram_.handle_server_first(auth.data, client_final, scram_error))
                                {
                                    return fail_startup("auth_error", scram_error.empty() ? "SCRAM continuation failed" : scram_error);
                                }
                                io_->io_send(pg::build_sasl_response(client_final));
                                return true;
                            }
                            case 12:
                            {
                                if (!scram_active_)
                                {
                                    return fail_startup("auth_error", "unexpected SCRAM final message");
                                }
                                std::string scram_error;
                                if (!scram_.verify_server_final(auth.data, scram_error))
                                {
                                    return fail_startup("auth_error", scram_error.empty() ? "SCRAM verification failed" : scram_error);
                                }
                                scram_.clear();
                                scram_active_ = false;
                                return true;
                            }
                            default:
                                return fail_startup("unsupported", "unsupported Postgres authentication method");
                        }
                    }
                    case 'S':
                    {
                        std::string name;
                        std::string value;
                        if (!pg::parse_parameter_status(frame.body, name, value, error))
                        {
                            return false;
                        }
                        io_->io_set_parameter(name, value);
                        if (name == "server_version" || name == "server_encoding" || name == "client_encoding" || name == "application_name")
                        {
                            io_->io_set_info(name, value);
                        }
                        return true;
                    }
                    case 'K':
                    {
                        if (!pg::parse_backend_key_data(frame.body, backend_pid_, backend_secret_, error))
                        {
                            return false;
                        }
                        io_->io_set_info_unsigned("backend_pid", static_cast<unsigned long long>(backend_pid_));
                        return true;
                    }
                    case 'N':
                    {
                        pg::ErrorFields fields;
                        if (!pg::parse_notice_fields(frame.body, fields, error))
                        {
                            return false;
                        }
                        return true;
                    }
                    case 'E':
                    {
                        pg::ErrorFields fields;
                        if (!pg::parse_error_fields(frame.body, fields, error))
                        {
                            return false;
                        }
                        const char* code = (fields.sqlstate.rfind("28", 0) == 0) ? "auth_error" : nullptr;
                        SqlError pg_err = build_error_from_fields(fields, code);
                        aborted_ = true;
                        io_->io_fail_connect(pg_err);
                        return true;
                    }
                    case 'Z':
                    {
                        char status = 'I';
                        if (!pg::parse_ready_for_query(frame.body, status, error))
                        {
                            return false;
                        }
                        io_->io_set_transaction_status(status == 'T' ? "transaction" : (status == 'E' ? "failed" : "idle"));
                        phase_ = Phase::ready;
                        io_->io_finish_connect();
                        return true;
                    }
                    default:
                        error = "unexpected Postgres startup message";
                        return false;
                }
            }

            bool append_notice(const pg::Frame& frame, std::string& error)
            {
                pg::ErrorFields fields;
                if (!pg::parse_notice_fields(frame.body, fields, error))
                {
                    return false;
                }
                SqlNotice notice;
                notice.severity = fields.severity_nonlocalized.empty() ? fields.severity : fields.severity_nonlocalized;
                notice.sqlstate = fields.sqlstate;
                notice.message = fields.message;
                notice.detail = fields.detail;
                notice.hint = fields.hint;
                builder_.current.notices.push_back(std::move(notice));
                return true;
            }

            bool append_error(const pg::Frame& frame, std::string& error)
            {
                pg::ErrorFields fields;
                if (!pg::parse_error_fields(frame.body, fields, error))
                {
                    return false;
                }
                builder_.has_error = true;
                builder_.error = build_error_from_fields(fields, nullptr);
                return true;
            }

            bool start_row_description(const pg::Frame& frame, std::string& error)
            {
                std::vector<pg::Column> pg_columns;
                if (!pg::parse_row_description(frame.body, io_->io_options().max_columns, pg_columns, error))
                {
                    return false;
                }
                builder_.columns.clear();
                builder_.columns.reserve(pg_columns.size());
                for (const pg::Column& pg_column : pg_columns)
                {
                    SqlColumn column;
                    column.name = pg_column.name;
                    const char* type = pg::type_name(pg_column.type_id);
                    column.type = type != nullptr ? type : ("oid_" + std::to_string(pg_column.type_id));
                    column.type_id = pg_column.type_id;
                    column.has_type_id = true;
                    column.table_id = pg_column.table_id;
                    column.has_table_id = true;
                    column.column_id = pg_column.column_id;
                    column.has_column_id = true;
                    column.format = pg_column.format == 1 ? "binary" : "text";
                    builder_.columns.push_back(std::move(column));
                }
                builder_.current.columns = builder_.columns;
                if (active_.kind == SqlCommand::Kind::prepare)
                {
                    builder_.column_count = builder_.columns.size();
                }
                return true;
            }

            bool append_data_row(const pg::Frame& frame, std::string& error)
            {
                pg::Row pg_row;
                const std::uint64_t row_limit = active_.max_result_bytes > 0 ? active_.max_result_bytes : k_sql_default_max_result_bytes;
                if (!pg::parse_data_row(frame.body, builder_.columns.size(), static_cast<std::size_t>(row_limit), pg_row, error))
                {
                    return false;
                }
                if (active_.max_rows > 0 && builder_.current.rows.size() >= active_.max_rows)
                {
                    error = "result exceeds max_rows";
                    return false;
                }
                std::vector<SqlValue> row;
                row.reserve(pg_row.values.size());
                for (std::size_t i = 0; i < pg_row.values.size(); ++i)
                {
                    pg::DecodedValue decoded;
                    const std::int32_t type_id = i < builder_.columns.size() ? static_cast<std::int32_t>(builder_.columns[i].type_id) : 0;
                    if (!pg::decode_text_value(type_id, pg_row.values[i], active_.decode, decoded, error))
                    {
                        return false;
                    }
                    SqlValue value;
                    switch (decoded.kind)
                    {
                        case pg::DecodedValue::Kind::null_value:
                            value.kind = SqlValueKind::null_value;
                            break;
                        case pg::DecodedValue::Kind::boolean:
                            value.kind = SqlValueKind::boolean;
                            value.boolean = decoded.boolean;
                            break;
                        case pg::DecodedValue::Kind::integer:
                            value.kind = SqlValueKind::integer;
                            value.integer = decoded.integer;
                            break;
                        case pg::DecodedValue::Kind::number:
                            value.kind = SqlValueKind::number;
                            value.number = decoded.number;
                            break;
                        case pg::DecodedValue::Kind::text:
                            value.kind = SqlValueKind::text;
                            value.text = decoded.text;
                            break;
                        case pg::DecodedValue::Kind::bytes:
                            value.kind = SqlValueKind::bytes;
                            value.text = decoded.text;
                            break;
                    }
                    if (value.kind == SqlValueKind::text || value.kind == SqlValueKind::bytes)
                    {
                        builder_.result_bytes += value.text.size();
                    }
                    else
                    {
                        builder_.result_bytes += 8;
                    }
                    if (builder_.result_bytes > row_limit)
                    {
                        error = "result exceeds max_result_bytes";
                        return false;
                    }
                    row.push_back(std::move(value));
                }
                builder_.current.rows.push_back(std::move(row));
                return true;
            }

            void finish_statement_result(const std::string& tag, bool empty_query)
            {
                if (!empty_query)
                {
                    builder_.current.command = tag;
                    bool has_affected = false;
                    std::uint64_t affected = 0;
                    if (pg::parse_command_tag_affected_rows(tag, has_affected, affected))
                    {
                        const bool is_select = tag.rfind("SELECT", 0) == 0;
                        if (has_affected && !is_select)
                        {
                            builder_.current.has_affected_rows = true;
                            builder_.current.affected_rows = affected;
                        }
                    }
                }
                builder_.current.row_count = builder_.current.rows.size();
                builder_.results.push_back(std::move(builder_.current));
                builder_.current = SqlResult{};
                builder_.columns.clear();
            }

            bool process_command_frame(const pg::Frame& frame, std::string& error)
            {
                switch (frame.type)
                {
                    case 'N':
                        return append_notice(frame, error);
                    case 'S':
                    {
                        std::string name;
                        std::string value;
                        if (!pg::parse_parameter_status(frame.body, name, value, error))
                        {
                            return false;
                        }
                        io_->io_set_parameter(name, value);
                        if (name == "server_version" || name == "server_encoding" || name == "client_encoding" || name == "application_name")
                        {
                            io_->io_set_info(name, value);
                        }
                        return true;
                    }
                    case 'E':
                        return append_error(frame, error);
                    case 'T':
                        return start_row_description(frame, error);
                    case 'D':
                        return append_data_row(frame, error);
                    case 'C':
                    {
                        std::string tag;
                        if (!pg::parse_command_complete(frame.body, tag, error))
                        {
                            return false;
                        }
                        finish_statement_result(tag, false);
                        return true;
                    }
                    case 'I':
                        finish_statement_result(std::string(), true);
                        return true;
                    case 't':
                    {
                        std::vector<std::int32_t> oids;
                        if (!pg::parse_parameter_description(frame.body, oids, error))
                        {
                            return false;
                        }
                        builder_.param_count = oids.size();
                        return true;
                    }
                    case '1':
                    case '2':
                    case '3':
                    case 'A':
                    case 's':
                        return true;
                    case 'n':
                        builder_.columns.clear();
                        builder_.current.columns.clear();
                        if (active_.kind == SqlCommand::Kind::prepare)
                        {
                            builder_.column_count = 0;
                        }
                        return true;
                    case 'Z':
                    {
                        char status = 'I';
                        if (!pg::parse_ready_for_query(frame.body, status, error))
                        {
                            return false;
                        }
                        const char* status_text = status == 'T' ? "transaction" : (status == 'E' ? "failed" : "idle");
                        io_->io_set_transaction_status(status_text);
                        SqlCommandOutcome outcome;
                        if (builder_.has_error)
                        {
                            outcome.ok = false;
                            outcome.error = builder_.error;
                            if (active_.kind == SqlCommand::Kind::prepare && active_.statement)
                            {
                                statement_names_.erase(active_.statement->serial);
                            }
                        }
                        else
                        {
                            outcome.ok = true;
                            if (!builder_.current.notices.empty() && !builder_.results.empty())
                            {
                                for (const SqlNotice& notice : builder_.current.notices)
                                {
                                    builder_.results.back().notices.push_back(notice);
                                }
                                builder_.current.notices.clear();
                            }
                            if (active_.kind == SqlCommand::Kind::prepare)
                            {
                                outcome.param_count = builder_.param_count;
                                outcome.column_count = builder_.column_count;
                            }
                            else if (active_.kind == SqlCommand::Kind::statement_close)
                            {
                                if (active_.statement)
                                {
                                    statement_names_.erase(active_.statement->serial);
                                }
                            }
                            else
                            {
                                if (builder_.results.empty())
                                {
                                    builder_.current.row_count = builder_.current.rows.size();
                                    builder_.results.push_back(std::move(builder_.current));
                                }
                                if (builder_.results.size() == 1)
                                {
                                    outcome.result = std::move(builder_.results[0]);
                                    outcome.result.transaction_status = status_text;
                                }
                                else
                                {
                                    outcome.result.has_results = true;
                                    for (SqlResult& nested : builder_.results)
                                    {
                                        nested.transaction_status = status_text;
                                    }
                                    outcome.result.results = std::move(builder_.results);
                                    outcome.result.transaction_status = status_text;
                                }
                            }
                        }
                        active_ = ActiveCommand{};
                        builder_ = Builder{};
                        phase_ = Phase::ready;
                        io_->io_complete_command(std::move(outcome));
                        return true;
                    }
                    case 'G':
                    case 'H':
                    case 'W':
                    case 'd':
                    case 'c':
                        error = "Postgres COPY is not supported";
                        return false;
                    default:
                        error = "unexpected Postgres message";
                        return false;
                }
            }

            bool process_frame(const pg::Frame& frame, std::string& error)
            {
                if (phase_ == Phase::startup)
                {
                    return process_startup_frame(frame, error);
                }
                return process_command_frame(frame, error);
            }
        };

        bool read_application_name_option(lua_State* L, int options_index, std::string& value)
        {
            if (options_index <= 0)
            {
                return true;
            }
            lua_getfield(L, options_index, "application_name");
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
                    value.assign(text != nullptr ? text : "", length);
                }
            }
            lua_pop(L, 1);
            return ok;
        }
    } // namespace

    void sql_postgres_setup_metatables(lua_State*)
    {
    }

    int sql_postgres_connect(lua_State* L)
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
        if (parts.scheme != "postgres" && parts.scheme != "postgresql")
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }

        SqlConnectConfig connect_config;
        connect_config.driver = k_pg_driver;
        connect_config.options.host = parts.host;
        connect_config.options.port = parts.has_port ? parts.port : static_cast<int>(k_sql_default_port_postgres);
        connect_config.options.has_username = parts.has_username;
        connect_config.options.username = parts.username;
        connect_config.options.has_password = parts.has_password;
        connect_config.options.password = parts.password;
        connect_config.options.has_database = !parts.path.empty();
        connect_config.options.database = parts.path;

        std::string application_name = "selenite";
        bool verify_full = false;
        for (const auto& entry : parts.query)
        {
            if (entry.first == "sslmode")
            {
                SqlSslMode mode = SqlSslMode::prefer;
                if (!sql_parse_ssl_mode(entry.second, true, mode))
                {
                    lua_pushnil(L);
                    lua_pushstring(L, "invalid_argument");
                    return 2;
                }
                connect_config.options.ssl_mode = mode;
                const std::string lower = lower_ascii(entry.second);
                if (lower == "verify-full" || lower == "verify_full")
                {
                    verify_full = true;
                }
            }
            else if (entry.first == "application_name")
            {
                application_name = entry.second;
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
        if (!read_application_name_option(L, options_index, application_name))
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (verify_full)
        {
            connect_config.options.verify_tls = true;
        }
        if (!connect_config.options.has_username || connect_config.options.username.empty())
        {
            lua_pushnil(L);
            lua_pushstring(L, "invalid_argument");
            return 2;
        }
        if (!connect_config.options.has_database || connect_config.options.database.empty())
        {
            connect_config.options.database = connect_config.options.username;
            connect_config.options.has_database = true;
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

        auto driver_config = std::make_shared<PgConnectConfig>();
        driver_config->username = connect_config.options.username;
        driver_config->password = connect_config.options.password;
        driver_config->has_password = connect_config.options.has_password;
        driver_config->database = connect_config.options.database;
        driver_config->application_name = application_name;
        connect_config.factory = [driver_config](SqlClientIo& io) -> std::unique_ptr<SqlDriverSession> {
            return std::make_unique<PgDriverSession>(io, driver_config);
        };
        sql_read_client_callbacks(L, options_index, connect_config);
        return push_sql_client(L, std::move(connect_config));
    }
} // namespace selenite
