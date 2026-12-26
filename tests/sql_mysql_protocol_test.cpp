#include "selenite_sql_crypto.hpp"
#include "selenite_sql_mysql_protocol.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace selenite::sql_mysql_protocol;

namespace
{
    int g_failures = 0;

    void expect(bool condition, const char* message)
    {
        if (!condition)
        {
            std::fprintf(stderr, "FAIL: %s\n", message);
            ++g_failures;
        }
    }

    std::string make_packet(std::uint8_t sequence, const std::string& payload)
    {
        std::string out;
        append_packet(out, sequence, payload);
        return out;
    }

    std::string bytes(std::initializer_list<int> values)
    {
        std::string out;
        for (int value : values)
        {
            out.push_back(static_cast<char>(value));
        }
        return out;
    }

    Column make_column(std::uint8_t type, std::uint16_t flags = 0)
    {
        Column column;
        column.name = "c";
        column.type_code = type;
        column.flags = flags;
        return column;
    }

    std::string lenenc_str_helper(const std::string& value)
    {
        std::string out;
        append_lenenc_string(out, value);
        return out;
    }

    std::string eof_packet(std::uint16_t status)
    {
        std::string out(1, static_cast<char>(0xFE));
        append_u16(out, 0);
        append_u16(out, status);
        return out;
    }

    void test_lenenc()
    {
        std::string encoded;
        append_lenenc_int(encoded, 0);
        expect(encoded == std::string(1, '\0'), "lenenc 0");
        encoded.clear();
        append_lenenc_int(encoded, 250);
        expect(encoded == std::string(1, static_cast<char>(250)), "lenenc 250");
        encoded.clear();
        append_lenenc_int(encoded, 251);
        expect(
            encoded.size() == 3 && encoded[0] == static_cast<char>(0xFC) && encoded[1] == static_cast<char>(0xFB) && encoded[2] == '\0',
            "lenenc 251");
        encoded.clear();
        append_lenenc_int(encoded, 0x10000);
        expect(
            encoded.size() == 4 && encoded[0] == static_cast<char>(0xFD) && encoded[1] == '\0' && encoded[2] == '\0' && encoded[3] == '\1',
            "lenenc 0x10000");
        encoded.clear();
        append_lenenc_int(encoded, 0x1000000);
        expect(encoded.size() == 9 && encoded[0] == static_cast<char>(0xFE) && encoded[4] == '\1', "lenenc 0x1000000");

        const std::uint64_t values[] = { 0, 1, 250, 251, 65535, 65536, 0xFFFFFF, 0x1000000, 0xFFFFFFFFFFFFFFFFull };
        for (std::uint64_t value : values)
        {
            encoded.clear();
            append_lenenc_int(encoded, value);
            const char* cursor = encoded.data();
            std::size_t size = encoded.size();
            std::uint64_t parsed = 0;
            std::string error;
            expect(read_lenenc_int(cursor, size, parsed, error), "lenenc roundtrip parse");
            expect(parsed == value && size == 0, "lenenc roundtrip value");
        }
        const char* null_cursor = "\xFB";
        std::size_t null_size = 1;
        std::uint64_t parsed = 0;
        std::string error;
        expect(!read_lenenc_int(null_cursor, null_size, parsed, error), "lenenc null marker rejected");

        std::string text;
        encoded.clear();
        append_lenenc_string(encoded, "hello");
        const char* cursor = encoded.data();
        std::size_t size = encoded.size();
        expect(read_lenenc_string(cursor, size, text, error) && text == "hello" && size == 0, "lenenc string roundtrip");

        const char* ctext = "abc\0";
        std::size_t csize = 4;
        expect(read_cstring(ctext, csize, text, error) && text == "abc" && csize == 0, "cstring roundtrip");
        const char* bad = "abc";
        csize = 3;
        expect(!read_cstring(bad, csize, text, error), "cstring missing terminator rejected");
    }

