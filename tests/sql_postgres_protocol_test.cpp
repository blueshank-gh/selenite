#include "selenite_sql_crypto.hpp"
#include "selenite_sql_postgres_protocol.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace selenite::sql_postgres_protocol;

namespace
{
    int g_failures = 0;

    std::string to_hex(const std::string& data)
    {
        return selenite::sql_crypto::hex_encode_lower(reinterpret_cast<const unsigned char*>(data.data()), data.size());
    }

    void fail(const std::string& label, const std::string& detail)
    {
        std::fprintf(stderr, "FAIL: %s: %s\n", label.c_str(), detail.c_str());
        ++g_failures;
    }

    void expect_true(bool condition, const std::string& label)
    {
        if (!condition)
        {
            fail(label, "condition is false");
        }
    }

    void expect_false(bool condition, const std::string& label)
    {
        if (condition)
        {
            fail(label, "condition is true");
        }
    }

    void expect_eq(const std::string& label, const std::string& actual, const std::string& expected)
    {
        if (actual != expected)
        {
            fail(label, "got [" + actual + "] expected [" + expected + "]");
        }
    }

    void expect_bytes(const std::string& label, const std::string& actual, const std::string& expected)
    {
        if (actual != expected)
        {
            fail(label, "got hex " + to_hex(actual) + " expected hex " + to_hex(expected));
        }
    }

    void expect_error(const std::string& label, bool ok, const std::string& error)
    {
        if (ok)
        {
            fail(label, "expected failure but call succeeded");
        }
        else if (error.empty())
        {
            fail(label, "expected a non-empty error message");
        }
    }

    bool contains(const std::string& text, const std::string& part)
    {
        return text.find(part) != std::string::npos;
    }

    std::string raw(std::initializer_list<int> values)
    {
        std::string out;
        for (const int value : values)
        {
            out.push_back(static_cast<char>(value));
        }
        return out;
    }

    std::string cstr_bytes(const std::string& text)
    {
        std::string out = text;
        out.push_back('\0');
        return out;
    }

    std::string make_frame(char type, const std::string& body)
    {
        std::string out;
        out.push_back(type);
        append_i32(out, static_cast<std::int32_t>(body.size() + 4));
        out += body;
        return out;
    }

    std::string opt_string(const std::optional<std::string>& value)
    {
        return value.has_value() ? *value : std::string("<null>");
    }

    const std::optional<std::string> k_null_value = std::nullopt;

    struct FrameCase
    {
        FrameStatus status = FrameStatus::need_more;
        Frame frame;
        std::string error;
        std::size_t consumed = 0;
        std::size_t remaining_after = 0;
    };

    FrameCase run_next_frame(const std::string& buffer, std::size_t available, std::size_t max_message_bytes)
    {
        FrameCase result;
        const char* cursor = buffer.data();
        std::size_t remaining = available;
        result.status = next_frame(cursor, remaining, max_message_bytes, result.frame, result.error);
        result.consumed = static_cast<std::size_t>(cursor - buffer.data());
        result.remaining_after = remaining;
        return result;
    }

    void test_append_encoders()
    {
        struct I16Case
        {
            std::int16_t value;
            std::string bytes;
        };

        const I16Case i16_cases[] = {
            { 0, raw({ 0x00, 0x00 }) },  { 1, raw({ 0x00, 0x01 }) },      { 258, raw({ 0x01, 0x02 }) },
            { -1, raw({ 0xff, 0xff }) }, { -32768, raw({ 0x80, 0x00 }) }, { 32767, raw({ 0x7f, 0xff }) },
        };
        for (const I16Case& item : i16_cases)
        {
            std::string out;
            append_i16(out, item.value);
            expect_bytes("append_i16 " + std::to_string(item.value), out, item.bytes);
        }

        struct I32Case
        {
            std::int32_t value;
            std::string bytes;
        };

        const I32Case i32_cases[] = {
            { 0, raw({ 0x00, 0x00, 0x00, 0x00 }) },
            { 1, raw({ 0x00, 0x00, 0x00, 0x01 }) },
            { 0x01020304, raw({ 0x01, 0x02, 0x03, 0x04 }) },
            { -1, raw({ 0xff, 0xff, 0xff, 0xff }) },
            { std::numeric_limits<std::int32_t>::min(), raw({ 0x80, 0x00, 0x00, 0x00 }) },
            { std::numeric_limits<std::int32_t>::max(), raw({ 0x7f, 0xff, 0xff, 0xff }) },
            { k_protocol_version_3, raw({ 0x00, 0x03, 0x00, 0x00 }) },
            { k_ssl_request_code, raw({ 0x04, 0xd2, 0x16, 0x2f }) },
        };
        for (const I32Case& item : i32_cases)
        {
            std::string out;
            append_i32(out, item.value);
            expect_bytes("append_i32 " + std::to_string(item.value), out, item.bytes);
        }

        std::string out = "x";
        append_cstring(out, "abc");
        expect_bytes("append_cstring abc", out, raw({ 'x', 'a', 'b', 'c', 0 }));
        std::string empty = "y";
        append_cstring(empty, "");
        expect_bytes("append_cstring empty", empty, raw({ 'y', 0 }));
    }

    void test_next_frame()
    {
        const std::string frame1 = make_frame('T', "hello");
        expect_true(frame1.size() == 10, "frame1 encoded size");

        Frame sentinel;
        sentinel.type = '?';
        sentinel.body = "sentinel";
        {
            const char* cursor = frame1.data();
            std::size_t remaining = 0;
            std::string error;
            Frame out = sentinel;
            const FrameStatus status = next_frame(cursor, remaining, 1024, out, error);
            expect_true(status == FrameStatus::need_more, "framing empty need_more");
            expect_true(cursor == frame1.data() && remaining == 0, "framing empty cursor unchanged");
            expect_eq("framing empty out untouched type", std::string(1, out.type), "?");
            expect_eq("framing empty out untouched body", out.body, "sentinel");
            expect_true(error.empty(), "framing empty no error");
        }
        for (const std::size_t cut : { std::size_t{ 1 }, std::size_t{ 2 }, std::size_t{ 3 }, std::size_t{ 4 }, std::size_t{ 5 }, std::size_t{ 9 } })
        {
            const char* cursor = frame1.data();
            std::size_t remaining = cut;
            std::string error;
            Frame out = sentinel;
            const FrameStatus status = next_frame(cursor, remaining, 1024, out, error);
            expect_true(status == FrameStatus::need_more, "framing partial " + std::to_string(cut) + " need_more");
            expect_true(cursor == frame1.data() && remaining == cut, "framing partial " + std::to_string(cut) + " cursor unchanged");
            expect_eq("framing partial type untouched", std::string(1, out.type), "?");
            expect_eq("framing partial body untouched", out.body, "sentinel");
            expect_true(error.empty(), "framing partial no error");
        }
        {
            const FrameCase parsed = run_next_frame(frame1, frame1.size(), 1024);
            expect_true(parsed.status == FrameStatus::message, "framing complete status message");
            expect_eq("framing complete type", std::string(1, parsed.frame.type), "T");
            expect_eq("framing complete body", parsed.frame.body, "hello");
            expect_true(parsed.consumed == frame1.size(), "framing complete consumed all");
            expect_true(parsed.remaining_after == 0, "framing complete remaining zero");
            expect_true(parsed.error.empty(), "framing complete no error");
        }
        {
            const std::string empty_body = make_frame('1', "");
            expect_bytes("empty body frame bytes", empty_body, raw({ '1', 0, 0, 0, 4 }));
            const FrameCase parsed = run_next_frame(empty_body, empty_body.size(), 4);
            expect_true(parsed.status == FrameStatus::message, "framing empty body max length 4 accepted");
            expect_eq("framing empty body type", std::string(1, parsed.frame.type), "1");
            expect_eq("framing empty body content", parsed.frame.body, "");
            expect_true(parsed.consumed == 5 && parsed.remaining_after == 0, "framing empty body consumed 5");
        }
        {
            const std::string frame2 = make_frame('D', "abc");
            const std::string combined = frame1 + frame2;
            const char* cursor = combined.data();
            std::size_t remaining = combined.size();
            std::string error;
            Frame out;
            expect_true(next_frame(cursor, remaining, 1024, out, error) == FrameStatus::message, "framing stream first message");
            expect_eq("framing stream first type", std::string(1, out.type), "T");
            expect_eq("framing stream first body", out.body, "hello");
            expect_true(remaining == frame2.size(), "framing stream remaining after first");
            expect_true(next_frame(cursor, remaining, 1024, out, error) == FrameStatus::message, "framing stream second message");
            expect_eq("framing stream second type", std::string(1, out.type), "D");
            expect_eq("framing stream second body", out.body, "abc");
            expect_true(remaining == 0, "framing stream remaining after second");
            expect_true(next_frame(cursor, remaining, 1024, out, error) == FrameStatus::need_more, "framing stream end need_more");
        }
        for (const std::string& bad_header :
             { raw({ 'E', 0, 0, 0, 3 }), raw({ 'E', 0, 0, 0, 0 }), raw({ 'E', 0xff, 0xff, 0xff, 0xff }), raw({ 'E', 0x80, 0x00, 0x00, 0x00 }) })
        {
            const FrameCase parsed = run_next_frame(bad_header, bad_header.size(), 1024);
            expect_true(parsed.status == FrameStatus::error, "framing invalid length error hex " + to_hex(bad_header));
            expect_true(parsed.consumed == 0 && parsed.remaining_after == bad_header.size(), "framing invalid length cursor unchanged");
            expect_true(!parsed.error.empty(), "framing invalid length has error");
        }
        {
            const FrameCase accepted = run_next_frame(frame1, frame1.size(), frame1.size() - 1);
            expect_true(accepted.status == FrameStatus::message, "framing max_message_bytes equal to length field accepted");
        }
        {
            const FrameCase rejected = run_next_frame(frame1, frame1.size(), frame1.size() - 2);
            expect_true(rejected.status == FrameStatus::error, "framing max_message_bytes below length field rejected");
            expect_true(rejected.consumed == 0, "framing oversize cursor unchanged");
            expect_true(!rejected.error.empty(), "framing oversize has error");
        }
        {
            const std::string header_only = raw({ 'T', 0, 0, 0, 20 });
            const FrameCase oversize_incomplete = run_next_frame(header_only, header_only.size(), 10);
            expect_true(oversize_incomplete.status == FrameStatus::error, "framing oversize header rejected before need_more");
            expect_true(oversize_incomplete.consumed == 0, "framing oversize incomplete cursor unchanged");
        }
        {
            const std::string max_length = raw({ 'T', 0x7f, 0xff, 0xff, 0xff });
            const FrameCase huge = run_next_frame(max_length, max_length.size(), std::numeric_limits<std::size_t>::max());
            expect_true(huge.status == FrameStatus::need_more, "framing huge length need_more without overflow");
            expect_true(huge.consumed == 0 && huge.remaining_after == 5, "framing huge length cursor unchanged");
            const FrameCase huge_limited = run_next_frame(max_length, max_length.size(), 1024);
            expect_true(huge_limited.status == FrameStatus::error, "framing huge length rejected by limit");
        }
        {
            const char* cursor = nullptr;
            std::size_t remaining = 0;
            std::string error;
            Frame out;
            expect_true(next_frame(cursor, remaining, 1024, out, error) == FrameStatus::need_more, "framing null cursor empty buffer need_more");
            remaining = 5;
            expect_true(next_frame(cursor, remaining, 1024, out, error) == FrameStatus::error, "framing null cursor with data error");
            expect_true(!error.empty(), "framing null cursor error message");
        }
    }

