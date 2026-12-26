#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace selenite::sql_mysql_protocol
{
    constexpr std::uint32_t k_client_long_password = 0x00000001u;
    constexpr std::uint32_t k_client_long_flag = 0x00000004u;
    constexpr std::uint32_t k_client_connect_with_db = 0x00000008u;
    constexpr std::uint32_t k_client_protocol_41 = 0x00000200u;
    constexpr std::uint32_t k_client_ssl = 0x00000800u;
    constexpr std::uint32_t k_client_transactions = 0x00002000u;
    constexpr std::uint32_t k_client_secure_connection = 0x00008000u;
    constexpr std::uint32_t k_client_multi_statements = 0x00010000u;
    constexpr std::uint32_t k_client_multi_results = 0x00020000u;
    constexpr std::uint32_t k_client_ps_multi_results = 0x00040000u;
    constexpr std::uint32_t k_client_plugin_auth = 0x00080000u;
    constexpr std::uint32_t k_client_plugin_auth_lenenc = 0x00200000u;

    constexpr std::uint16_t k_server_status_in_trans = 0x0001u;
    constexpr std::uint16_t k_server_more_results_exists = 0x0008u;
    constexpr std::uint16_t k_server_status_no_backslash_escapes = 0x0200u;

    constexpr std::uint16_t k_flag_unsigned = 0x0020u;
    constexpr std::uint16_t k_flag_binary = 0x0080u;
    constexpr std::uint16_t k_flag_blob = 0x0010u;

    enum class Type : std::uint8_t
    {
        decimal = 0,
        tiny = 1,
        short_type = 2,
        long_type = 3,
        float_type = 4,
        double_type = 5,
        null_type = 6,
        timestamp = 7,
        longlong = 8,
        int24 = 9,
        date = 10,
        time = 11,
        datetime = 12,
        year = 13,
        newdate = 14,
        varchar = 15,
        bit = 16,
        timestamp2 = 17,
        datetime2 = 18,
        time2 = 19,
        json = 245,
        newdecimal = 246,
        enum_type = 247,
        set_type = 248,
        tiny_blob = 249,
        medium_blob = 250,
        long_blob = 251,
        blob = 252,
        var_string = 253,
        string_type = 254,
        geometry = 255
    };

    struct Packet
    {
        std::uint8_t sequence = 0;
        std::string payload;
    };

    class PacketReader
    {
    public:
        explicit PacketReader(std::size_t max_payload_bytes);

        void set_max_payload_bytes(std::size_t max_payload_bytes);
        void reset(std::uint8_t expected_sequence = 0);
        void clear();

        enum class Status
        {
            need_more,
            packet,
            error
        };

        Status next(const char*& data, std::size_t& size, Packet& out, std::string& error);

    private:
        std::size_t max_payload_bytes_ = 0;
        std::uint8_t expected_sequence_ = 0;
        bool reassembling_ = false;
        std::string partial_;
        bool has_partial_ = false;
    };

    std::uint8_t append_packet(std::string& out, std::uint8_t sequence, const std::string& payload);

    void append_u16(std::string& out, std::uint16_t value);
    void append_u24(std::string& out, std::uint32_t value);
    void append_u32(std::string& out, std::uint32_t value);
    void append_lenenc_int(std::string& out, std::uint64_t value);
    void append_lenenc_string(std::string& out, const std::string& value);
    void append_cstring(std::string& out, const std::string& value);

    bool read_lenenc_int(const char*& data, std::size_t& size, std::uint64_t& value, std::string& error);
    bool read_lenenc_string(const char*& data, std::size_t& size, std::string& value, std::string& error);
    bool read_cstring(const char*& data, std::size_t& size, std::string& value, std::string& error);

    struct Handshake
    {
        std::string server_version;
        std::uint32_t connection_id = 0;
        std::string auth_plugin_data;
        std::uint32_t capabilities = 0;
        std::uint8_t charset = 0;
        std::uint16_t status_flags = 0;
        std::string auth_plugin_name;
    };

    bool parse_handshake(const std::string& payload, Handshake& out, std::string& error);

    std::string build_ssl_request(std::uint32_t capabilities, std::uint32_t max_packet, std::uint8_t charset);
    std::string build_handshake_response(
        std::uint32_t capabilities, std::uint32_t max_packet, std::uint8_t charset, const std::string& username, const std::string& auth_response,
        const std::string& database, const std::string& auth_plugin);

    std::string build_query(const std::string& sql);
    std::string build_stmt_prepare(const std::string& sql);
    std::string build_stmt_execute(std::uint32_t statement_id, const std::string& encoded_params);
    std::string build_stmt_close(std::uint32_t statement_id);
    std::string build_quit();

    struct ErrorPacket
    {
        std::uint16_t error_number = 0;
        std::string sqlstate;
        std::string message;
    };

    bool parse_error_packet(const std::string& payload, ErrorPacket& out, std::string& error);

    struct OkPacket
    {
        std::uint64_t affected_rows = 0;
        std::uint64_t last_insert_id = 0;
        std::uint16_t status_flags = 0;
        std::uint16_t warnings = 0;
        std::string info;
    };

    bool parse_ok_packet(const std::string& payload, OkPacket& out, std::string& error);
    bool is_eof_packet(const std::string& payload);

    struct EofPacket
    {
        std::uint16_t warnings = 0;
        std::uint16_t status_flags = 0;
    };

    bool parse_eof_packet(const std::string& payload, EofPacket& out, std::string& error);

    struct Column
    {
        std::string catalog;
        std::string schema;
        std::string table;
        std::string org_table;
        std::string name;
        std::string org_name;
        std::uint16_t charset = 0;
        std::uint32_t column_length = 0;
        std::uint8_t type_code = 0;
        std::uint16_t flags = 0;
        std::uint8_t decimals = 0;

        bool unsigned_flag() const;
        bool binary_flag() const;
        bool blob_flag() const;
    };

    bool parse_column_definition(const std::string& payload, Column& out, std::string& error);

    struct PrepareResponse
    {
        std::uint32_t statement_id = 0;
        std::uint16_t column_count = 0;
        std::uint16_t param_count = 0;
        std::uint16_t warnings = 0;
    };

    bool parse_prepare_response(const std::string& payload, PrepareResponse& out, std::string& error);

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
        bool unsigned_integer = false;
        std::uint64_t unsigned_value = 0;
    };

    bool decode_text_row(
        const std::string& payload, const std::vector<Column>& columns, bool decode, std::vector<DecodedValue>& out, std::string& error);

    bool decode_binary_row(
        const std::string& payload, const std::vector<Column>& columns, bool decode, std::vector<DecodedValue>& out, std::string& error);

    struct Param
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

    std::vector<std::string> encode_execute_params(const std::vector<Param>& params);
    std::string encode_execute_params_blob(const std::vector<Param>& params);

    struct AuthSwitch
    {
        std::string plugin;
        std::string data;
    };

    bool parse_auth_switch(const std::string& payload, AuthSwitch& out, std::string& error);

    std::string scramble_native_password(const std::string& password, const std::string& nonce);
    std::string scramble_caching_sha2(const std::string& password, const std::string& nonce);

    const char* type_name(std::uint8_t type_code);
} // namespace selenite::sql_mysql_protocol