    void test_packets()
    {
        std::string out;
        std::uint8_t next = append_packet(out, 0, "abc");
        expect(next == 1 && out == bytes({ 3, 0, 0, 0, 'a', 'b', 'c' }), "append_packet small");

        PacketReader reader(1024);
        const char* cursor = out.data();
        std::size_t size = out.size();
        Packet packet;
        std::string error;
        expect(reader.next(cursor, size, packet, error) == PacketReader::Status::packet, "reader basic packet");
        expect(packet.sequence == 0 && packet.payload == "abc" && size == 0, "reader basic payload");

        reader.reset(0);
        cursor = out.data();
        size = 2;
        expect(reader.next(cursor, size, packet, error) == PacketReader::Status::need_more && size == 2, "reader partial header");
        size = out.size();
        expect(reader.next(cursor, size, packet, error) == PacketReader::Status::packet && packet.payload == "abc", "reader complete after split");

        reader.reset(0);
        std::string bad_sequence = make_packet(1, "abc");
        reader.reset(0);
        cursor = bad_sequence.data();
        size = bad_sequence.size();
        expect(reader.next(cursor, size, packet, error) == PacketReader::Status::error, "reader sequence mismatch");

        std::string split = make_packet(0, "ab") + make_packet(1, "cd");
        reader.reset(0);
        cursor = split.data();
        size = split.size();
        expect(reader.next(cursor, size, packet, error) == PacketReader::Status::packet && packet.payload == "ab", "reader first of two");
        expect(
            reader.next(cursor, size, packet, error) == PacketReader::Status::packet && packet.payload == "cd" && packet.sequence == 1,
            "reader second of two");

        const std::size_t big_size = 0xFFFFFF + 5;
        std::string big(big_size, 'x');
        std::string big_wire;
        next = append_packet(big_wire, 0, big);
        expect(next == 2, "append_packet continuation next sequence");
        PacketReader big_reader(big_size);
        cursor = big_wire.data();
        size = big_wire.size();
        expect(big_reader.next(cursor, size, packet, error) == PacketReader::Status::packet, "reader continuation packet");
        expect(packet.payload.size() == big_size && packet.payload == big && size == 0, "reader continuation payload");

        std::string exact(0xFFFFFF, 'y');
        std::string exact_wire;
        next = append_packet(exact_wire, 0, exact);
        expect(next == 2 && exact_wire.size() == 0xFFFFFF + 4 + 4, "append_packet exact multiple terminator");
        PacketReader exact_reader(0xFFFFFF);
        cursor = exact_wire.data();
        size = exact_wire.size();
        expect(
            exact_reader.next(cursor, size, packet, error) == PacketReader::Status::packet && packet.payload == exact,
            "reader exact multiple payload");

        PacketReader small_reader(8);
        std::string oversize = make_packet(0, std::string(20, 'z'));
        cursor = oversize.data();
        size = oversize.size();
        expect(small_reader.next(cursor, size, packet, error) == PacketReader::Status::error, "reader oversize rejected");

        expect(build_query("SELECT 1") == std::string("\x03SELECT 1", 9), "build_query");
        expect(build_stmt_prepare("SELECT 1") == std::string("\x16SELECT 1", 9), "build_stmt_prepare");
        expect(build_stmt_close(0x01020304) == bytes({ 0x19, 0x04, 0x03, 0x02, 0x01 }), "build_stmt_close");
        expect(build_quit() == std::string(1, '\x01'), "build_quit");
        expect(build_stmt_execute(7, "AB") == bytes({ 0x17, 7, 0, 0, 0, 0, 1, 0, 0, 0, 'A', 'B' }), "build_stmt_execute");
    }