    void test_client_encoders()
    {
        {
            const std::string ssl = build_ssl_request();
            expect_bytes("build_ssl_request", ssl, raw({ 0x00, 0x00, 0x00, 0x08, 0x04, 0xd2, 0x16, 0x2f }));
        }
        {
            const std::string startup = build_startup_message("alice", "mydb", "selenite");
            std::string expected = raw({ 0, 0, 0, 60, 0, 3, 0, 0 });
            expected += cstr_bytes("user");
            expected += cstr_bytes("alice");
            expected += cstr_bytes("database");
            expected += cstr_bytes("mydb");
            expected += cstr_bytes("application_name");
            expected += cstr_bytes("selenite");
            expected.push_back('\0');
            expect_bytes("build_startup_message exact", startup, expected);
            expect_true(startup.size() == 60, "build_startup_message total size");
        }
        {
            const std::string startup = build_startup_message("", "", "");
            std::string expected = raw({ 0, 0, 0, 43, 0, 3, 0, 0 });
            expected += cstr_bytes("user");
            expected.push_back('\0');
            expected += cstr_bytes("database");
            expected.push_back('\0');
            expected += cstr_bytes("application_name");
            expected.push_back('\0');
            expected.push_back('\0');
            expect_bytes("build_startup_message empty values", startup, expected);
        }
        {
            const std::string password = build_password_message("secret");
            expect_bytes("build_password_message", password, raw({ 'p', 0, 0, 0, 0x0b }) + cstr_bytes("secret"));
        }
        {
            const std::string initial = build_sasl_initial_response("SCRAM-SHA-256", "n,,n=,r=abc");
            const std::string expected = raw({ 'p', 0, 0, 0, 0x21 }) + cstr_bytes("SCRAM-SHA-256") + raw({ 0, 0, 0, 11 }) + "n,,n=,r=abc";
            expect_bytes("build_sasl_initial_response", initial, expected);
        }
        {
            const std::string initial = build_sasl_initial_response("SCRAM-SHA-256", "");
            const std::string expected = raw({ 'p', 0, 0, 0, 0x16 }) + cstr_bytes("SCRAM-SHA-256") + raw({ 0, 0, 0, 0 });
            expect_bytes("build_sasl_initial_response empty data", initial, expected);
        }
        {
            const std::string response = build_sasl_response("data");
            expect_bytes("build_sasl_response", response, raw({ 'p', 0, 0, 0, 8 }) + "data");
            const std::string empty = build_sasl_response("");
            expect_bytes("build_sasl_response empty", empty, raw({ 'p', 0, 0, 0, 4 }));
        }
        {
            const std::string query = build_query("SELECT 1");
            expect_bytes("build_query", query, raw({ 'Q', 0, 0, 0, 0x0d }) + cstr_bytes("SELECT 1"));
        }
        {
            const std::string parse = build_parse("st1", "SELECT $1", { 23, 25 });
            std::string expected = raw({ 'P', 0, 0, 0, 0x1c });
            expected += cstr_bytes("st1");
            expected += cstr_bytes("SELECT $1");
            expected += raw({ 0, 2, 0, 0, 0, 23, 0, 0, 0, 25 });
            expect_bytes("build_parse", parse, expected);
            const std::string empty_parse = build_parse("", "", {});
            expect_bytes("build_parse empty", empty_parse, raw({ 'P', 0, 0, 0, 8, 0, 0, 0, 0 }));
        }
        {
            const std::string bind = build_bind("", "st1", { "12", "" }, { 0 });
            std::string expected = raw({ 'B', 0, 0, 0, 0x1b });
            expected.push_back('\0');
            expected += cstr_bytes("st1");
            expected += raw({ 0, 0, 0, 2 });
            expected += raw({ 0, 0, 0, 2 });
            expected += raw({ '1', '2' });
            expected += raw({ 0, 0, 0, 0 });
            expected += raw({ 0, 1, 0, 0 });
            expect_bytes("build_bind", bind, expected);
            const std::string empty_bind = build_bind("", "", {}, {});
            expect_bytes("build_bind empty", empty_bind, raw({ 'B', 0, 0, 0, 12, 0, 0, 0, 0, 0, 0, 0, 0 }));
            const std::string formats_bind = build_bind("cur", "s", { "x" }, { 0, 1 });
            std::string formats_expected = raw({ 'B', 0, 0, 0, 0x19 });
            formats_expected += cstr_bytes("cur");
            formats_expected += cstr_bytes("s");
            formats_expected += raw({ 0, 0, 0, 1, 0, 0, 0, 1, 'x', 0, 2, 0, 0, 0, 1 });
            expect_bytes("build_bind formats", formats_bind, formats_expected);
        }
        {
            const std::string describe = build_describe('S', "st1");
            expect_bytes("build_describe", describe, raw({ 'D', 0, 0, 0, 9, 'S' }) + cstr_bytes("st1"));
            const std::string describe_empty = build_describe('P', "");
            expect_bytes("build_describe empty", describe_empty, raw({ 'D', 0, 0, 0, 6, 'P', 0 }));
        }
        {
            const std::string execute = build_execute("", 100);
            expect_bytes("build_execute", execute, raw({ 'E', 0, 0, 0, 9, 0, 0, 0, 0, 0x64 }));
            const std::string execute_named = build_execute("cur", 0);
            expect_bytes("build_execute named", execute_named, raw({ 'E', 0, 0, 0, 12 }) + cstr_bytes("cur") + raw({ 0, 0, 0, 0 }));
        }
        {
            const std::string close = build_close('P', "cur");
            expect_bytes("build_close", close, raw({ 'C', 0, 0, 0, 9, 'P' }) + cstr_bytes("cur"));
        }
        {
            expect_bytes("build_sync", build_sync(), raw({ 'S', 0, 0, 0, 4 }));
            expect_bytes("build_terminate", build_terminate(), raw({ 'X', 0, 0, 0, 4 }));
        }
        {
            bool threw = false;
            try
            {
                const std::vector<std::int32_t> too_many(32768, 0);
                const std::string oversized = build_parse("", "", too_many);
                (void)oversized;
            }
            catch (const std::length_error&)
            {
                threw = true;
            }
            expect_true(threw, "build_parse rejects more than int16 parameter count");
        }
    }

