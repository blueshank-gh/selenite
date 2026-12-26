#include "selenite_sql_postgres_protocol.hpp"

#include "selenite_sql_crypto.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace selenite::sql_postgres_protocol
{
    namespace
    {
        constexpr std::uint32_t k_max_scram_iterations = 10000000;

        bool read_i16(const std::string& data, std::size_t& pos, std::int16_t& out, const char* what, std::string& error)
        {
            if (pos > data.size() || data.size() - pos < 2)
            {
                error = std::string("truncated ") + what;
                return false;
            }
            const auto* bytes = reinterpret_cast<const unsigned char*>(data.data() + pos);
            const std::uint16_t value = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[0]) << 8) | bytes[1]);
            out = static_cast<std::int16_t>(value);
            pos += 2;
            return true;
        }

        bool read_i32(const std::string& data, std::size_t& pos, std::int32_t& out, const char* what, std::string& error)
        {
            if (pos > data.size() || data.size() - pos < 4)
            {
                error = std::string("truncated ") + what;
                return false;
            }
            const auto* bytes = reinterpret_cast<const unsigned char*>(data.data() + pos);
            const std::uint32_t value = (static_cast<std::uint32_t>(bytes[0]) << 24) | (static_cast<std::uint32_t>(bytes[1]) << 16)
                | (static_cast<std::uint32_t>(bytes[2]) << 8) | static_cast<std::uint32_t>(bytes[3]);
            out = static_cast<std::int32_t>(value);
            pos += 4;
            return true;
        }

        bool read_cstring(const std::string& data, std::size_t& pos, std::string& out, const char* what, std::string& error)
        {
            if (pos > data.size())
            {
                error = std::string("truncated ") + what;
                return false;
            }
            const std::size_t end = data.find('\0', pos);
            if (end == std::string::npos)
            {
                error = std::string("unterminated ") + what;
                return false;
            }
            out.assign(data, pos, end - pos);
            pos = end + 1;
            return true;
        }

        void ensure_payload_size(std::size_t payload_size)
        {
            constexpr std::size_t k_max_payload = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()) - 4;
            if (payload_size > k_max_payload)
            {
                throw std::length_error("postgres message payload too large");
            }
        }

        std::int32_t checked_length(std::size_t size)
        {
            if (size > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
            {
                throw std::length_error("postgres field too large");
            }
            return static_cast<std::int32_t>(size);
        }

        void ensure_count(std::size_t count, const char* what)
        {
            if (count > static_cast<std::size_t>(std::numeric_limits<std::int16_t>::max()))
            {
                throw std::length_error(std::string("too many ") + what);
            }
        }

        std::string build_typed_message(char type, const std::string& payload)
        {
            ensure_payload_size(payload.size());
            std::string out;
            out.reserve(payload.size() + 5);
            out.push_back(type);
            append_i32(out, static_cast<std::int32_t>(payload.size() + 4));
            out += payload;
            return out;
        }

        std::string build_untyped_message(const std::string& payload)
        {
            ensure_payload_size(payload.size());
            std::string out;
            out.reserve(payload.size() + 4);
            append_i32(out, static_cast<std::int32_t>(payload.size() + 4));
            out += payload;
            return out;
        }

        bool is_digit(char value)
        {
            return value >= '0' && value <= '9';
        }

        int hex_digit(char value)
        {
            if (value >= '0' && value <= '9')
            {
                return value - '0';
            }
            if (value >= 'a' && value <= 'f')
            {
                return value - 'a' + 10;
            }
            if (value >= 'A' && value <= 'F')
            {
                return value - 'A' + 10;
            }
            return -1;
        }

        bool parse_i64_text(const std::string& text, std::int64_t& out)
        {
            if (text.empty())
            {
                return false;
            }
            std::size_t index = 0;
            if (text[0] == '+' || text[0] == '-')
            {
                index = 1;
            }
            if (index == text.size())
            {
                return false;
            }
            for (std::size_t i = index; i < text.size(); ++i)
            {
                if (!is_digit(text[i]))
                {
                    return false;
                }
            }
            const char* first = text.data() + (text[0] == '+' ? 1 : 0);
            const char* last = text.data() + text.size();
            std::int64_t value = 0;
            const auto result = std::from_chars(first, last, value);
            if (result.ec != std::errc() || result.ptr != last)
            {
                return false;
            }
            out = value;
            return true;
        }

        bool parse_f64_text(const std::string& text, double& out)
        {
            if (text.empty())
            {
                return false;
            }
            if (text == "NaN")
            {
                out = std::numeric_limits<double>::quiet_NaN();
                return true;
            }
            if (text == "Infinity")
            {
                out = std::numeric_limits<double>::infinity();
                return true;
            }
            if (text == "-Infinity")
            {
                out = -std::numeric_limits<double>::infinity();
                return true;
            }
            double value = 0.0;
            const char* first = text.data();
            const char* last = text.data() + text.size();
            const auto result = std::from_chars(first, last, value, std::chars_format::general);
            if (result.ec != std::errc() || result.ptr != last || !std::isfinite(value))
            {
                return false;
            }
            out = value;
            return true;
        }

        struct ScramAttribute
        {
            char key = 0;
            std::string value;
        };

        bool parse_scram_attributes(const std::string& message, std::vector<ScramAttribute>& out, std::string& error)
        {
            out.clear();
            if (message.empty())
            {
                error = "empty SCRAM attribute list";
                return false;
            }
            std::size_t pos = 0;
            while (true)
            {
                const std::size_t comma = message.find(',', pos);
                const std::size_t end = comma == std::string::npos ? message.size() : comma;
                if (end == pos)
                {
                    error = "empty SCRAM attribute";
                    return false;
                }
                if (end - pos < 2 || message[pos + 1] != '=')
                {
                    error = "malformed SCRAM attribute";
                    return false;
                }
                const char key = message[pos];
                if (!((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')))
                {
                    error = "invalid SCRAM attribute name";
                    return false;
                }
                for (const ScramAttribute& existing : out)
                {
                    if (existing.key == key)
                    {
                        error = "duplicate SCRAM attribute";
                        return false;
                    }
                }
                ScramAttribute attribute;
                attribute.key = key;
                attribute.value = message.substr(pos + 2, end - pos - 2);
                out.push_back(std::move(attribute));
                if (comma == std::string::npos)
                {
                    break;
                }
                pos = comma + 1;
            }
            return true;
        }

        const ScramAttribute* find_scram_attribute(const std::vector<ScramAttribute>& attributes, char key)
        {
            for (const ScramAttribute& attribute : attributes)
            {
                if (attribute.key == key)
                {
                    return &attribute;
                }
            }
            return nullptr;
        }

        bool parse_scram_iterations(const std::string& text, std::uint32_t& out)
        {
            if (text.empty())
            {
                return false;
            }
            std::uint64_t value = 0;
            for (const char character : text)
            {
                if (!is_digit(character))
                {
                    return false;
                }
                value = value * 10u + static_cast<std::uint64_t>(character - '0');
                if (value > k_max_scram_iterations)
                {
                    return false;
                }
            }
            if (value < 1)
            {
                return false;
            }
            out = static_cast<std::uint32_t>(value);
            return true;
        }

        std::array<unsigned char, 32> hmac_text(const unsigned char* key, std::size_t key_length, std::string_view text)
        {
            return sql_crypto::hmac_sha256(key, key_length, reinterpret_cast<const unsigned char*>(text.data()), text.size());
        }

        void assign_error_field(ErrorFields& out, char code, const std::string& value)
        {
            switch (code)
            {
                case 'S':
                    out.severity = value;
                    break;
                case 'V':
                    out.severity_nonlocalized = value;
                    break;
                case 'C':
                    out.sqlstate = value;
                    break;
                case 'M':
                    out.message = value;
                    break;
                case 'D':
                    out.detail = value;
                    break;
                case 'H':
                    out.hint = value;
                    break;
                case 'P':
                    out.position = value;
                    break;
                case 'p':
                    out.internal_position = value;
                    break;
                case 'q':
                    out.internal_query = value;
                    break;
                case 'W':
                    out.where = value;
                    break;
                case 's':
                    out.schema = value;
                    break;
                case 't':
                    out.table = value;
                    break;
                case 'c':
                    out.column = value;
                    break;
                case 'd':
                    out.data_type = value;
                    break;
                case 'n':
                    out.constraint = value;
                    break;
                case 'F':
                    out.file = value;
                    break;
                case 'L':
                    out.line = value;
                    break;
                case 'R':
                    out.routine = value;
                    break;
                default:
                    break;
            }
        }

        bool parse_field_list(const std::string& body, ErrorFields& out, std::string& error)
        {
            error.clear();
            ErrorFields parsed;
            std::size_t pos = 0;
            while (true)
            {
                if (pos >= body.size())
                {
                    error = "missing error field terminator";
                    return false;
                }
                const char code = body[pos];
                ++pos;
                if (code == '\0')
                {
                    break;
                }
                std::string value;
                if (!read_cstring(body, pos, value, "error field value", error))
                {
                    return false;
                }
                assign_error_field(parsed, code, value);
            }
            if (pos != body.size())
            {
                error = "trailing data after error field terminator";
                return false;
            }
            out = std::move(parsed);
            return true;
        }

        bool is_ascii_space(char value)
        {
            return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\v' || value == '\f';
        }
    } // namespace

    FrameStatus next_frame(const char*& cursor, std::size_t& remaining, std::size_t max_message_bytes, Frame& out, std::string& error)
    {
        error.clear();
        if (remaining < 5)
        {
            return FrameStatus::need_more;
        }
        if (cursor == nullptr)
        {
            error = "null frame buffer";
            return FrameStatus::error;
        }
        const auto* header = reinterpret_cast<const unsigned char*>(cursor);
        const std::uint32_t raw_length = (static_cast<std::uint32_t>(header[1]) << 24) | (static_cast<std::uint32_t>(header[2]) << 16)
            | (static_cast<std::uint32_t>(header[3]) << 8) | static_cast<std::uint32_t>(header[4]);
        const std::int32_t length = static_cast<std::int32_t>(raw_length);
        if (length < 4)
        {
            error = "invalid frame length below 4";
            return FrameStatus::error;
        }
        if (static_cast<std::size_t>(length) > max_message_bytes)
        {
            error = "frame exceeds maximum message size";
            return FrameStatus::error;
        }
        const std::uint64_t total = static_cast<std::uint64_t>(length) + 1u;
        if (total > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        {
            error = "frame length overflow";
            return FrameStatus::error;
        }
        const std::size_t frame_size = static_cast<std::size_t>(total);
        if (frame_size > remaining)
        {
            return FrameStatus::need_more;
        }
        Frame frame;
        frame.type = cursor[0];
        frame.body.assign(cursor + 5, static_cast<std::size_t>(length - 4));
        out = std::move(frame);
        cursor += frame_size;
        remaining -= frame_size;
        return FrameStatus::message;
    }

    void append_i16(std::string& out, std::int16_t value)
    {
        const auto raw = static_cast<std::uint16_t>(value);
        out.push_back(static_cast<char>((raw >> 8) & 0xFFu));
        out.push_back(static_cast<char>(raw & 0xFFu));
    }

    void append_i32(std::string& out, std::int32_t value)
    {
        const auto raw = static_cast<std::uint32_t>(value);
        out.push_back(static_cast<char>((raw >> 24) & 0xFFu));
        out.push_back(static_cast<char>((raw >> 16) & 0xFFu));
        out.push_back(static_cast<char>((raw >> 8) & 0xFFu));
        out.push_back(static_cast<char>(raw & 0xFFu));
    }

    void append_cstring(std::string& out, const std::string& value)
    {
        out += value;
        out.push_back('\0');
    }

    std::string build_ssl_request()
    {
        std::string payload;
        append_i32(payload, k_ssl_request_code);
        return build_untyped_message(payload);
    }

    std::string build_startup_message(const std::string& user, const std::string& database, const std::string& application_name)
    {
        std::string payload;
        append_i32(payload, k_protocol_version_3);
        append_cstring(payload, "user");
        append_cstring(payload, user);
        append_cstring(payload, "database");
        append_cstring(payload, database);
        append_cstring(payload, "application_name");
        append_cstring(payload, application_name);
        payload.push_back('\0');
        return build_untyped_message(payload);
    }

    std::string build_password_message(const std::string& password)
    {
        std::string payload;
        append_cstring(payload, password);
        return build_typed_message('p', payload);
    }

    std::string build_sasl_initial_response(const std::string& mechanism, const std::string& data)
    {
        std::string payload;
        append_cstring(payload, mechanism);
        append_i32(payload, checked_length(data.size()));
        payload += data;
        return build_typed_message('p', payload);
    }

    std::string build_sasl_response(const std::string& data)
    {
        return build_typed_message('p', data);
    }

    std::string build_query(const std::string& sql)
    {
        std::string payload;
        append_cstring(payload, sql);
        return build_typed_message('Q', payload);
    }

    std::string build_parse(const std::string& statement, const std::string& sql, const std::vector<std::int32_t>& param_oids)
    {
        ensure_count(param_oids.size(), "parameter type oids");
        std::string payload;
        append_cstring(payload, statement);
        append_cstring(payload, sql);
        append_i16(payload, static_cast<std::int16_t>(param_oids.size()));
        for (const std::int32_t oid : param_oids)
        {
            append_i32(payload, oid);
        }
        return build_typed_message('P', payload);
    }

    std::string build_bind(
        const std::string& portal, const std::string& statement, const std::vector<std::string>& params,
        const std::vector<std::int16_t>& result_formats)
    {
        ensure_count(params.size(), "bind parameters");
        ensure_count(result_formats.size(), "result formats");
        std::string payload;
        append_cstring(payload, portal);
        append_cstring(payload, statement);
        append_i16(payload, 0);
        append_i16(payload, static_cast<std::int16_t>(params.size()));
        for (const std::string& param : params)
        {
            append_i32(payload, checked_length(param.size()));
            payload += param;
        }
        append_i16(payload, static_cast<std::int16_t>(result_formats.size()));
        for (const std::int16_t format : result_formats)
        {
            append_i16(payload, format);
        }
        return build_typed_message('B', payload);
    }

    std::string build_describe(char target, const std::string& name)
    {
        std::string payload;
        payload.push_back(target);
        append_cstring(payload, name);
        return build_typed_message('D', payload);
    }

    std::string build_execute(const std::string& portal, std::int32_t max_rows)
    {
        std::string payload;
        append_cstring(payload, portal);
        append_i32(payload, max_rows);
        return build_typed_message('E', payload);
    }

    std::string build_close(char target, const std::string& name)
    {
        std::string payload;
        payload.push_back(target);
        append_cstring(payload, name);
        return build_typed_message('C', payload);
    }

    std::string build_sync()
    {
        return build_typed_message('S', std::string());
    }

    std::string build_terminate()
    {
        return build_typed_message('X', std::string());
    }

    bool parse_auth_message(const std::string& body, AuthMessage& out, std::string& error)
    {
        error.clear();
        std::size_t pos = 0;
        AuthMessage parsed;
        if (!read_i32(body, pos, parsed.code, "authentication code", error))
        {
            return false;
        }
        parsed.data.assign(body, pos, body.size() - pos);
        out = std::move(parsed);
        return true;
    }

    bool parse_auth_md5_salt(const std::string& data, std::array<unsigned char, 4>& salt, std::string& error)
    {
        error.clear();
        if (data.size() != 4)
        {
            error = "invalid MD5 salt length";
            return false;
        }
        for (std::size_t i = 0; i < 4; ++i)
        {
            salt[i] = static_cast<unsigned char>(data[i]);
        }
        return true;
    }

    bool parse_auth_sasl_mechanisms(const std::string& data, std::vector<std::string>& mechanisms, std::string& error)
    {
        error.clear();
        std::vector<std::string> parsed;
        std::size_t pos = 0;
        bool terminated = false;
        while (pos < data.size())
        {
            std::string mechanism;
            if (!read_cstring(data, pos, mechanism, "SASL mechanism", error))
            {
                return false;
            }
            if (mechanism.empty())
            {
                terminated = true;
                break;
            }
            parsed.push_back(std::move(mechanism));
        }
        if (!terminated)
        {
            error = "missing SASL mechanism list terminator";
            return false;
        }
        if (pos != data.size())
        {
            error = "trailing data after SASL mechanism terminator";
            return false;
        }
        mechanisms = std::move(parsed);
        return true;
    }

    std::string md5_password(const std::string& password, const std::string& username, const std::array<unsigned char, 4>& salt)
    {
        std::string first_input;
        first_input.reserve(password.size() + username.size());
        first_input += password;
        first_input += username;
        const std::string first_hash = sql_crypto::md5_hex(reinterpret_cast<const unsigned char*>(first_input.data()), first_input.size());
        std::string second_input;
        second_input.reserve(first_hash.size() + salt.size());
        second_input += first_hash;
        second_input.append(reinterpret_cast<const char*>(salt.data()), salt.size());
        const std::string second_hash = sql_crypto::md5_hex(reinterpret_cast<const unsigned char*>(second_input.data()), second_input.size());
        return "md5" + second_hash;
    }

    bool ScramSha256Client::begin(const std::string& password, const std::string& nonce, std::string& client_first_message, std::string& error)
    {
        error.clear();
        clear();
        if (nonce.empty())
        {
            error = "empty SCRAM client nonce";
            return false;
        }
        for (const char character : nonce)
        {
            const auto value = static_cast<unsigned char>(character);
            if (value < 0x21 || value > 0x7E || character == ',')
            {
                error = "invalid SCRAM client nonce character";
                return false;
            }
        }
        password_ = password;
        nonce_ = nonce;
        client_first_bare_ = "n=,r=" + nonce;
        client_first_message = "n,," + client_first_bare_;
        begun_ = true;
        return true;
    }

    bool ScramSha256Client::handle_server_first(const std::string& server_first, std::string& client_final_message, std::string& error)
    {
        error.clear();
        if (!begun_ || server_first_done_)
        {
            error = "SCRAM client is not awaiting server-first message";
            return false;
        }
        std::vector<ScramAttribute> attributes;
        if (!parse_scram_attributes(server_first, attributes, error))
        {
            return false;
        }
        for (const ScramAttribute& attribute : attributes)
        {
            if (attribute.key != 'r' && attribute.key != 's' && attribute.key != 'i')
            {
                error = "unexpected SCRAM server-first attribute";
                return false;
            }
        }
        const ScramAttribute* nonce_attr = find_scram_attribute(attributes, 'r');
        const ScramAttribute* salt_attr = find_scram_attribute(attributes, 's');
        const ScramAttribute* iterations_attr = find_scram_attribute(attributes, 'i');
        if (nonce_attr == nullptr || salt_attr == nullptr || iterations_attr == nullptr)
        {
            error = "missing SCRAM server-first attribute";
            return false;
        }
        if (nonce_attr->value.empty())
        {
            error = "missing SCRAM server nonce";
            return false;
        }
        if (nonce_attr->value.size() <= nonce_.size() || nonce_attr->value.compare(0, nonce_.size(), nonce_) != 0)
        {
            error = "SCRAM server nonce mismatch";
            return false;
        }
        if (salt_attr->value.empty())
        {
            error = "missing SCRAM salt";
            return false;
        }
        std::string salt_text;
        if (!sql_crypto::base64_decode(salt_attr->value, salt_text))
        {
            error = "invalid SCRAM salt encoding";
            return false;
        }
        if (salt_text.empty())
        {
            error = "empty SCRAM salt";
            return false;
        }
        std::uint32_t iterations = 0;
        if (!parse_scram_iterations(iterations_attr->value, iterations))
        {
            error = "invalid SCRAM iteration count";
            return false;
        }
        const std::vector<unsigned char> salt(salt_text.begin(), salt_text.end());
        std::array<unsigned char, 32> salted = sql_crypto::pbkdf2_hmac_sha256(password_, salt, iterations);
        std::array<unsigned char, 32> client_key = hmac_text(salted.data(), salted.size(), "Client Key");
        std::array<unsigned char, 32> stored_key = sql_crypto::sha256(client_key.data(), client_key.size());
        const std::string client_final_without_proof = "c=biws,r=" + nonce_attr->value;
        std::string auth_message;
        auth_message.reserve(client_first_bare_.size() + server_first.size() + client_final_without_proof.size() + 2);
        auth_message += client_first_bare_;
        auth_message.push_back(',');
        auth_message += server_first;
        auth_message.push_back(',');
        auth_message += client_final_without_proof;
        std::array<unsigned char, 32> client_signature = hmac_text(stored_key.data(), stored_key.size(), auth_message);
        std::array<unsigned char, 32> proof{};
        for (std::size_t i = 0; i < proof.size(); ++i)
        {
            proof[i] = static_cast<unsigned char>(client_key[i] ^ client_signature[i]);
        }
        std::array<unsigned char, 32> server_key = hmac_text(salted.data(), salted.size(), "Server Key");
        std::array<unsigned char, 32> server_signature = hmac_text(server_key.data(), server_key.size(), auth_message);

        salted_password_ = salted;
        expected_server_signature_.assign(reinterpret_cast<const char*>(server_signature.data()), server_signature.size());
        server_first_done_ = true;
        client_final_message = client_final_without_proof + ",p=" + sql_crypto::base64_encode(proof.data(), proof.size());

        sql_crypto::secure_zero(salted.data(), salted.size());
        sql_crypto::secure_zero(client_key.data(), client_key.size());
        sql_crypto::secure_zero(stored_key.data(), stored_key.size());
        sql_crypto::secure_zero(client_signature.data(), client_signature.size());
        sql_crypto::secure_zero(proof.data(), proof.size());
        sql_crypto::secure_zero(server_key.data(), server_key.size());
        sql_crypto::secure_zero(server_signature.data(), server_signature.size());
        return true;
    }

    bool ScramSha256Client::verify_server_final(const std::string& server_final, std::string& error)
    {
        error.clear();
        if (!begun_ || !server_first_done_ || expected_server_signature_.size() != 32)
        {
            error = "SCRAM server-first message not processed";
            return false;
        }
        std::vector<ScramAttribute> attributes;
        if (!parse_scram_attributes(server_final, attributes, error))
        {
            return false;
        }
        if (attributes.size() != 1)
        {
            error = "unexpected SCRAM server-final attribute count";
            return false;
        }
        const ScramAttribute& attribute = attributes.front();
        if (attribute.key == 'e')
        {
            error = "SCRAM server error: " + attribute.value;
            return false;
        }
        if (attribute.key != 'v')
        {
            error = "missing SCRAM server signature";
            return false;
        }
        if (attribute.value.empty())
        {
            error = "empty SCRAM server signature";
            return false;
        }
        std::string decoded;
        if (!sql_crypto::base64_decode(attribute.value, decoded))
        {
            error = "invalid SCRAM server signature encoding";
            return false;
        }
        if (decoded.size() != expected_server_signature_.size())
        {
            error = "invalid SCRAM server signature length";
            return false;
        }
        if (!sql_crypto::constant_time_equals(
                reinterpret_cast<const unsigned char*>(decoded.data()), reinterpret_cast<const unsigned char*>(expected_server_signature_.data()),
                decoded.size()))
        {
            error = "SCRAM server signature mismatch";
            return false;
        }
        return true;
    }

    void ScramSha256Client::clear()
    {
        if (!password_.empty())
        {
            sql_crypto::secure_zero(password_.data(), password_.size());
        }
        password_.clear();
        if (!nonce_.empty())
        {
            sql_crypto::secure_zero(nonce_.data(), nonce_.size());
        }
        nonce_.clear();
        if (!client_first_bare_.empty())
        {
            sql_crypto::secure_zero(client_first_bare_.data(), client_first_bare_.size());
        }
        client_first_bare_.clear();
        if (!expected_server_signature_.empty())
        {
            sql_crypto::secure_zero(expected_server_signature_.data(), expected_server_signature_.size());
        }
        expected_server_signature_.clear();
        sql_crypto::secure_zero(salted_password_.data(), salted_password_.size());
        salted_password_.fill(0);
        begun_ = false;
        server_first_done_ = false;
    }

    bool parse_parameter_status(const std::string& body, std::string& name, std::string& value, std::string& error)
    {
        error.clear();
        std::size_t pos = 0;
        std::string parsed_name;
        std::string parsed_value;
        if (!read_cstring(body, pos, parsed_name, "parameter status name", error))
        {
            return false;
        }
        if (!read_cstring(body, pos, parsed_value, "parameter status value", error))
        {
            return false;
        }
        if (pos != body.size())
        {
            error = "trailing data in parameter status message";
            return false;
        }
        name = std::move(parsed_name);
        value = std::move(parsed_value);
        return true;
    }

    bool parse_backend_key_data(const std::string& body, std::int32_t& pid, std::int32_t& secret, std::string& error)
    {
        error.clear();
        if (body.size() != 8)
        {
            error = "invalid backend key data length";
            return false;
        }
        std::size_t pos = 0;
        std::int32_t parsed_pid = 0;
        std::int32_t parsed_secret = 0;
        if (!read_i32(body, pos, parsed_pid, "backend pid", error))
        {
            return false;
        }
        if (!read_i32(body, pos, parsed_secret, "backend secret", error))
        {
            return false;
        }
        pid = parsed_pid;
        secret = parsed_secret;
        return true;
    }

    bool parse_ready_for_query(const std::string& body, char& status, std::string& error)
    {
        error.clear();
        if (body.size() != 1)
        {
            error = "invalid ready for query length";
            return false;
        }
        if (body[0] != 'I' && body[0] != 'T' && body[0] != 'E')
        {
            error = "invalid ready for query status";
            return false;
        }
        status = body[0];
        return true;
    }

    bool parse_error_fields(const std::string& body, ErrorFields& out, std::string& error)
    {
        return parse_field_list(body, out, error);
    }

    bool parse_notice_fields(const std::string& body, ErrorFields& out, std::string& error)
    {
        return parse_field_list(body, out, error);
    }

    bool parse_row_description(const std::string& body, std::size_t max_columns, std::vector<Column>& out, std::string& error)
    {
        error.clear();
        std::size_t pos = 0;
        std::int16_t count = 0;
        if (!read_i16(body, pos, count, "row description column count", error))
        {
            return false;
        }
        if (count < 0)
        {
            error = "negative row description column count";
            return false;
        }
        if (static_cast<std::size_t>(count) > max_columns)
        {
            error = "row description column count exceeds maximum";
            return false;
        }
        std::vector<Column> columns;
        columns.reserve(static_cast<std::size_t>(count));
        for (std::int16_t index = 0; index < count; ++index)
        {
            Column column;
            if (!read_cstring(body, pos, column.name, "row description column name", error))
            {
                return false;
            }
            if (!read_i32(body, pos, column.table_id, "row description table id", error)
                || !read_i16(body, pos, column.column_id, "row description column id", error)
                || !read_i32(body, pos, column.type_id, "row description type id", error)
                || !read_i16(body, pos, column.type_size, "row description type size", error)
                || !read_i32(body, pos, column.type_modifier, "row description type modifier", error)
                || !read_i16(body, pos, column.format, "row description format", error))
            {
                return false;
            }
            columns.push_back(std::move(column));
        }
        if (pos != body.size())
        {
            error = "trailing data in row description message";
            return false;
        }
        out = std::move(columns);
        return true;
    }

    bool parse_parameter_description(const std::string& body, std::vector<std::int32_t>& out, std::string& error)
    {
        error.clear();
        std::size_t pos = 0;
        std::int16_t count = 0;
        if (!read_i16(body, pos, count, "parameter description count", error))
        {
            return false;
        }
        if (count < 0)
        {
            error = "negative parameter description count";
            return false;
        }
        std::vector<std::int32_t> oids;
        oids.reserve(static_cast<std::size_t>(count));
        for (std::int16_t index = 0; index < count; ++index)
        {
            std::int32_t oid = 0;
            if (!read_i32(body, pos, oid, "parameter description oid", error))
            {
                return false;
            }
            oids.push_back(oid);
        }
        if (pos != body.size())
        {
            error = "trailing data in parameter description message";
            return false;
        }
        out = std::move(oids);
        return true;
    }

    bool parse_data_row(const std::string& body, std::size_t expected_columns, std::size_t max_row_bytes, Row& out, std::string& error)
    {
        error.clear();
        std::size_t pos = 0;
        std::int16_t count = 0;
        if (!read_i16(body, pos, count, "data row column count", error))
        {
            return false;
        }
        if (count < 0)
        {
            error = "negative data row column count";
            return false;
        }
        if (static_cast<std::size_t>(count) != expected_columns)
        {
            error = "data row column count mismatch";
            return false;
        }
        Row row;
        row.values.reserve(static_cast<std::size_t>(count));
        std::size_t total_bytes = 0;
        for (std::int16_t index = 0; index < count; ++index)
        {
            std::int32_t length = 0;
            if (!read_i32(body, pos, length, "data row value length", error))
            {
                return false;
            }
            if (length == -1)
            {
                row.values.emplace_back(std::nullopt);
                continue;
            }
            if (length < -1)
            {
                error = "invalid data row value length";
                return false;
            }
            const auto byte_count = static_cast<std::size_t>(length);
            if (total_bytes > max_row_bytes || byte_count > max_row_bytes - total_bytes)
            {
                error = "data row exceeds maximum row size";
                return false;
            }
            if (pos > body.size() || body.size() - pos < byte_count)
            {
                error = "truncated data row value";
                return false;
            }
            total_bytes += byte_count;
            row.values.emplace_back(body.substr(pos, byte_count));
            pos += byte_count;
        }
        if (pos != body.size())
        {
            error = "trailing data in data row message";
            return false;
        }
        out = std::move(row);
        return true;
    }

    bool parse_command_complete(const std::string& body, std::string& tag, std::string& error)
    {
        error.clear();
        const std::size_t end = body.find('\0');
        if (end == std::string::npos)
        {
            error = "unterminated command complete tag";
            return false;
        }
        if (end + 1 != body.size())
        {
            error = "trailing data in command complete message";
            return false;
        }
        tag = body.substr(0, end);
        return true;
    }

    const char* type_name(std::int32_t oid)
    {
        switch (oid)
        {
            case 16:
                return "bool";
            case 17:
                return "bytea";
            case 18:
                return "char";
            case 19:
                return "name";
            case 20:
                return "int8";
            case 21:
                return "int2";
            case 23:
                return "int4";
            case 25:
                return "text";
            case 26:
                return "oid";
            case 114:
                return "json";
            case 700:
                return "float4";
            case 701:
                return "float8";
            case 790:
                return "money";
            case 1042:
                return "bpchar";
            case 1043:
                return "varchar";
            case 1082:
                return "date";
            case 1083:
                return "time";
            case 1114:
                return "timestamp";
            case 1184:
                return "timestamptz";
            case 1186:
                return "interval";
            case 1266:
                return "timetz";
            case 1700:
                return "numeric";
            case 2950:
                return "uuid";
            case 3802:
                return "jsonb";
            case 1007:
                return "int4[]";
            case 1009:
                return "text[]";
            case 1016:
                return "int8[]";
            default:
                return nullptr;
        }
    }

    bool decode_text_value(std::int32_t type_id, const std::optional<std::string>& raw, bool decode, DecodedValue& out, std::string& error)
    {
        error.clear();
        out = DecodedValue{};
        if (!raw.has_value())
        {
            out.kind = DecodedValue::Kind::null_value;
            return true;
        }
        if (!decode)
        {
            out.kind = DecodedValue::Kind::text;
            out.text = *raw;
            return true;
        }
        const std::string& input = *raw;
        switch (type_id)
        {
            case 16:
            {
                bool value = false;
                if (input == "t" || input == "true")
                {
                    value = true;
                }
                else if (input == "f" || input == "false")
                {
                    value = false;
                }
                else
                {
                    error = "invalid boolean value";
                    return false;
                }
                out.kind = DecodedValue::Kind::boolean;
                out.boolean = value;
                return true;
            }
            case 20:
            case 21:
            case 23:
            case 26:
            {
                std::int64_t value = 0;
                if (!parse_i64_text(input, value))
                {
                    error = "invalid integer value";
                    return false;
                }
                out.kind = DecodedValue::Kind::integer;
                out.integer = value;
                return true;
            }
            case 700:
            case 701:
            {
                double value = 0.0;
                if (!parse_f64_text(input, value))
                {
                    error = "invalid floating point value";
                    return false;
                }
                out.kind = DecodedValue::Kind::number;
                out.number = value;
                return true;
            }
            case 17:
            {
                if (input.size() >= 2 && input[0] == '\\' && (input[1] == 'x' || input[1] == 'X'))
                {
                    const std::size_t hex_length = input.size() - 2;
                    if ((hex_length % 2) != 0)
                    {
                        error = "odd-length bytea hex value";
                        return false;
                    }
                    std::string bytes;
                    bytes.reserve(hex_length / 2);
                    for (std::size_t i = 2; i < input.size(); i += 2)
                    {
                        const int high = hex_digit(input[i]);
                        const int low = hex_digit(input[i + 1]);
                        if (high < 0 || low < 0)
                        {
                            error = "invalid bytea hex value";
                            return false;
                        }
                        bytes.push_back(static_cast<char>((high << 4) | low));
                    }
                    out.kind = DecodedValue::Kind::bytes;
                    out.text = std::move(bytes);
                    return true;
                }
                out.kind = DecodedValue::Kind::text;
                out.text = input;
                return true;
            }
            default:
            {
                out.kind = DecodedValue::Kind::text;
                out.text = input;
                return true;
            }
        }
    }

    bool parse_command_tag_affected_rows(const std::string& tag, bool& has_affected_rows, std::uint64_t& affected_rows)
    {
        has_affected_rows = false;
        affected_rows = 0;
        std::size_t end = tag.size();
        while (end > 0 && is_ascii_space(tag[end - 1]))
        {
            --end;
        }
        if (end == 0)
        {
            return false;
        }
        std::size_t start = end;
        while (start > 0 && !is_ascii_space(tag[start - 1]))
        {
            --start;
        }
        const std::string token = tag.substr(start, end - start);
        if (token.empty())
        {
            return false;
        }
        std::uint64_t value = 0;
        for (const char character : token)
        {
            if (!is_digit(character))
            {
                return false;
            }
            const auto digit = static_cast<std::uint64_t>(character - '0');
            if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u)
            {
                return false;
            }
            value = value * 10u + digit;
        }
        has_affected_rows = true;
        affected_rows = value;
        return true;
    }
} // namespace selenite::sql_postgres_protocol