    void test_handshake_and_requests()
    {
        const std::uint32_t caps = 0x00000001u | 0x00000004u | 0x00000008u | 0x00000200u | 0x00002000u | 0x00008000u | 0x00010000u | 0x00020000u
            | 0x00040000u | 0x00080000u | 0x00200000u;
        std::string payload;
        payload.push_back(10);
        payload += "8.0.36-mock";
        payload.push_back('\0');
        append_u32(payload, 1234);
        payload += "12345678";
        payload.push_back('\0');
        append_u16(payload, static_cast<std::uint16_t>(caps & 0xFFFF));
        payload.push_back(45);
        append_u16(payload, 0);
        append_u16(payload, static_cast<std::uint16_t>(caps >> 16));
        payload.push_back(21);
        payload += std::string(10, '\0');
        payload += "abcdefghijkl";
        payload.push_back('\0');
        payload += "mysql_native_password";
        payload.push_back('\0');
        Handshake handshake;
        std::string error;
        expect(parse_handshake(payload, handshake, error), "parse_handshake modern");
        expect(handshake.server_version == "8.0.36-mock" && handshake.connection_id == 1234, "handshake version/id");
        expect(handshake.capabilities == caps && handshake.charset == 45, "handshake caps/charset");
        expect(handshake.auth_plugin_name == "mysql_native_password", "handshake plugin");
        expect(handshake.auth_plugin_data == "12345678abcdefghijkl", "handshake nonce");
        expect(handshake.auth_plugin_data.size() == 20, "handshake nonce length");

        std::string minimal;
        minimal.push_back(10);
        minimal += "old";
        minimal.push_back('\0');
        append_u32(minimal, 9);
        minimal += "12345678";
        minimal.push_back('\0');
        append_u16(minimal, 0x200);
        expect(parse_handshake(minimal, handshake, error), "parse_handshake minimal");
        expect(
            handshake.capabilities == 0x200 && handshake.auth_plugin_data == "12345678" && handshake.auth_plugin_name.empty(),
            "handshake minimal fields");
        expect(!parse_handshake(std::string(1, 9), handshake, error), "handshake wrong version rejected");
        expect(
            !parse_handshake(
                "\x0a"
                "bad",
                handshake, error),
            "handshake truncated rejected");

        expect(build_ssl_request(1, 2, 45).size() == 32, "ssl request size");
        const std::string response = build_handshake_response(caps, 0x01000000, 45, "user", std::string(20, 'x'), "db", "mysql_native_password");
        expect(!response.empty() && response.size() > 32, "handshake response built");
        const std::uint32_t no_lenenc_caps = caps & ~0x00200000u;
        expect(!build_handshake_response(no_lenenc_caps, 1, 45, "user", "abc", "", "").empty(), "handshake response without lenenc");
        expect(
            build_handshake_response(no_lenenc_caps, 1, 45, "user", std::string(300, 'x'), "", "").empty(),
            "handshake response rejects oversized non-lenenc auth");

        OkPacket ok;
        expect(parse_ok_packet(std::string("\0\x07\x09", 3) + std::string("\x01\x00\x02\x00info", 8), ok, error), "parse OK");
        expect(ok.affected_rows == 7 && ok.last_insert_id == 9 && ok.status_flags == 1 && ok.warnings == 2 && ok.info == "info", "OK fields");
        ErrorPacket err;
        expect(parse_error_packet(std::string("\xFF\xA6\x04#23000oops", 13), err, error), "parse ERR with sqlstate");
        expect(err.error_number == 1190 && err.sqlstate == "23000" && err.message == "oops", "ERR fields");
        expect(
            parse_error_packet(bytes({ 0xFF, 1, 0 }) + "plain", err, error) && err.sqlstate.empty() && err.message == "plain",
            "ERR without sqlstate");
        expect(!parse_error_packet(bytes({ 0x00 }), err, error), "ERR header mismatch");

        EofPacket eof;
        expect(is_eof_packet(eof_packet(std::uint16_t(3))) && parse_eof_packet(eof_packet(std::uint16_t(3)), eof, error), "parse EOF");
        expect(eof.status_flags == 3, "EOF status");

        Column column;
        std::string col_payload;
        append_lenenc_string(col_payload, "def");
        append_lenenc_string(col_payload, "db");
        append_lenenc_string(col_payload, "table");
        append_lenenc_string(col_payload, "org_table");
        append_lenenc_string(col_payload, "name");
        append_lenenc_string(col_payload, "org_name");
        col_payload.push_back(0x0C);
        append_u16(col_payload, 33);
        append_u32(col_payload, 100);
        col_payload.push_back(static_cast<char>(Type::longlong));
        append_u16(col_payload, k_flag_unsigned | k_flag_binary | k_flag_blob);
        col_payload.push_back(0);
        col_payload += std::string(2, '\0');
        expect(parse_column_definition(col_payload, column, error), "parse column definition");
        expect(column.name == "name" && column.org_table == "org_table" && column.type_code == 8 && column.column_length == 100, "column fields");
        expect(column.unsigned_flag() && column.binary_flag() && column.blob_flag(), "column flags");
        std::string bad_column = col_payload;
        bad_column[static_cast<std::size_t>(0)] = 4;
        expect(!parse_column_definition(col_payload.substr(0, 5), column, error), "column truncated rejected");

        PrepareResponse prep;
        std::string prep_payload = bytes({ 0 }) + std::string();
        append_u32(prep_payload, 77);
        append_u16(prep_payload, 3);
        append_u16(prep_payload, 2);
        prep_payload.push_back(0);
        append_u16(prep_payload, 4);
        expect(parse_prepare_response(prep_payload, prep, error), "parse prepare response");
        expect(prep.statement_id == 77 && prep.column_count == 3 && prep.param_count == 2 && prep.warnings == 4, "prepare fields");

        AuthSwitch auth_switch;
        std::string switch_payload = bytes({ 0xFE });
        switch_payload += "mysql_native_password";
        switch_payload.push_back('\0');
        switch_payload += "abcdefghijklmnopqrst";
        switch_payload.push_back('\0');
        expect(parse_auth_switch(switch_payload, auth_switch, error), "parse auth switch");
        expect(auth_switch.plugin == "mysql_native_password" && auth_switch.data == "abcdefghijklmnopqrst", "auth switch fields");

        const std::string nonce = "12345678901234567890";
        const auto sha1_pass = selenite::sql_crypto::sha1(reinterpret_cast<const unsigned char*>("pass"), 4);
        const auto sha1_stage2 = selenite::sql_crypto::sha1(sha1_pass.data(), sha1_pass.size());
        std::string native_input = nonce;
        native_input.append(reinterpret_cast<const char*>(sha1_stage2.data()), sha1_stage2.size());
        const auto sha1_stage3 = selenite::sql_crypto::sha1(reinterpret_cast<const unsigned char*>(native_input.data()), native_input.size());
        std::string expected_native(20, '\0');
        for (std::size_t i = 0; i < 20; ++i)
        {
            expected_native[i] = static_cast<char>(sha1_pass[i] ^ sha1_stage3[i]);
        }
        const std::string native = scramble_native_password("pass", nonce);
        expect(native == expected_native, "native password scramble");

        const auto sha256_pass = selenite::sql_crypto::sha256(reinterpret_cast<const unsigned char*>("pass"), 4);
        const auto sha256_stage2 = selenite::sql_crypto::sha256(sha256_pass.data(), sha256_pass.size());
        std::string caching_input(reinterpret_cast<const char*>(sha256_stage2.data()), sha256_stage2.size());
        caching_input += nonce;
        const auto sha256_stage3 = selenite::sql_crypto::sha256(reinterpret_cast<const unsigned char*>(caching_input.data()), caching_input.size());
        std::string expected_caching(32, '\0');
        for (std::size_t i = 0; i < 32; ++i)
        {
            expected_caching[i] = static_cast<char>(sha256_pass[i] ^ sha256_stage3[i]);
        }
        expect(scramble_caching_sha2("pass", nonce) == expected_caching, "caching_sha2 password scramble");

        expect(std::strcmp(type_name(static_cast<std::uint8_t>(Type::longlong)), "longlong") == 0, "type name longlong");
        expect(std::strcmp(type_name(static_cast<std::uint8_t>(Type::geometry)), "geometry") == 0, "type name geometry");
        expect(std::strcmp(type_name(200), "unknown") == 0, "type name unknown");
    }