    void test_auth_parsing()
    {
        {
            AuthMessage message;
            message.code = 99;
            message.data = "stale";
            std::string error = "stale";
            expect_true(parse_auth_message(raw({ 0, 0, 0, 0 }), message, error), "parse_auth_message ok code 0");
            expect_true(message.code == 0, "parse_auth_message code 0");
            expect_eq("parse_auth_message data empty", message.data, "");
            expect_true(error.empty(), "parse_auth_message clears error");
        }
        {
            AuthMessage message;
            std::string error;
            expect_true(parse_auth_message(raw({ 0, 0, 0, 5 }) + "abc", message, error), "parse_auth_message ok code 5");
            expect_true(message.code == 5, "parse_auth_message code 5");
            expect_eq("parse_auth_message data abc", message.data, "abc");
        }
        {
            AuthMessage message;
            std::string error;
            expect_true(
                parse_auth_message(raw({ 0xff, 0xff, 0xff, 0xff }) + raw({ 1, 2, 3, 4 }), message, error), "parse_auth_message negative code");
            expect_true(message.code == -1, "parse_auth_message code -1");
            expect_bytes("parse_auth_message binary data", message.data, raw({ 1, 2, 3, 4 }));
        }
        for (const std::size_t size : { std::size_t{ 0 }, std::size_t{ 1 }, std::size_t{ 2 }, std::size_t{ 3 } })
        {
            AuthMessage message;
            std::string error;
            const std::string body(size, '\0');
            expect_error("parse_auth_message truncated " + std::to_string(size), parse_auth_message(body, message, error), error);
        }
        {
            std::array<unsigned char, 4> salt{};
            std::string error;
            expect_true(parse_auth_md5_salt(raw({ 1, 2, 3, 4 }), salt, error), "parse_auth_md5_salt ok");
            const std::array<unsigned char, 4> expected = { 1, 2, 3, 4 };
            expect_true(salt == expected, "parse_auth_md5_salt values");
            expect_error("parse_auth_md5_salt short", parse_auth_md5_salt(raw({ 1, 2, 3 }), salt, error), error);
            expect_error("parse_auth_md5_salt long", parse_auth_md5_salt(raw({ 1, 2, 3, 4, 5 }), salt, error), error);
            expect_error("parse_auth_md5_salt empty", parse_auth_md5_salt("", salt, error), error);
        }
        {
            std::vector<std::string> mechanisms;
            std::string error;
            expect_true(parse_auth_sasl_mechanisms("", mechanisms, error) == false, "parse_auth_sasl_mechanisms empty body rejects");
            expect_true(parse_auth_sasl_mechanisms(raw({ 0 }), mechanisms, error), "parse_auth_sasl_mechanisms empty list");
            expect_true(mechanisms.empty(), "parse_auth_sasl_mechanisms empty list result");
            expect_true(parse_auth_sasl_mechanisms(cstr_bytes("SCRAM-SHA-256") + raw({ 0 }), mechanisms, error), "parse_auth_sasl_mechanisms single");
            expect_true(mechanisms.size() == 1 && mechanisms[0] == "SCRAM-SHA-256", "parse_auth_sasl_mechanisms single value");
            expect_true(
                parse_auth_sasl_mechanisms(cstr_bytes("SCRAM-SHA-256") + cstr_bytes("PLAIN") + raw({ 0 }), mechanisms, error),
                "parse_auth_sasl_mechanisms two");
            expect_true(
                mechanisms.size() == 2 && mechanisms[0] == "SCRAM-SHA-256" && mechanisms[1] == "PLAIN", "parse_auth_sasl_mechanisms two values");
            expect_error(
                "parse_auth_sasl_mechanisms missing terminator", parse_auth_sasl_mechanisms(cstr_bytes("SCRAM-SHA-256"), mechanisms, error), error);
            expect_error("parse_auth_sasl_mechanisms unterminated", parse_auth_sasl_mechanisms("SCRAM-SHA-256", mechanisms, error), error);
            expect_error("parse_auth_sasl_mechanisms trailing", parse_auth_sasl_mechanisms(raw({ 0, 'x' }), mechanisms, error), error);
            expect_error(
                "parse_auth_sasl_mechanisms trailing list", parse_auth_sasl_mechanisms(cstr_bytes("A") + raw({ 0 }) + "B", mechanisms, error), error);
            expect_error(
                "parse_auth_sasl_mechanisms two strings no terminator", parse_auth_sasl_mechanisms(cstr_bytes("A") + "B", mechanisms, error), error);
        }
    }

    void test_md5_password()
    {
        const std::array<unsigned char, 4> salt = { 1, 2, 3, 4 };
        const std::string hash = md5_password("secret", "alice", salt);
        expect_true(hash.size() == 35, "md5_password length 35");
        expect_eq("md5_password known vector", hash, "md598a0412b9c31436fc53776e863350083");
        const std::array<unsigned char, 4> second_salt = { 0xde, 0xad, 0xbe, 0xef };
        expect_eq("md5_password second vector", md5_password("pencil", "user", second_salt), "md50f5b636d891e9860623ac8ca91fc9dfc");

        const std::string inner = selenite::sql_crypto::md5_hex(reinterpret_cast<const unsigned char*>("penciluser"), 10);
        std::string second_input = inner;
        second_input.append(reinterpret_cast<const char*>(second_salt.data()), second_salt.size());
        const std::string expected = "md5"
            + selenite::sql_crypto::md5_hex(reinterpret_cast<const unsigned char*>(second_input.data()), second_input.size());
        expect_eq("md5_password matches primitive composition", md5_password("pencil", "user", second_salt), expected);
    }

    struct ScramVector
    {
        std::string client_first;
        std::string client_final_without_proof;
        std::string client_final;
        std::string server_final;
    };

    ScramVector compute_scram_vector(const std::string& password, const std::string& nonce, const std::string& server_first)
    {
        ScramVector out;
        std::string server_nonce;
        std::string salt_b64;
        std::string iterations_text;
        std::size_t pos = 0;
        while (pos <= server_first.size())
        {
            const std::size_t comma = server_first.find(',', pos);
            const std::size_t end = comma == std::string::npos ? server_first.size() : comma;
            const std::string part = server_first.substr(pos, end - pos);
            if (part.size() >= 2 && part[1] == '=')
            {
                if (part[0] == 'r')
                {
                    server_nonce = part.substr(2);
                }
                else if (part[0] == 's')
                {
                    salt_b64 = part.substr(2);
                }
                else if (part[0] == 'i')
                {
                    iterations_text = part.substr(2);
                }
            }
            if (comma == std::string::npos)
            {
                break;
            }
            pos = comma + 1;
        }
        const std::string bare = "n=,r=" + nonce;
        out.client_first = "n,," + bare;
        out.client_final_without_proof = "c=biws,r=" + server_nonce;
        std::string salt;
        const bool salt_ok = selenite::sql_crypto::base64_decode(salt_b64, salt);
        (void)salt_ok;
        const std::vector<unsigned char> salt_bytes(salt.begin(), salt.end());
        std::uint32_t iterations = 0;
        for (const char c : iterations_text)
        {
            iterations = iterations * 10u + static_cast<std::uint32_t>(c - '0');
        }
        const auto salted = selenite::sql_crypto::pbkdf2_hmac_sha256(password, salt_bytes, iterations);
        const auto client_key = selenite::sql_crypto::hmac_sha256(
            salted.data(), salted.size(), reinterpret_cast<const unsigned char*>("Client Key"), 10);
        const auto stored_key = selenite::sql_crypto::sha256(client_key.data(), client_key.size());
        const std::string auth_message = bare + "," + server_first + "," + out.client_final_without_proof;
        const auto client_signature = selenite::sql_crypto::hmac_sha256(
            stored_key.data(), stored_key.size(), reinterpret_cast<const unsigned char*>(auth_message.data()), auth_message.size());
        std::array<unsigned char, 32> proof{};
        for (std::size_t i = 0; i < proof.size(); ++i)
        {
            proof[i] = static_cast<unsigned char>(client_key[i] ^ client_signature[i]);
        }
        out.client_final = out.client_final_without_proof + ",p=" + selenite::sql_crypto::base64_encode(proof.data(), proof.size());
        const auto server_key = selenite::sql_crypto::hmac_sha256(
            salted.data(), salted.size(), reinterpret_cast<const unsigned char*>("Server Key"), 10);
        const auto server_signature = selenite::sql_crypto::hmac_sha256(
            server_key.data(), server_key.size(), reinterpret_cast<const unsigned char*>(auth_message.data()), auth_message.size());
        out.server_final = "v=" + selenite::sql_crypto::base64_encode(server_signature.data(), server_signature.size());
        return out;
    }

    void test_scram_vectors()
    {
        {
            ScramSha256Client client;
            std::string first;
            std::string error;
            expect_true(client.begin("pencil", "rOprNGfwEbeRWgbNEkqO", first, error), "scram rfc begin");
            expect_eq("scram rfc client-first", first, "n,,n=,r=rOprNGfwEbeRWgbNEkqO");
            const std::string server_first = "r=rOprNGfwEbeRWgbNEkqO%hvYDpWUa2RaTCAfuxFIlj)hNlF$k0,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096";
            std::string final_message;
            expect_true(client.handle_server_first(server_first, final_message, error), "scram rfc handle_server_first");
            if (!error.empty())
            {
                fail("scram rfc handle error detail", error);
            }
            expect_eq(
                "scram rfc client-final", final_message,
                "c=biws,r=rOprNGfwEbeRWgbNEkqO%hvYDpWUa2RaTCAfuxFIlj)hNlF$k0,p=qvT2SWdEH5Q06albL+hjSYuUhCG7VndFyzIb7CK4n9k=");
            expect_true(client.verify_server_final("v=3HO6Qt1M4MKJrmlKaoOqLAI0/0TV0HZe7J9H3MBtSOg=", error), "scram rfc verify_server_final");
            expect_true(error.empty(), "scram rfc verify no error");
        }
        {
            ScramSha256Client client;
            std::string first;
            std::string error;
            expect_true(client.begin("pencil", "fixednonce123", first, error), "scram fixed begin");
            expect_eq("scram fixed client-first", first, "n,,n=,r=fixednonce123");
            const std::string server_first = "r=fixednonce123SERVER,s=AAECAwQFBgcICQoLDA0ODw==,i=4096";
            std::string final_message;
            expect_true(client.handle_server_first(server_first, final_message, error), "scram fixed handle_server_first");
            expect_eq("scram fixed client-final", final_message, "c=biws,r=fixednonce123SERVER,p=MYRBJ/KAi3eBUQCHPOnQov31E2Ud6TcSjRkzKDCQ514=");
            expect_true(client.verify_server_final("v=nvE1p86ts9tRNbjY3CWt0W5vQxL0uUDS+ZPMWwPbM0I=", error), "scram fixed verify_server_final");
        }
        {
            ScramSha256Client client;
            std::string first;
            std::string error;
            expect_true(client.begin("secret", "abc", first, error), "scram iter1 begin");
            const std::string server_first = "r=abcXYZ,s=c2FsdHlzYWx0,i=1";
            std::string final_message;
            expect_true(client.handle_server_first(server_first, final_message, error), "scram iter1 handle_server_first");
            expect_eq("scram iter1 client-final", final_message, "c=biws,r=abcXYZ,p=79QDlk8Bp2DcA3dhhfeafVXlHMgU7qKzSHTRFzBzYcs=");
            expect_true(client.verify_server_final("v=tV+hYd8LNtqwEBMMIoqqBsuXgHEV+L+6gDhnvisnIgc=", error), "scram iter1 verify_server_final");
        }
        {
            ScramSha256Client client;
            std::string first;
            std::string error;
            expect_true(client.begin("pencil", "fixednonce123", first, error), "scram reordered begin");
            const std::string server_first = "i=1,s=c2FsdHlzYWx0,r=fixednonce123XYZ";
            const ScramVector expected = compute_scram_vector("pencil", "fixednonce123", server_first);
            std::string final_message;
            expect_true(client.handle_server_first(server_first, final_message, error), "scram reordered handle_server_first");
            expect_eq("scram reordered client-final against independent computation", final_message, expected.client_final);
            expect_true(client.verify_server_final(expected.server_final, error), "scram reordered verify against independent computation");
        }
    }

