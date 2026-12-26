#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace selenite::sql_postgres_protocol
{
    constexpr std::int32_t k_ssl_request_code = 80877103;
    constexpr std::int32_t k_protocol_version_3 = 196608;

    struct Frame
    {
        char type = 0;
        std::string body;
    };

    enum class FrameStatus
    {
        need_more,
        message,
        error
    };

    FrameStatus next_frame(const char*& cursor, std::size_t& remaining, std::size_t max_message_bytes, Frame& out, std::string& error);

    void append_i16(std::string& out, std::int16_t value);
    void append_i32(std::string& out, std::int32_t value);
    void append_cstring(std::string& out, const std::string& value);

    std::string build_ssl_request();
    std::string build_startup_message(const std::string& user, const std::string& database, const std::string& application_name);

    std::string build_password_message(const std::string& password);
    std::string build_sasl_initial_response(const std::string& mechanism, const std::string& data);
    std::string build_sasl_response(const std::string& data);

    std::string build_query(const std::string& sql);
    std::string build_parse(const std::string& statement, const std::string& sql, const std::vector<std::int32_t>& param_oids);
    std::string build_bind(
        const std::string& portal, const std::string& statement, const std::vector<std::string>& params,
        const std::vector<std::int16_t>& result_formats);
    std::string build_describe(char target, const std::string& name);
    std::string build_execute(const std::string& portal, std::int32_t max_rows);
    std::string build_close(char target, const std::string& name);
    std::string build_sync();
    std::string build_terminate();

    struct AuthMessage
    {
        std::int32_t code = 0;
        std::string data;
    };

    bool parse_auth_message(const std::string& body, AuthMessage& out, std::string& error);
    bool parse_auth_md5_salt(const std::string& data, std::array<unsigned char, 4>& salt, std::string& error);
    bool parse_auth_sasl_mechanisms(const std::string& data, std::vector<std::string>& mechanisms, std::string& error);

    std::string md5_password(const std::string& password, const std::string& username, const std::array<unsigned char, 4>& salt);

    class ScramSha256Client
    {
    public:
        bool begin(const std::string& password, const std::string& nonce, std::string& client_first_message, std::string& error);
        bool handle_server_first(const std::string& server_first, std::string& client_final_message, std::string& error);
        bool verify_server_final(const std::string& server_final, std::string& error);
        void clear();

    private:
        std::string password_;
        std::string nonce_;
        std::string client_first_bare_;
        std::array<unsigned char, 32> salted_password_{};
        bool begun_ = false;
        bool server_first_done_ = false;
        std::string expected_server_signature_;
    };

    bool parse_parameter_status(const std::string& body, std::string& name, std::string& value, std::string& error);
    bool parse_backend_key_data(const std::string& body, std::int32_t& pid, std::int32_t& secret, std::string& error);
    bool parse_ready_for_query(const std::string& body, char& status, std::string& error);

    struct ErrorFields
    {
        std::string severity;
        std::string severity_nonlocalized;
        std::string sqlstate;
        std::string message;
        std::string detail;
        std::string hint;
        std::string position;
        std::string internal_position;
        std::string internal_query;
        std::string where;
        std::string schema;
        std::string table;
        std::string column;
        std::string data_type;
        std::string constraint;
        std::string file;
        std::string line;
        std::string routine;
    };

    bool parse_error_fields(const std::string& body, ErrorFields& out, std::string& error);
    bool parse_notice_fields(const std::string& body, ErrorFields& out, std::string& error);

    struct Column
    {
        std::string name;
        std::int32_t table_id = 0;
        std::int16_t column_id = 0;
        std::int32_t type_id = 0;
        std::int16_t type_size = 0;
        std::int32_t type_modifier = -1;
        std::int16_t format = 0;
    };

    bool parse_row_description(const std::string& body, std::size_t max_columns, std::vector<Column>& out, std::string& error);
    bool parse_parameter_description(const std::string& body, std::vector<std::int32_t>& out, std::string& error);

    struct Row
    {
        std::vector<std::optional<std::string>> values;
    };

    bool parse_data_row(const std::string& body, std::size_t expected_columns, std::size_t max_row_bytes, Row& out, std::string& error);
    bool parse_command_complete(const std::string& body, std::string& tag, std::string& error);

    const char* type_name(std::int32_t oid);

    struct DecodedValue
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

    bool decode_text_value(std::int32_t type_id, const std::optional<std::string>& raw, bool decode, DecodedValue& out, std::string& error);
    bool parse_command_tag_affected_rows(const std::string& tag, bool& has_affected_rows, std::uint64_t& affected_rows);
} // namespace selenite::sql_postgres_protocol