    std::string text_row_payload(const std::vector<std::string>& values, const std::vector<bool>& nulls)
    {
        std::string payload;
        for (std::size_t i = 0; i < values.size(); ++i)
        {
            if (nulls[i])
            {
                payload.push_back(static_cast<char>(0xFB));
            }
            else
            {
                append_lenenc_string(payload, values[i]);
            }
        }
        return payload;
    }

    void test_rows()
    {
        std::vector<Column> text_columns = {
            make_column(static_cast<std::uint8_t>(Type::long_type)),
            make_column(static_cast<std::uint8_t>(Type::longlong), k_flag_unsigned),
            make_column(static_cast<std::uint8_t>(Type::double_type)),
            make_column(static_cast<std::uint8_t>(Type::newdecimal)),
            make_column(static_cast<std::uint8_t>(Type::blob), k_flag_binary | k_flag_blob),
            make_column(static_cast<std::uint8_t>(Type::bit)),
            make_column(static_cast<std::uint8_t>(Type::date)),
            make_column(static_cast<std::uint8_t>(Type::varchar)),
        };
        std::string row = text_row_payload(
            { "-42", "18446744073709551615", "1.5", "12.340", std::string("\0\1", 2), std::string("\xFF", 1), "2024-01-02", "hi" },
            { false, false, false, false, false, false, false, false });
        std::vector<DecodedValue> decoded;
        std::string error;
        expect(decode_text_row(row, text_columns, true, decoded, error), "decode text row");
        expect(decoded.size() == 8 && decoded[0].kind == DecodedValue::Kind::integer && decoded[0].integer == -42, "text int");
        expect(decoded[1].kind == DecodedValue::Kind::text && decoded[1].text == "18446744073709551615", "text big unsigned string");
        expect(decoded[2].kind == DecodedValue::Kind::number && decoded[2].number == 1.5, "text double");
        expect(decoded[3].kind == DecodedValue::Kind::text && decoded[3].text == "12.340", "text decimal");
        expect(decoded[4].kind == DecodedValue::Kind::bytes && decoded[4].text == std::string("\0\1", 2), "text blob bytes");
        expect(decoded[5].kind == DecodedValue::Kind::bytes && decoded[5].text == std::string("\xFF", 1), "text bit bytes");
        expect(decoded[6].text == "2024-01-02" && decoded[7].text == "hi", "text temporal/string");

        std::string null_row = bytes({ 0xFB }) + lenenc_str_helper("x");
        decoded.clear();
        expect(
            decode_text_row(
                null_row, { make_column(static_cast<std::uint8_t>(Type::varchar)), make_column(static_cast<std::uint8_t>(Type::varchar)) }, true,
                decoded, error),
            "decode text null");
        expect(decoded[0].kind == DecodedValue::Kind::null_value && decoded[1].text == "x", "text null value");
        decoded.clear();
        expect(decode_text_row(row, text_columns, false, decoded, error), "decode text raw");
        expect(decoded[0].kind == DecodedValue::Kind::text && decoded[0].text == "-42", "text raw value");
        std::string truncated = lenenc_str_helper("x").substr(0, 1);
        decoded.clear();
        expect(
            !decode_text_row(truncated, { make_column(static_cast<std::uint8_t>(Type::varchar)) }, true, decoded, error), "text truncated rejected");
        expect(!decode_text_row(row + "x", text_columns, true, decoded, error), "text trailing rejected");

        std::vector<Column> binary_columns = {
            make_column(static_cast<std::uint8_t>(Type::tiny)),
            make_column(static_cast<std::uint8_t>(Type::longlong), k_flag_unsigned),
            make_column(static_cast<std::uint8_t>(Type::double_type)),
            make_column(static_cast<std::uint8_t>(Type::newdecimal)),
            make_column(static_cast<std::uint8_t>(Type::date)),
            make_column(static_cast<std::uint8_t>(Type::datetime)),
            make_column(static_cast<std::uint8_t>(Type::time)),
            make_column(static_cast<std::uint8_t>(Type::var_string)),
            make_column(static_cast<std::uint8_t>(Type::blob), k_flag_binary | k_flag_blob),
            make_column(static_cast<std::uint8_t>(Type::tiny)),
        };
        std::string binary_row;
        binary_row.push_back('\0');
        binary_row += bytes({ 0, 8 });
        binary_row.push_back(static_cast<char>(0xFB));
        binary_row += std::string(8, static_cast<char>(0xFF));
        binary_row += bytes({ 0, 0, 0, 0, 0, 0, 0xF8, 0x3F });
        append_lenenc_string(binary_row, "12.34");
        binary_row += bytes({ 4 });
        binary_row += bytes({ 0xE8, 0x07, 1, 2 });
        binary_row += bytes({ 7 });
        binary_row += bytes({ 0xE8, 0x07, 3, 15, 12, 30, 45 });
        binary_row += bytes({ 8, 1, 0, 0, 0, 0, 2, 3, 4 });
        append_lenenc_string(binary_row, "hi");
        append_lenenc_string(binary_row, std::string("\0\1", 2));
        decoded.clear();
        expect(decode_binary_row(binary_row, binary_columns, true, decoded, error), "decode binary row");
        expect(decoded.size() == 10, "binary decoded count");
        expect(decoded[0].kind == DecodedValue::Kind::integer && decoded[0].integer == -5, "binary tiny signed");
        expect(decoded[1].kind == DecodedValue::Kind::text && decoded[1].text == "18446744073709551615", "binary big unsigned");
        expect(decoded[2].kind == DecodedValue::Kind::number && decoded[2].number == 1.5, "binary double");
        expect(decoded[3].text == "12.34", "binary decimal");
        expect(decoded[4].text == "2024-01-02", "binary date");
        expect(decoded[5].text == "2024-03-15 12:30:45", "binary datetime");
        expect(decoded[6].text == "-02:03:04", "binary negative time");
        expect(decoded[7].text == "hi", "binary string");
        expect(decoded[8].kind == DecodedValue::Kind::bytes && decoded[8].text == std::string("\0\1", 2), "binary blob");
        expect(decoded[9].kind == DecodedValue::Kind::null_value, "binary null bitmap");
        decoded.clear();
        expect(decode_binary_row(binary_row, binary_columns, false, decoded, error), "decode binary raw");
        expect(decoded[0].kind == DecodedValue::Kind::bytes && decoded[0].text.size() == 1, "binary raw tiny");
        decoded.clear();
        expect(!decode_binary_row(binary_row + "x", binary_columns, true, decoded, error), "binary trailing rejected");

        std::vector<Param> params(6);
        params[0].kind = Param::Kind::null_value;
        params[1].kind = Param::Kind::boolean;
        params[1].boolean = true;
        params[2].kind = Param::Kind::integer;
        params[2].integer = -1;
        params[3].kind = Param::Kind::number;
        params[3].number = 1.5;
        params[4].kind = Param::Kind::text;
        params[4].text = "hi";
        params[5].kind = Param::Kind::bytes;
        params[5].text = std::string("\0", 1);
        const std::vector<std::string> chunks = encode_execute_params(params);
        const std::string blob = encode_execute_params_blob(params);
        expect(chunks.size() == 7 && blob.size() > chunks[0].size() + 1, "execute param chunks");
        std::string rebuilt = chunks[0];
        rebuilt.push_back('\1');
        for (std::size_t i = 1; i < chunks.size(); ++i)
        {
            rebuilt += chunks[i];
        }
        expect(rebuilt == blob, "execute param blob matches chunks");
        expect(static_cast<unsigned char>(chunks[0][0]) == 0x01, "null bitmap bit");
        expect(encode_execute_params_blob({}).empty(), "empty execute params blob");
    }
} // namespace

int main()
{
    test_lenenc();
    test_packets();
    test_handshake_and_requests();
    test_rows();
    if (g_failures != 0)
    {
        std::fprintf(stderr, "%d MySQL protocol test failures\n", g_failures);
        return 1;
    }
    std::puts("sql_mysql_protocol_test passed");
    return 0;
}