    void test_scram_errors()
    {
        {
            ScramSha256Client client;
            std::string output;
            std::string error;
            expect_error("scram begin empty nonce", client.begin("pw", "", output, error), error);
            expect_error("scram begin comma nonce", client.begin("pw", "a,b", output, error), error);
            expect_error("scram begin space nonce", client.begin("pw", "a b", output, error), error);
            expect_error("scram begin control nonce", client.begin("pw", "a\x7f", output, error), error);
            expect_error("scram begin high bit nonce", client.begin("pw", "\x80", output, error), error);
            expect_true(client.verify_server_final("v=AAAA", error) == false, "scram verify after failed begin");
            expect_true(client.handle_server_first("r=ab,s=c2FsdA==,i=1", output, error) == false, "scram handle after failed begin");
        }
        {
            ScramSha256Client client;
            std::string output;
            std::string error;
            expect_error("scram handle before begin", client.handle_server_first("r=ab,s=c2FsdA==,i=1", output, error), error);
            expect_error("scram verify before begin", client.verify_server_final("v=AAAA", error), error);
            expect_true(client.begin("pencil", "nonce123", output, error), "scram begun for error tests");
            expect_error("scram verify before server-first", client.verify_server_final("v=AAAA", error), error);
        }

        struct BadServerFirst
        {
            std::string label;
            std::string server_first;
        };

        const BadServerFirst cases[] = {
            { "empty", "" },
            { "missing r", "s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "missing s", "r=nonce123SERVER,i=4096" },
            { "missing i", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==" },
            { "wrong nonce", "r=wrongnonceSERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "nonce not extended", "r=nonce123,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "short nonce", "r=nonce12X,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "empty nonce", "r=,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "empty salt", "r=nonce123SERVER,s=,i=4096" },
            { "bad salt base64 chars", "r=nonce123SERVER,s=!!!,i=4096" },
            { "bad salt base64 length", "r=nonce123SERVER,s=YWJ,i=4096" },
            { "bad salt base64 padding", "r=nonce123SERVER,s=AB==,i=4096" },
            { "iterations zero", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=0" },
            { "iterations too large", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=10000001" },
            { "iterations negative", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=-1" },
            { "iterations empty", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=" },
            { "iterations text", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=abc" },
            { "iterations suffix", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096x" },
            { "iterations overflow", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=99999999999999999999" },
            { "malformed no equals", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i" },
            { "empty attribute", "r=nonce123SERVER,,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "trailing comma", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096," },
            { "duplicate r", "r=nonce123SERVER,r=nonce123OTHER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "unknown key", "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096,z=1" },
            { "mandatory extension", "m=reserved,r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
            { "bad attribute name", "1=x,r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096" },
        };
        for (const BadServerFirst& item : cases)
        {
            ScramSha256Client client;
            std::string output;
            std::string error;
            expect_true(client.begin("pencil", "nonce123", output, error), "scram error case begin " + item.label);
            expect_error("scram bad server-first " + item.label, client.handle_server_first(item.server_first, output, error), error);
            if (item.label != "wrong nonce")
            {
                expect_error("scram verify after bad server-first " + item.label, client.verify_server_final("v=AAAA", error), error);
            }
        }
        {
            ScramSha256Client client;
            std::string output;
            std::string error;
            expect_true(client.begin("pencil", "nonce123", output, error), "scram retry begin");
            expect_error(
                "scram retry first bad attempt", client.handle_server_first("r=wrongnonce,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096", output, error), error);
            const std::string server_first = "r=nonce123SERVER,s=W22ZaJ0SNY7soEsUEjb6gQ==,i=4096";
            const ScramVector expected = compute_scram_vector("pencil", "nonce123", server_first);
            expect_true(client.handle_server_first(server_first, output, error), "scram retry valid after failure");
            expect_eq("scram retry client-final", output, expected.client_final);
            expect_error("scram second handle_server_first rejected", client.handle_server_first(server_first, output, error), error);
        }
        {
            ScramSha256Client client;
            std::string output;
            std::string error;
            expect_true(client.begin("pencil", "fixednonce123", output, error), "scram verify errors begin");
            const std::string server_first = "r=fixednonce123SERVER,s=AAECAwQFBgcICQoLDA0ODw==,i=4096";
            expect_true(client.handle_server_first(server_first, output, error), "scram verify errors handle");
            const std::string good = "nvE1p86ts9tRNbjY3CWt0W5vQxL0uUDS+ZPMWwPbM0I=";
            std::string decoded_good;
            expect_true(selenite::sql_crypto::base64_decode(good, decoded_good), "scram test decode good signature");
            expect_true(decoded_good.size() == 32, "scram test good signature length");
            std::string flipped = decoded_good;
            flipped[0] = static_cast<char>(flipped[0] ^ 0x01);
            const std::string good_flipped = "v="
                + selenite::sql_crypto::base64_encode(reinterpret_cast<const unsigned char*>(flipped.data()), flipped.size());
            expect_error("scram verify flipped signature", client.verify_server_final(good_flipped, error), error);
            expect_true(contains(error, "mismatch"), "scram verify mismatch error message");
            expect_error(
                "scram verify all zero signature", client.verify_server_final("v=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", error), error);
            expect_error("scram verify short signature", client.verify_server_final("v=AAAA", error), error);
            expect_error("scram verify invalid base64", client.verify_server_final("v=!!!", error), error);
            expect_error("scram verify empty value", client.verify_server_final("v=", error), error);
            expect_error("scram verify empty message", client.verify_server_final("", error), error);
            expect_error("scram verify wrong key", client.verify_server_final("x=" + good, error), error);
            expect_error("scram verify multiple attributes", client.verify_server_final("v=" + good + ",x=1", error), error);
            expect_error("scram verify server error", client.verify_server_final("e=invalid-proof", error), error);
            expect_true(contains(error, "invalid-proof"), "scram verify server error detail");
            expect_true(client.verify_server_final("v=" + good, error), "scram verify succeeds after failed verify");
            expect_true(error.empty(), "scram verify success clears error");
        }
        {
            ScramSha256Client client;
            std::string output;
            std::string error;
            expect_true(client.begin("pencil", "fixednonce123", output, error), "scram clear begin");
            const std::string server_first = "r=fixednonce123SERVER,s=AAECAwQFBgcICQoLDA0ODw==,i=4096";
            expect_true(client.handle_server_first(server_first, output, error), "scram clear handle");
            client.clear();
            client.clear();
            expect_error("scram verify after clear", client.verify_server_final("v=nvE1p86ts9tRNbjY3CWt0W5vQxL0uUDS+ZPMWwPbM0I=", error), error);
            expect_true(client.handle_server_first(server_first, output, error) == false, "scram handle after clear");
            expect_true(client.begin("secret", "abc", output, error), "scram begin after clear");
            expect_eq("scram begin after clear client-first", output, "n,,n=,r=abc");
            expect_true(client.handle_server_first("r=abcXYZ,s=c2FsdHlzYWx0,i=1", output, error), "scram handle after clear");
            expect_eq("scram client-final after clear", output, "c=biws,r=abcXYZ,p=79QDlk8Bp2DcA3dhhfeafVXlHMgU7qKzSHTRFzBzYcs=");
            expect_true(client.verify_server_final("v=tV+hYd8LNtqwEBMMIoqqBsuXgHEV+L+6gDhnvisnIgc=", error), "scram verify after clear");
        }
    }

    void test_status_messages()
    {
        {
            std::string name = "stale";
            std::string value = "stale";
            std::string error = "stale";
            const std::string body = cstr_bytes("client_encoding") + cstr_bytes("UTF8");
            expect_true(parse_parameter_status(body, name, value, error), "parse_parameter_status ok");
            expect_eq("parse_parameter_status name", name, "client_encoding");
            expect_eq("parse_parameter_status value", value, "UTF8");
            expect_true(error.empty(), "parse_parameter_status clears error");
            expect_true(parse_parameter_status(raw({ 'a', 0, 0 }), name, value, error), "parse_parameter_status empty value");
            expect_eq("parse_parameter_status empty value name", name, "a");
            expect_eq("parse_parameter_status empty value value", value, "");
            expect_true(parse_parameter_status(raw({ 0, 0 }), name, value, error), "parse_parameter_status empty pair");
            expect_true(name.empty() && value.empty(), "parse_parameter_status empty pair values");
            expect_error("parse_parameter_status missing value", parse_parameter_status(cstr_bytes("name"), name, value, error), error);
            expect_error("parse_parameter_status no terminator", parse_parameter_status("name", name, value, error), error);
            expect_error(
                "parse_parameter_status trailing", parse_parameter_status(cstr_bytes("a") + cstr_bytes("b") + raw({ 'x' }), name, value, error),
                error);
            expect_error(
                "parse_parameter_status extra terminator", parse_parameter_status(cstr_bytes("a") + cstr_bytes("b") + raw({ 0 }), name, value, error),
                error);
            expect_error("parse_parameter_status empty body", parse_parameter_status("", name, value, error), error);
        }
        {
            std::int32_t pid = 0;
            std::int32_t secret = 0;
            std::string error = "stale";
            expect_true(parse_backend_key_data(raw({ 0, 0, 0, 42, 0, 0, 0, 7 }), pid, secret, error), "parse_backend_key_data ok");
            expect_true(pid == 42 && secret == 7, "parse_backend_key_data values");
            expect_true(error.empty(), "parse_backend_key_data clears error");
            expect_true(
                parse_backend_key_data(raw({ 0xff, 0xff, 0xff, 0xff, 0x80, 0x00, 0x00, 0x00 }), pid, secret, error),
                "parse_backend_key_data negative");
            expect_true(pid == -1 && secret == std::numeric_limits<std::int32_t>::min(), "parse_backend_key_data negative values");
            expect_error("parse_backend_key_data short", parse_backend_key_data(raw({ 0, 0, 0, 1, 0, 0, 0 }), pid, secret, error), error);
            expect_error("parse_backend_key_data long", parse_backend_key_data(raw({ 0, 0, 0, 1, 0, 0, 0, 2, 0 }), pid, secret, error), error);
            expect_error("parse_backend_key_data empty", parse_backend_key_data("", pid, secret, error), error);
        }
        {
            char status = 0;
            std::string error = "stale";
            expect_true(parse_ready_for_query("I", status, error), "parse_ready_for_query I");
            expect_true(status == 'I' && error.empty(), "parse_ready_for_query I value");
            expect_true(parse_ready_for_query("T", status, error) && status == 'T', "parse_ready_for_query T");
            expect_true(parse_ready_for_query("E", status, error) && status == 'E', "parse_ready_for_query E");
            expect_error("parse_ready_for_query empty", parse_ready_for_query("", status, error), error);
            expect_error("parse_ready_for_query long", parse_ready_for_query("II", status, error), error);
            expect_error("parse_ready_for_query invalid", parse_ready_for_query("X", status, error), error);
            expect_error("parse_ready_for_query zero", parse_ready_for_query(raw({ 0 }), status, error), error);
        }
    }

    std::string error_field(char code, const std::string& value)
    {
        std::string out;
        out.push_back(code);
        out += value;
        out.push_back('\0');
        return out;
    }

    void expect_error_fields_equal(const std::string& label, const ErrorFields& actual, const ErrorFields& expected)
    {
        if (actual.severity != expected.severity)
        {
            fail(label, "severity mismatch got [" + actual.severity + "] expected [" + expected.severity + "]");
        }
        if (actual.severity_nonlocalized != expected.severity_nonlocalized)
        {
            fail(label, "severity_nonlocalized mismatch");
        }
        if (actual.sqlstate != expected.sqlstate)
        {
            fail(label, "sqlstate mismatch");
        }
        if (actual.message != expected.message)
        {
            fail(label, "message mismatch");
        }
        if (actual.detail != expected.detail)
        {
            fail(label, "detail mismatch");
        }
        if (actual.hint != expected.hint)
        {
            fail(label, "hint mismatch");
        }
        if (actual.position != expected.position)
        {
            fail(label, "position mismatch");
        }
        if (actual.internal_position != expected.internal_position)
        {
            fail(label, "internal_position mismatch");
        }
        if (actual.internal_query != expected.internal_query)
        {
            fail(label, "internal_query mismatch");
        }
        if (actual.where != expected.where)
        {
            fail(label, "where mismatch");
        }
        if (actual.schema != expected.schema)
        {
            fail(label, "schema mismatch");
        }
        if (actual.table != expected.table)
        {
            fail(label, "table mismatch");
        }
        if (actual.column != expected.column)
        {
            fail(label, "column mismatch");
        }
        if (actual.data_type != expected.data_type)
        {
            fail(label, "data_type mismatch");
        }
        if (actual.constraint != expected.constraint)
        {
            fail(label, "constraint mismatch");
        }
        if (actual.file != expected.file)
        {
            fail(label, "file mismatch");
        }
        if (actual.line != expected.line)
        {
            fail(label, "line mismatch");
        }
        if (actual.routine != expected.routine)
        {
            fail(label, "routine mismatch");
        }
    }

    std::string full_error_body()
    {
        std::string body;
        body += error_field('S', "ERROR");
        body += error_field('V', "FATAL");
        body += error_field('C', "42601");
        body += error_field('M', "syntax error");
        body += error_field('D', "some detail");
        body += error_field('H', "some hint");
        body += error_field('P', "12");
        body += error_field('p', "3");
        body += error_field('q', "SELECT");
        body += error_field('W', "PL/pgSQL");
        body += error_field('s', "public");
        body += error_field('t', "users");
        body += error_field('c', "id");
        body += error_field('d', "int4");
        body += error_field('n', "users_pkey");
        body += error_field('F', "parse.y");
        body += error_field('L', "99");
        body += error_field('R', "base_yyerror");
        body.push_back('\0');
        return body;
    }

    ErrorFields full_error_fields()
    {
        ErrorFields fields;
        fields.severity = "ERROR";
        fields.severity_nonlocalized = "FATAL";
        fields.sqlstate = "42601";
        fields.message = "syntax error";
        fields.detail = "some detail";
        fields.hint = "some hint";
        fields.position = "12";
        fields.internal_position = "3";
        fields.internal_query = "SELECT";
        fields.where = "PL/pgSQL";
        fields.schema = "public";
        fields.table = "users";
        fields.column = "id";
        fields.data_type = "int4";
        fields.constraint = "users_pkey";
        fields.file = "parse.y";
        fields.line = "99";
        fields.routine = "base_yyerror";
        return fields;
    }

    void test_error_fields()
    {
        {
            ErrorFields fields;
            fields.message = "stale";
            std::string error = "stale";
            const std::string body = full_error_body();
            expect_true(parse_error_fields(body, fields, error), "parse_error_fields full");
            expect_true(error.empty(), "parse_error_fields clears error");
            expect_error_fields_equal("parse_error_fields full values", fields, full_error_fields());
        }
        {
            ErrorFields fields;
            fields.message = "stale";
            fields.severity = "stale";
            std::string error;
            expect_true(parse_error_fields(raw({ 0 }), fields, error), "parse_error_fields terminator only");
            expect_error_fields_equal("parse_error_fields terminator only values", fields, ErrorFields{});
            expect_true(
                parse_error_fields(error_field('M', "hello") + error_field('C', "12345") + raw({ 0 }), fields, error), "parse_error_fields subset");
            ErrorFields expected;
            expected.message = "hello";
            expected.sqlstate = "12345";
            expect_error_fields_equal("parse_error_fields subset values", fields, expected);
            expect_true(
                parse_error_fields(error_field('M', "first") + error_field('M', "second") + raw({ 0 }), fields, error),
                "parse_error_fields duplicate");
            expect_eq("parse_error_fields duplicate last wins", fields.message, "second");
            expect_true(
                parse_error_fields(error_field('Z', "ignored") + error_field('M', "kept") + raw({ 0 }), fields, error),
                "parse_error_fields unknown field ignored");
            expect_eq("parse_error_fields unknown field keeps known", fields.message, "kept");
            expect_true(parse_error_fields(error_field('M', "") + raw({ 0 }), fields, error), "parse_error_fields empty value allowed");
            expect_eq("parse_error_fields empty value", fields.message, "");
        }

        struct BadBody
        {
            std::string label;
            std::string body;
        };

        const BadBody bad_bodies[] = {
            { "empty", "" },
            { "type only", "S" },
            { "unterminated value", "SERROR" },
            { "value without terminator for list", error_field('S', "ERROR") },
            { "trailing after terminator", raw({ 0, 'X' }) },
            { "trailing garbage after fields", error_field('M', "msg") + raw({ 0 }) + "garbage" },
            { "missing terminator with field", error_field('M', "msg") + "C123" },
        };
        for (const BadBody& item : bad_bodies)
        {
            ErrorFields fields;
            std::string error;
            expect_error("parse_error_fields " + item.label, parse_error_fields(item.body, fields, error), error);
        }
        {
            ErrorFields fields;
            std::string error;
            const std::string body = full_error_body();
            expect_true(parse_notice_fields(body, fields, error), "parse_notice_fields full");
            expect_error_fields_equal("parse_notice_fields full values", fields, full_error_fields());
            expect_true(
                parse_notice_fields(error_field('S', "NOTICE") + error_field('M', "hello") + raw({ 0 }), fields, error),
                "parse_notice_fields subset");
            ErrorFields expected;
            expected.severity = "NOTICE";
            expected.message = "hello";
            expect_error_fields_equal("parse_notice_fields subset values", fields, expected);
            expect_error("parse_notice_fields empty", parse_notice_fields("", fields, error), error);
            expect_error("parse_notice_fields trailing", parse_notice_fields(raw({ 0, 'X' }), fields, error), error);
            expect_error("parse_notice_fields unterminated", parse_notice_fields(error_field('M', "x"), fields, error), error);
        }
    }

    std::string row_description_column(
        const std::string& name, std::int32_t table_id, std::int16_t column_id, std::int32_t type_id, std::int16_t type_size,
        std::int32_t type_modifier, std::int16_t format)
    {
        std::string out = cstr_bytes(name);
        append_i32(out, table_id);
        append_i16(out, column_id);
        append_i32(out, type_id);
        append_i16(out, type_size);
        append_i32(out, type_modifier);
        append_i16(out, format);
        return out;
    }

    std::string row_description_body(const std::vector<std::string>& columns)
    {
        std::string out;
        append_i16(out, static_cast<std::int16_t>(columns.size()));
        for (const std::string& column : columns)
        {
            out += column;
        }
        return out;
    }

    void test_row_description()
    {
        {
            std::vector<Column> columns;
            columns.push_back(Column{ "stale", 1, 2, 3, 4, 5, 6 });
            std::string error = "stale";
            const std::string body = row_description_body(
                {
                    row_description_column("id", 1234, 1, 23, 4, -1, 0),
                    row_description_column("name", 0, 0, 25, -1, -1, 1),
                });
            expect_true(parse_row_description(body, 1024, columns, error), "parse_row_description two columns");
            expect_true(error.empty(), "parse_row_description clears error");
            expect_true(columns.size() == 2, "parse_row_description count");
            if (columns.size() == 2)
            {
                expect_eq("parse_row_description col0 name", columns[0].name, "id");
                expect_true(columns[0].table_id == 1234, "parse_row_description col0 table_id");
                expect_true(columns[0].column_id == 1, "parse_row_description col0 column_id");
                expect_true(columns[0].type_id == 23, "parse_row_description col0 type_id");
                expect_true(columns[0].type_size == 4, "parse_row_description col0 type_size");
                expect_true(columns[0].type_modifier == -1, "parse_row_description col0 type_modifier");
                expect_true(columns[0].format == 0, "parse_row_description col0 format");
                expect_eq("parse_row_description col1 name", columns[1].name, "name");
                expect_true(columns[1].table_id == 0, "parse_row_description col1 table_id");
                expect_true(columns[1].column_id == 0, "parse_row_description col1 column_id");
                expect_true(columns[1].type_id == 25, "parse_row_description col1 type_id");
                expect_true(columns[1].type_size == -1, "parse_row_description col1 type_size preserved");
                expect_true(columns[1].type_modifier == -1, "parse_row_description col1 type_modifier");
                expect_true(columns[1].format == 1, "parse_row_description col1 format");
            }
        }
        {
            std::vector<Column> columns;
            std::string error;
            expect_true(parse_row_description(raw({ 0, 0 }), 0, columns, error), "parse_row_description zero columns max 0");
            expect_true(columns.empty(), "parse_row_description zero columns result");
        }
        {
            std::vector<Column> columns;
            std::string error;
            expect_error("parse_row_description negative count", parse_row_description(raw({ 0xff, 0xff }), 10, columns, error), error);
            expect_error("parse_row_description min count", parse_row_description(raw({ 0x80, 0x00 }), 10, columns, error), error);
            expect_error("parse_row_description empty", parse_row_description("", 10, columns, error), error);
            expect_error("parse_row_description one byte", parse_row_description(raw({ 0 }), 10, columns, error), error);
        }
        {
            const std::string body = row_description_body(
                {
                    row_description_column("a", 1, 2, 23, 4, -1, 0),
                    row_description_column("b", 3, 4, 25, -1, -1, 0),
                    row_description_column("c", 5, 6, 16, 1, -1, 0),
                });
            std::vector<Column> columns;
            std::string error;
            expect_error("parse_row_description exceeds max columns", parse_row_description(body, 2, columns, error), error);
            expect_true(parse_row_description(body, 3, columns, error), "parse_row_description equal max columns");
            expect_true(columns.size() == 3, "parse_row_description three columns");
            expect_error(
                "parse_row_description one column max zero",
                parse_row_description(row_description_body({ row_description_column("a", 0, 0, 23, 4, -1, 0) }), 0, columns, error), error);
        }
        {
            const std::string body = row_description_body({ row_description_column("id", 1234, 1, 23, 4, -1, 0) });
            std::vector<Column> columns;
            std::string error;
            for (std::size_t cut = 0; cut < body.size(); ++cut)
            {
                expect_error(
                    "parse_row_description truncated at " + std::to_string(cut), parse_row_description(body.substr(0, cut), 10, columns, error),
                    error);
            }
            expect_error("parse_row_description trailing", parse_row_description(body + raw({ 0 }), 10, columns, error), error);
        }
    }

    void test_parameter_description()
    {
        {
            std::vector<std::int32_t> oids;
            std::string error = "stale";
            expect_true(parse_parameter_description(raw({ 0, 2, 0, 0, 0, 23, 0, 0, 0, 25 }), oids, error), "parse_parameter_description two oids");
            expect_true(error.empty(), "parse_parameter_description clears error");
            expect_true(oids.size() == 2 && oids[0] == 23 && oids[1] == 25, "parse_parameter_description values");
            expect_true(parse_parameter_description(raw({ 0, 0 }), oids, error), "parse_parameter_description zero");
            expect_true(oids.empty(), "parse_parameter_description zero result");
            expect_error("parse_parameter_description negative", parse_parameter_description(raw({ 0xff, 0xff }), oids, error), error);
            expect_error("parse_parameter_description empty", parse_parameter_description("", oids, error), error);
            expect_error(
                "parse_parameter_description truncated oid", parse_parameter_description(raw({ 0, 2, 0, 0, 0, 23, 0, 0, 0 }), oids, error), error);
            expect_error(
                "parse_parameter_description more declared than present", parse_parameter_description(raw({ 0, 2, 0, 0, 0, 23 }), oids, error),
                error);
            expect_error("parse_parameter_description trailing", parse_parameter_description(raw({ 0, 0, 0 }), oids, error), error);
            const std::string full = raw({ 0, 1, 0, 0, 0, 23 });
            for (std::size_t cut = 0; cut < full.size(); ++cut)
            {
                expect_error(
                    "parse_parameter_description truncated at " + std::to_string(cut), parse_parameter_description(full.substr(0, cut), oids, error),
                    error);
            }
        }
    }

    std::string data_row_value(const std::optional<std::string>& value)
    {
        std::string out;
        if (!value.has_value())
        {
            append_i32(out, -1);
        }
        else
        {
            append_i32(out, static_cast<std::int32_t>(value->size()));
            out += *value;
        }
        return out;
    }

    std::string data_row_body(const std::vector<std::optional<std::string>>& values)
    {
        std::string out;
        append_i16(out, static_cast<std::int16_t>(values.size()));
        for (const std::optional<std::string>& value : values)
        {
            out += data_row_value(value);
        }
        return out;
    }

    void test_data_row()
    {
        {
            Row row;
            std::string error = "stale";
            const std::string body = data_row_body({ std::string("hello"), k_null_value, std::string("") });
            expect_true(parse_data_row(body, 3, 1024, row, error), "parse_data_row mixed values");
            expect_true(error.empty(), "parse_data_row clears error");
            expect_true(row.values.size() == 3, "parse_data_row value count");
            if (row.values.size() == 3)
            {
                expect_eq("parse_data_row first value", opt_string(row.values[0]), "hello");
                expect_false(row.values[1].has_value(), "parse_data_row null value");
                expect_true(row.values[2].has_value(), "parse_data_row empty value present");
                expect_eq("parse_data_row empty value", opt_string(row.values[2]), "");
            }
            expect_true(parse_data_row(raw({ 0, 0 }), 0, 0, row, error), "parse_data_row zero columns");
            expect_true(row.values.empty(), "parse_data_row zero columns result");
            expect_true(parse_data_row(data_row_body({ k_null_value }), 1, 0, row, error), "parse_data_row null with zero max bytes");
            expect_true(row.values.size() == 1 && !row.values[0].has_value(), "parse_data_row null result");
        }
        {
            Row row;
            std::string error;
            expect_error("parse_data_row count mismatch low", parse_data_row(data_row_body({ std::string("a") }), 2, 1024, row, error), error);
            expect_error(
                "parse_data_row count mismatch high", parse_data_row(data_row_body({ std::string("a"), std::string("b") }), 1, 1024, row, error),
                error);
            expect_error("parse_data_row zero columns expected one", parse_data_row(raw({ 0, 0 }), 1, 1024, row, error), error);
            expect_error("parse_data_row negative count", parse_data_row(raw({ 0xff, 0xff }), 0, 1024, row, error), error);
            expect_error("parse_data_row empty", parse_data_row("", 0, 1024, row, error), error);
            expect_error("parse_data_row length minus two", parse_data_row(raw({ 0, 1, 0xff, 0xff, 0xff, 0xfe }), 1, 1024, row, error), error);
            expect_error("parse_data_row length int32 min", parse_data_row(raw({ 0, 1, 0x80, 0, 0, 0 }), 1, 1024, row, error), error);
            expect_true(parse_data_row(raw({ 0, 1, 0xff, 0xff, 0xff, 0xff }), 1, 1024, row, error), "parse_data_row length minus one is null");
            expect_true(row.values.size() == 1 && !row.values[0].has_value(), "parse_data_row minus one null result");
            expect_error("parse_data_row truncated value", parse_data_row(raw({ 0, 1, 0, 0, 0, 5, 'a', 'b', 'c' }), 1, 1024, row, error), error);
            expect_error("parse_data_row missing value header", parse_data_row(raw({ 0, 1 }), 1, 1024, row, error), error);
        }
        {
            const std::string body = data_row_body({ std::string("abc"), std::string("de") });
            Row row;
            std::string error;
            expect_error("parse_data_row exceeds max row bytes", parse_data_row(body, 2, 4, row, error), error);
            expect_true(parse_data_row(body, 2, 5, row, error), "parse_data_row equal max row bytes");
            expect_true(
                parse_data_row(data_row_body({ std::string("abc"), k_null_value }), 2, 3, row, error),
                "parse_data_row null does not count toward max");
            expect_error("parse_data_row max row bytes truncation", parse_data_row(data_row_body({ std::string("abc") }), 1, 2, row, error), error);
            expect_error(
                "parse_data_row huge length over limit", parse_data_row(raw({ 0, 1, 0, 0, 0, 100 }) + std::string(100, 'a'), 1, 50, row, error),
                error);
            expect_error(
                "parse_data_row huge length truncated",
                parse_data_row(raw({ 0, 1, 0x7f, 0xff, 0xff, 0xff, 'a', 'b' }), 1, std::numeric_limits<std::size_t>::max(), row, error), error);
            expect_error("parse_data_row trailing", parse_data_row(body + raw({ 0 }), 2, 100, row, error), error);
        }
        {
            const std::string body = data_row_body({ std::string("abc"), k_null_value });
            Row row;
            std::string error;
            for (std::size_t cut = 0; cut < body.size(); ++cut)
            {
                expect_error("parse_data_row truncated at " + std::to_string(cut), parse_data_row(body.substr(0, cut), 2, 1024, row, error), error);
            }
        }
    }

    void test_command_complete()
    {
        {
            std::string tag = "stale";
            std::string error = "stale";
            expect_true(parse_command_complete(cstr_bytes("INSERT 0 1"), tag, error), "parse_command_complete ok");
            expect_eq("parse_command_complete tag", tag, "INSERT 0 1");
            expect_true(error.empty(), "parse_command_complete clears error");
            expect_true(parse_command_complete(raw({ 0 }), tag, error), "parse_command_complete empty tag");
            expect_eq("parse_command_complete empty tag", tag, "");
            expect_error("parse_command_complete missing terminator", parse_command_complete("SELECT 1", tag, error), error);
            expect_error("parse_command_complete trailing", parse_command_complete(cstr_bytes("SELECT 1") + "x", tag, error), error);
            expect_error("parse_command_complete double terminator", parse_command_complete(raw({ 0, 0 }), tag, error), error);
            expect_error("parse_command_complete empty body", parse_command_complete("", tag, error), error);
        }

        struct TagCase
        {
            std::string tag;
            bool expected_result;
            bool expected_has;
            std::uint64_t expected_rows;
        };

        const TagCase cases[] = {
            { "INSERT 0 1", true, true, 1 },
            { "UPDATE 3", true, true, 3 },
            { "DELETE 2", true, true, 2 },
            { "SELECT 5", true, true, 5 },
            { "MERGE 4", true, true, 4 },
            { "COPY 7", true, true, 7 },
            { "INSERT 0 0", true, true, 0 },
            { "UPDATE 3   ", true, true, 3 },
            { "  UPDATE 3", true, true, 3 },
            { "UPDATE\t3\n", true, true, 3 },
            { "INSERT 999 42", true, true, 42 },
            { "UPDATE 0012", true, true, 12 },
            { "UPDATE 18446744073709551615", true, true, 18446744073709551615ULL },
            { "UPDATE 18446744073709551616", false, false, 0 },
            { "UPDATE 99999999999999999999999999999999", false, false, 0 },
            { "BEGIN", false, false, 0 },
            { "COMMIT", false, false, 0 },
            { "ROLLBACK", false, false, 0 },
            { "CREATE TABLE", false, false, 0 },
            { "UPDATE -3", false, false, 0 },
            { "UPDATE +3", false, false, 0 },
            { "UPDATE 3 x", false, false, 0 },
            { "UPDATE 12a", false, false, 0 },
            { "", false, false, 0 },
            { "   ", false, false, 0 },
        };
        for (const TagCase& item : cases)
        {
            bool has = true;
            std::uint64_t rows = 99;
            const bool result = parse_command_tag_affected_rows(item.tag, has, rows);
            expect_true(result == item.expected_result, "parse_command_tag_affected_rows result [" + item.tag + "]");
            expect_true(has == item.expected_has, "parse_command_tag_affected_rows has [" + item.tag + "]");
            expect_true(rows == item.expected_rows, "parse_command_tag_affected_rows rows [" + item.tag + "]");
        }
    }

    void test_type_names()
    {
        struct TypeCase
        {
            std::int32_t oid;
            const char* name;
        };

        const TypeCase cases[] = {
            { 16, "bool" },          { 17, "bytea" },      { 18, "char" },      { 19, "name" },      { 20, "int8" },    { 21, "int2" },
            { 23, "int4" },          { 25, "text" },       { 26, "oid" },       { 114, "json" },     { 700, "float4" }, { 701, "float8" },
            { 790, "money" },        { 1042, "bpchar" },   { 1043, "varchar" }, { 1082, "date" },    { 1083, "time" },  { 1114, "timestamp" },
            { 1184, "timestamptz" }, { 1186, "interval" }, { 1266, "timetz" },  { 1700, "numeric" }, { 2950, "uuid" },  { 3802, "jsonb" },
            { 1007, "int4[]" },      { 1009, "text[]" },   { 1016, "int8[]" },
        };
        for (const TypeCase& item : cases)
        {
            const char* name = type_name(item.oid);
            expect_true(name != nullptr, "type_name " + std::to_string(item.oid) + " non-null");
            if (name != nullptr)
            {
                expect_eq("type_name " + std::to_string(item.oid), name, item.name);
            }
            expect_true(type_name(item.oid) == name, "type_name " + std::to_string(item.oid) + " stable pointer");
        }
        const std::int32_t unknown[] = { -1, 0, 22, 1000, 999999 };
        for (const std::int32_t oid : unknown)
        {
            expect_true(type_name(oid) == nullptr, "type_name unknown " + std::to_string(oid) + " returns null for fallback oid_<n>");
        }
    }

    void expect_decode_simple(
        const std::string& label, std::int32_t type_id, const std::optional<std::string>& raw, bool decode, DecodedValue::Kind kind,
        const std::string& text)
    {
        DecodedValue out;
        out.kind = DecodedValue::Kind::boolean;
        out.text = "stale";
        std::string error = "stale";
        const bool ok = decode_text_value(type_id, raw, decode, out, error);
        expect_true(ok, "decode_text_value " + label);
        if (ok)
        {
            expect_true(error.empty(), "decode_text_value " + label + " clears error");
            expect_true(out.kind == kind, "decode_text_value " + label + " kind");
            expect_eq("decode_text_value " + label + " text", out.text, text);
            if (kind != DecodedValue::Kind::boolean)
            {
                expect_false(out.boolean, "decode_text_value " + label + " boolean reset");
            }
            if (kind != DecodedValue::Kind::integer)
            {
                expect_true(out.integer == 0, "decode_text_value " + label + " integer reset");
            }
            if (kind != DecodedValue::Kind::number)
            {
                expect_true(out.number == 0.0, "decode_text_value " + label + " number reset");
            }
        }
    }

    void expect_decode_integer(const std::string& label, std::int32_t type_id, const std::string& raw, std::int64_t expected)
    {
        DecodedValue out;
        out.text = "stale";
        std::string error = "stale";
        expect_true(decode_text_value(type_id, std::optional<std::string>(raw), true, out, error), "decode_text_value " + label);
        if (error.empty())
        {
            expect_true(out.kind == DecodedValue::Kind::integer, "decode_text_value " + label + " kind integer");
            expect_true(out.integer == expected, "decode_text_value " + label + " value");
            expect_eq("decode_text_value " + label + " text empty", out.text, "");
        }
    }

    void expect_decode_number(const std::string& label, std::int32_t type_id, const std::string& raw, double expected)
    {
        DecodedValue out;
        out.text = "stale";
        std::string error = "stale";
        expect_true(decode_text_value(type_id, std::optional<std::string>(raw), true, out, error), "decode_text_value " + label);
        if (error.empty())
        {
            expect_true(out.kind == DecodedValue::Kind::number, "decode_text_value " + label + " kind number");
            expect_true(out.number == expected, "decode_text_value " + label + " value");
            expect_eq("decode_text_value " + label + " text empty", out.text, "");
        }
    }

    void expect_decode_bool(const std::string& label, const std::string& raw, bool expected)
    {
        DecodedValue out;
        out.text = "stale";
        std::string error = "stale";
        expect_true(decode_text_value(16, std::optional<std::string>(raw), true, out, error), "decode_text_value " + label);
        if (error.empty())
        {
            expect_true(out.kind == DecodedValue::Kind::boolean, "decode_text_value " + label + " kind boolean");
            expect_true(out.boolean == expected, "decode_text_value " + label + " value");
            expect_eq("decode_text_value " + label + " text empty", out.text, "");
        }
    }

    void expect_decode_error(const std::string& label, std::int32_t type_id, const std::optional<std::string>& raw, bool decode)
    {
        DecodedValue out;
        out.kind = DecodedValue::Kind::text;
        out.text = "stale";
        std::string error = "stale";
        expect_error("decode_text_value " + label, decode_text_value(type_id, raw, decode, out, error), error);
    }

    void test_decode_text_value()
    {
        {
            DecodedValue out;
            out.kind = DecodedValue::Kind::text;
            out.boolean = true;
            out.integer = 7;
            out.number = 2.5;
            out.text = "stale";
            std::string error = "stale";
            expect_true(decode_text_value(23, k_null_value, true, out, error), "decode null raw");
            expect_true(out.kind == DecodedValue::Kind::null_value, "decode null kind");
            expect_false(out.boolean, "decode null resets boolean");
            expect_true(out.integer == 0, "decode null resets integer");
            expect_true(out.number == 0.0, "decode null resets number");
            expect_eq("decode null resets text", out.text, "");
            expect_true(error.empty(), "decode null clears error");
            expect_true(decode_text_value(23, k_null_value, false, out, error), "decode null raw with decode false");
            expect_true(out.kind == DecodedValue::Kind::null_value, "decode null raw with decode false kind");
            expect_true(decode_text_value(16, k_null_value, true, out, error), "decode null bool");
            expect_true(out.kind == DecodedValue::Kind::null_value, "decode null bool kind");
        }
        expect_decode_simple("decode false int", 23, std::optional<std::string>("123"), false, DecodedValue::Kind::text, "123");
        expect_decode_simple("decode false invalid int", 23, std::optional<std::string>("abc"), false, DecodedValue::Kind::text, "abc");
        expect_decode_simple("decode false bytea", 17, std::optional<std::string>("\\x4142"), false, DecodedValue::Kind::text, "\\x4142");
        expect_decode_simple("decode false bool", 16, std::optional<std::string>("t"), false, DecodedValue::Kind::text, "t");

        expect_decode_bool("bool t", "t", true);
        expect_decode_bool("bool true", "true", true);
        expect_decode_bool("bool f", "f", false);
        expect_decode_bool("bool false", "false", false);
        expect_decode_error("bool yes", 16, std::optional<std::string>("yes"), true);
        expect_decode_error("bool one", 16, std::optional<std::string>("1"), true);
        expect_decode_error("bool uppercase", 16, std::optional<std::string>("TRUE"), true);
        expect_decode_error("bool empty", 16, std::optional<std::string>(""), true);

        expect_decode_integer("int 0", 23, "0", 0);
        expect_decode_integer("int 42", 23, "42", 42);
        expect_decode_integer("int negative", 23, "-17", -17);
        expect_decode_integer("int plus", 23, "+5", 5);
        expect_decode_integer("int8 max", 20, "9223372036854775807", std::numeric_limits<std::int64_t>::max());
        expect_decode_integer("int8 min", 20, "-9223372036854775808", std::numeric_limits<std::int64_t>::min());
        expect_decode_integer("int2 large accepted as int64", 21, "40000", 40000);
        expect_decode_integer("int4 large accepted as int64", 23, "99999999999", 99999999999);
        expect_decode_integer("oid max", 26, "4294967295", 4294967295LL);
        expect_decode_error("int overflow positive", 20, std::optional<std::string>("9223372036854775808"), true);
        expect_decode_error("int overflow negative", 20, std::optional<std::string>("-9223372036854775809"), true);
        expect_decode_error("int empty", 23, std::optional<std::string>(""), true);
        expect_decode_error("int sign only", 23, std::optional<std::string>("-"), true);
        expect_decode_error("int plus only", 23, std::optional<std::string>("+"), true);
        expect_decode_error("int suffix", 23, std::optional<std::string>("12x"), true);
        expect_decode_error("int space prefix", 23, std::optional<std::string>(" 1"), true);
        expect_decode_error("int space suffix", 23, std::optional<std::string>("1 "), true);
        expect_decode_error("int decimal", 23, std::optional<std::string>("1.5"), true);
        expect_decode_error("int hex text", 23, std::optional<std::string>("0x10"), true);

        expect_decode_number("float4 finite", 700, "1.5", 1.5);
        expect_decode_number("float8 negative", 701, "-0.25", -0.25);
        expect_decode_number("float exponent", 701, "1e3", 1000.0);
        expect_decode_number("float zero", 701, "0", 0.0);
        expect_decode_number("float negative zero signbit", 701, "-0.0", 0.0);
        {
            DecodedValue out;
            std::string error;
            expect_true(decode_text_value(701, std::optional<std::string>("NaN"), true, out, error), "decode float NaN");
            expect_true(out.kind == DecodedValue::Kind::number && std::isnan(out.number), "decode float NaN value");
            expect_true(decode_text_value(701, std::optional<std::string>("Infinity"), true, out, error), "decode float Infinity");
            expect_true(out.kind == DecodedValue::Kind::number && std::isinf(out.number) && out.number > 0, "decode float Infinity value");
            expect_true(decode_text_value(701, std::optional<std::string>("-Infinity"), true, out, error), "decode float negative Infinity");
            expect_true(out.kind == DecodedValue::Kind::number && std::isinf(out.number) && out.number < 0, "decode float negative Infinity value");
        }
        expect_decode_error("float NaN lowercase", 701, std::optional<std::string>("nan"), true);
        expect_decode_error("float inf text", 701, std::optional<std::string>("inf"), true);
        expect_decode_error("float empty", 701, std::optional<std::string>(""), true);
        expect_decode_error("float text", 701, std::optional<std::string>("abc"), true);
        expect_decode_error("float overflow", 701, std::optional<std::string>("1e999"), true);
        expect_decode_error("float negative overflow", 701, std::optional<std::string>("-1e999"), true);
        expect_decode_error("float leading space", 701, std::optional<std::string>(" 1.5"), true);
        expect_decode_error("float trailing space", 701, std::optional<std::string>("1.5 "), true);
        expect_decode_error("float suffix", 701, std::optional<std::string>("1.5x"), true);
        expect_decode_error("float hex", 701, std::optional<std::string>("0x10"), true);

        {
            expect_decode_simple("bytea hex", 17, std::optional<std::string>("\\x48454c4c4f"), true, DecodedValue::Kind::bytes, "HELLO");
            expect_decode_simple(
                "bytea hex uppercase prefix", 17, std::optional<std::string>("\\X00ff"), true, DecodedValue::Kind::bytes, raw({ 0, 0xff }));
            expect_decode_simple(
                "bytea hex mixed case", 17, std::optional<std::string>("\\xAbCd"), true, DecodedValue::Kind::bytes, raw({ 0xab, 0xcd }));
            expect_decode_simple("bytea hex empty", 17, std::optional<std::string>("\\x"), true, DecodedValue::Kind::bytes, "");
            expect_decode_simple("bytea empty", 17, std::optional<std::string>(""), true, DecodedValue::Kind::text, "");
            expect_decode_simple("bytea legacy text", 17, std::optional<std::string>("abc"), true, DecodedValue::Kind::text, "abc");
            expect_decode_simple("bytea backslash only", 17, std::optional<std::string>("\\"), true, DecodedValue::Kind::text, "\\");
            expect_decode_simple("bytea x only", 17, std::optional<std::string>("x\\x41"), true, DecodedValue::Kind::text, "x\\x41");
            expect_decode_error("bytea odd hex", 17, std::optional<std::string>("\\x4"), true);
            expect_decode_error("bytea invalid hex low", 17, std::optional<std::string>("\\x4g"), true);
            expect_decode_error("bytea invalid hex pair", 17, std::optional<std::string>("\\xzz"), true);
            expect_decode_error("bytea space in hex", 17, std::optional<std::string>("\\x 41"), true);
            expect_decode_error("bytea longer odd hex", 17, std::optional<std::string>("\\x414"), true);
        }

        expect_decode_simple("numeric is text", 1700, std::optional<std::string>("12.3400"), true, DecodedValue::Kind::text, "12.3400");
        expect_decode_simple("money is text", 790, std::optional<std::string>("1,234.00"), true, DecodedValue::Kind::text, "1,234.00");
        expect_decode_simple("json is text", 114, std::optional<std::string>("{\"a\":1}"), true, DecodedValue::Kind::text, "{\"a\":1}");
        expect_decode_simple("jsonb is text", 3802, std::optional<std::string>("[1,2]"), true, DecodedValue::Kind::text, "[1,2]");
        expect_decode_simple(
            "uuid is text", 2950, std::optional<std::string>("123e4567-e89b-12d3-a456-426614174000"), true, DecodedValue::Kind::text,
            "123e4567-e89b-12d3-a456-426614174000");
        expect_decode_simple("text type", 25, std::optional<std::string>("hello"), true, DecodedValue::Kind::text, "hello");
        expect_decode_simple("date is text", 1082, std::optional<std::string>("2026-01-02"), true, DecodedValue::Kind::text, "2026-01-02");
        expect_decode_simple("array is text", 1007, std::optional<std::string>("{1,2}"), true, DecodedValue::Kind::text, "{1,2}");
        expect_decode_simple("unknown oid is text", 999999, std::optional<std::string>("raw"), true, DecodedValue::Kind::text, "raw");
        expect_decode_simple("char is text", 18, std::optional<std::string>("a"), true, DecodedValue::Kind::text, "a");
    }
} // namespace

int main()
{
    test_append_encoders();
    test_next_frame();
    test_client_encoders();
    test_auth_parsing();
    test_md5_password();
    test_scram_vectors();
    test_scram_errors();
    test_status_messages();
    test_error_fields();
    test_row_description();
    test_parameter_description();
    test_data_row();
    test_command_complete();
    test_type_names();
    test_decode_text_value();

    if (g_failures != 0)
    {
        std::fprintf(stderr, "%d assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("sql_postgres_protocol_test passed\n");
    return 0;
}
