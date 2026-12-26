#include "selenite_sql_internal.hpp"
#include "selenite_sql_client_internal.hpp"
#include "selenite_lua_util.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <new>
#include <string>
#include <utility>

namespace selenite
{
    using namespace lua_util;

    namespace
    {
        constexpr const char* k_sql_null_metatable = "selenite.sql.null";
        constexpr const char* k_sql_bytes_metatable = "selenite.sql.bytes";
        constexpr const char* k_sql_null_registry_key = "selenite.sql.null.value";
        constexpr long long k_lua_exact_integer = 9007199254740992LL;
        constexpr std::size_t k_sql_max_params = 65535;

        struct SqlBytesBox
        {
            std::string data;
        };

        bool lua_number_to_int64(lua_State* L, int index, long long& out)
        {
            if (lua_type(L, index) != LUA_TNUMBER)
            {
                return false;
            }
#if defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            if (lua_isinteger(L, index))
            {
                out = static_cast<long long>(lua_tointeger(L, index));
                return true;
            }
#endif
            const double value = static_cast<double>(lua_tonumber(L, index));
            if (!std::isfinite(value) || value != std::floor(value) || value < -static_cast<double>(k_lua_exact_integer)
                || value > static_cast<double>(k_lua_exact_integer))
            {
                return false;
            }
            out = static_cast<long long>(value);
            return true;
        }

        long clamp_long(long long value)
        {
            if (value < static_cast<long long>(std::numeric_limits<long>::min()))
            {
                return std::numeric_limits<long>::min();
            }
            if (value > static_cast<long long>(std::numeric_limits<long>::max()))
            {
                return std::numeric_limits<long>::max();
            }
            return static_cast<long>(value);
        }

        std::string to_lower_ascii(std::string value)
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

        int hex_value(char ch)
        {
            if (ch >= '0' && ch <= '9')
            {
                return ch - '0';
            }
            if (ch >= 'a' && ch <= 'f')
            {
                return ch - 'a' + 10;
            }
            if (ch >= 'A' && ch <= 'F')
            {
                return ch - 'A' + 10;
            }
            return -1;
        }

        bool percent_decode(const std::string& input, std::string& output)
        {
            output.clear();
            output.reserve(input.size());
            for (std::size_t i = 0; i < input.size(); ++i)
            {
                const char ch = input[i];
                if (ch != '%')
                {
                    output.push_back(ch);
                    continue;
                }
                if (i + 2 >= input.size())
                {
                    return false;
                }
                const int high = hex_value(input[i + 1]);
                const int low = hex_value(input[i + 2]);
                if (high < 0 || low < 0)
                {
                    return false;
                }
                output.push_back(static_cast<char>((high << 4) | low));
                i += 2;
            }
            return true;
        }

        bool is_scheme_char(char ch)
        {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.';
        }

        bool parse_port_text(const std::string& text, int& port)
        {
            if (text.empty() || text.size() > 5)
            {
                return false;
            }
            int value = 0;
            for (char ch : text)
            {
                if (ch < '0' || ch > '9')
                {
                    return false;
                }
                value = value * 10 + (ch - '0');
            }
            if (value < 1 || value > 65535)
            {
                return false;
            }
            port = value;
            return true;
        }

        bool table_classify(lua_State* L, int index, bool& is_options)
        {
            bool has_string = false;
            bool has_integer = false;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                const int key_type = lua_type(L, -2);
                bool ok = false;
                if (key_type == LUA_TNUMBER)
                {
                    long long key = 0;
                    ok = lua_number_to_int64(L, -2, key) && key >= 1;
                    has_integer = has_integer || ok;
                }
                else if (key_type == LUA_TSTRING)
                {
                    ok = true;
                    has_string = true;
                }
                lua_pop(L, 1);
                if (!ok)
                {
                    lua_pop(L, 1);
                    return false;
                }
            }
            if (has_string && has_integer)
            {
                return false;
            }
            is_options = has_string || !has_integer;
            return true;
        }

        bool parse_param_value(lua_State* L, int index, sql_detail::SqlParam& out)
        {
            const int type = lua_type(L, index);
            if (type == LUA_TBOOLEAN)
            {
                out.kind = sql_detail::SqlParam::Kind::boolean;
                out.boolean = lua_toboolean(L, index) != 0;
                return true;
            }
            if (type == LUA_TNUMBER)
            {
#if defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
                if (lua_isinteger(L, index))
                {
                    out.kind = sql_detail::SqlParam::Kind::integer;
                    out.integer = static_cast<std::int64_t>(lua_tointeger(L, index));
                    return true;
                }
#endif
                const double value = static_cast<double>(lua_tonumber(L, index));
                if (std::isfinite(value) && value == std::floor(value) && value >= -static_cast<double>(k_lua_exact_integer)
                    && value <= static_cast<double>(k_lua_exact_integer))
                {
                    out.kind = sql_detail::SqlParam::Kind::integer;
                    out.integer = static_cast<std::int64_t>(value);
                    return true;
                }
                out.kind = sql_detail::SqlParam::Kind::number;
                out.number = value;
                return true;
            }
            if (type == LUA_TSTRING)
            {
                std::size_t length = 0;
                const char* text = lua_tolstring(L, index, &length);
                out.kind = sql_detail::SqlParam::Kind::text;
                out.text.assign(text != nullptr ? text : "", length);
                return true;
            }
            if (type == LUA_TUSERDATA)
            {
                if (sql_is_null(L, index))
                {
                    out.kind = sql_detail::SqlParam::Kind::null_value;
                    return true;
                }
                std::string bytes;
                if (sql_read_bytes(L, index, bytes))
                {
                    out.kind = sql_detail::SqlParam::Kind::bytes;
                    out.text = std::move(bytes);
                    return true;
                }
            }
            return false;
        }

        bool parse_params_table(lua_State* L, int index, std::vector<sql_detail::SqlParam>& out)
        {
            out.clear();
            std::size_t count = 0;
            long long max_key = 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                long long key = 0;
                if (!lua_number_to_int64(L, -2, key) || key < 1)
                {
                    lua_pop(L, 2);
                    return false;
                }
                if (key > max_key)
                {
                    max_key = key;
                }
                ++count;
                lua_pop(L, 1);
            }
            if (max_key != static_cast<long long>(count) || count > k_sql_max_params)
            {
                return false;
            }
            out.reserve(count);
            for (std::size_t i = 1; i <= count; ++i)
            {
                lua_rawgeti(L, index, static_cast<lua_Integer>(i));
                sql_detail::SqlParam param;
                const bool ok = parse_param_value(L, lua_gettop(L), param);
                lua_pop(L, 1);
                if (!ok)
                {
                    return false;
                }
                out.push_back(std::move(param));
            }
            return true;
        }

        bool read_strict_bool_field(lua_State* L, int index, const char* name, bool& present, bool& value)
        {
            lua_getfield(L, index, name);
            bool ok = true;
            present = false;
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TBOOLEAN)
                {
                    ok = false;
                }
                else
                {
                    present = true;
                    value = lua_toboolean(L, -1) != 0;
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        bool read_strict_string_field(lua_State* L, int index, const char* name, bool& present, std::string& value)
        {
            lua_getfield(L, index, name);
            bool ok = true;
            present = false;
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
                    present = true;
                    value.assign(text != nullptr ? text : "", length);
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        bool read_strict_integer_field(lua_State* L, int index, const char* name, bool& present, long long& value)
        {
            lua_getfield(L, index, name);
            bool ok = true;
            present = false;
            if (!lua_isnil(L, -1))
            {
                if (!lua_number_to_int64(L, lua_gettop(L), value))
                {
                    ok = false;
                }
                else
                {
                    present = true;
                }
            }
            lua_pop(L, 1);
            return ok;
        }

        int sql_null_tostring(lua_State* L)
        {
            lua_pushliteral(L, "null");
            return 1;
        }

        int sql_bytes_gc(lua_State* L)
        {
            SqlBytesBox* box = static_cast<SqlBytesBox*>(lua_touserdata(L, 1));
            if (box != nullptr)
            {
                box->~SqlBytesBox();
            }
            return 0;
        }

        int sql_bytes_tostring(lua_State* L)
        {
            SqlBytesBox* box = static_cast<SqlBytesBox*>(lua_touserdata(L, 1));
            const std::string text = "bytes(" + std::to_string(box != nullptr ? box->data.size() : 0) + ")";
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }

        void push_value(lua_State* L, const sql_detail::SqlValue& value)
        {
            switch (value.kind)
            {
                case sql_detail::SqlValueKind::null_value:
                    sql_push_null(L);
                    return;
                case sql_detail::SqlValueKind::boolean:
                    lua_pushboolean(L, value.boolean ? 1 : 0);
                    return;
                case sql_detail::SqlValueKind::integer:
                    if (value.integer >= -k_lua_exact_integer && value.integer <= k_lua_exact_integer)
                    {
                        push_lua_integer(L, static_cast<long long>(value.integer));
                    }
                    else
                    {
                        const std::string text = std::to_string(value.integer);
                        lua_pushlstring(L, text.data(), text.size());
                    }
                    return;
                case sql_detail::SqlValueKind::number:
                    lua_pushnumber(L, static_cast<lua_Number>(value.number));
                    return;
                case sql_detail::SqlValueKind::text:
                case sql_detail::SqlValueKind::bytes:
                    lua_pushlstring(L, value.text.data(), value.text.size());
                    return;
            }
        }

        void push_column(lua_State* L, const sql_detail::SqlColumn& column)
        {
            lua_createtable(L, 0, 10);
            lua_pushlstring(L, column.name.data(), column.name.size());
            lua_setfield(L, -2, "name");
            lua_pushlstring(L, column.type.data(), column.type.size());
            lua_setfield(L, -2, "type");
            if (!column.format.empty())
            {
                lua_pushlstring(L, column.format.data(), column.format.size());
                lua_setfield(L, -2, "format");
            }
            if (column.has_type_id)
            {
                push_lua_integer(L, static_cast<long long>(column.type_id));
                lua_setfield(L, -2, "type_id");
            }
            if (column.has_table_id)
            {
                push_lua_integer(L, static_cast<long long>(column.table_id));
                lua_setfield(L, -2, "table_id");
            }
            if (column.has_column_id)
            {
                push_lua_integer(L, static_cast<long long>(column.column_id));
                lua_setfield(L, -2, "column_id");
            }
            if (!column.table.empty())
            {
                lua_pushlstring(L, column.table.data(), column.table.size());
                lua_setfield(L, -2, "table");
            }
            if (!column.schema.empty())
            {
                lua_pushlstring(L, column.schema.data(), column.schema.size());
                lua_setfield(L, -2, "schema");
            }
            if (column.has_unsigned)
            {
                lua_pushboolean(L, column.unsigned_flag ? 1 : 0);
                lua_setfield(L, -2, "unsigned");
            }
            if (column.has_binary)
            {
                lua_pushboolean(L, column.binary_flag ? 1 : 0);
                lua_setfield(L, -2, "binary");
            }
            if (column.has_decimals)
            {
                push_lua_unsigned(L, column.decimals);
                lua_setfield(L, -2, "decimals");
            }
            if (column.has_length)
            {
                push_lua_unsigned(L, column.length);
                lua_setfield(L, -2, "length");
            }
        }
    } // namespace

    void sql_setup_metatables(lua_State* L)
    {
        if (luaL_newmetatable(L, k_sql_null_metatable) != 0)
        {
            lua_pushcclosure(L, &sql_null_tostring, 0);
            lua_setfield(L, -2, "__tostring");
        }
        lua_pop(L, 1);

        if (luaL_newmetatable(L, k_sql_bytes_metatable) != 0)
        {
            lua_pushcclosure(L, &sql_bytes_gc, 0);
            lua_setfield(L, -2, "__gc");
            lua_pushcclosure(L, &sql_bytes_tostring, 0);
            lua_setfield(L, -2, "__tostring");
        }
        lua_pop(L, 1);
        sql_detail::sql_client_setup_metatables(L);
    }

    void sql_push_null(lua_State* L)
    {
        lua_getfield(L, LUA_REGISTRYINDEX, k_sql_null_registry_key);
        if (lua_type(L, -1) != LUA_TUSERDATA)
        {
            lua_pop(L, 1);
            void* memory = lua_newuserdata(L, 1);
            *static_cast<unsigned char*>(memory) = 0;
            lua_getfield(L, LUA_REGISTRYINDEX, k_sql_null_metatable);
            lua_setmetatable(L, -2);
            lua_pushvalue(L, -1);
            lua_setfield(L, LUA_REGISTRYINDEX, k_sql_null_registry_key);
        }
    }

    bool sql_is_null(lua_State* L, int index)
    {
        if (lua_type(L, index) != LUA_TUSERDATA)
        {
            return false;
        }
        if (lua_getmetatable(L, index) == 0)
        {
            return false;
        }
        lua_getfield(L, LUA_REGISTRYINDEX, k_sql_null_metatable);
        const bool equal = lua_rawequal(L, -1, -2) != 0;
        lua_pop(L, 2);
        return equal;
    }

    bool sql_read_bytes(lua_State* L, int index, std::string& out)
    {
        if (lua_type(L, index) != LUA_TUSERDATA)
        {
            return false;
        }
        if (lua_getmetatable(L, index) == 0)
        {
            return false;
        }
        lua_getfield(L, LUA_REGISTRYINDEX, k_sql_bytes_metatable);
        const bool equal = lua_rawequal(L, -1, -2) != 0;
        lua_pop(L, 2);
        if (!equal)
        {
            return false;
        }
        SqlBytesBox* box = static_cast<SqlBytesBox*>(lua_touserdata(L, index));
        if (box == nullptr)
        {
            return false;
        }
        out = box->data;
        return true;
    }

    int sql_bytes(lua_State* L)
    {
        std::size_t length = 0;
        const char* data = luaL_checklstring(L, 1, &length);
        void* memory = new_userdata_box<SqlBytesBox>(L, &simple_box_luau_dtor<SqlBytesBox>);
        SqlBytesBox* box = new (memory) SqlBytesBox();
        box->data.assign(data != nullptr ? data : "", length);
        lua_getfield(L, LUA_REGISTRYINDEX, k_sql_bytes_metatable);
        lua_setmetatable(L, -2);
        return 1;
    }

    namespace sql_detail
    {
        bool sql_parse_url(const std::string& url, SqlUrlParts& out, std::string& error)
        {
            error.clear();
            out = SqlUrlParts{};
            const std::size_t scheme_sep = url.find("://");
            if (scheme_sep == std::string::npos || scheme_sep == 0)
            {
                error = "missing URL scheme";
                return false;
            }
            std::string scheme = url.substr(0, scheme_sep);
            for (char ch : scheme)
            {
                if (!is_scheme_char(ch))
                {
                    error = "invalid URL scheme";
                    return false;
                }
            }
            out.scheme = to_lower_ascii(scheme);

            const std::size_t rest_start = scheme_sep + 3;
            if (rest_start >= url.size())
            {
                error = "missing URL host";
                return false;
            }
            if (url.find('#', rest_start) != std::string::npos)
            {
                error = "URL fragments are not supported";
                return false;
            }
            const std::size_t query_pos = url.find('?', rest_start);
            const std::string location = query_pos == std::string::npos ? url.substr(rest_start) : url.substr(rest_start, query_pos - rest_start);
            if (query_pos != std::string::npos)
            {
                const std::string query_text = url.substr(query_pos + 1);
                std::size_t start = 0;
                while (start <= query_text.size())
                {
                    const std::size_t amp = query_text.find('&', start);
                    const std::string part = amp == std::string::npos ? query_text.substr(start) : query_text.substr(start, amp - start);
                    if (!part.empty())
                    {
                        const std::size_t eq = part.find('=');
                        const std::string raw_key = eq == std::string::npos ? part : part.substr(0, eq);
                        const std::string raw_value = eq == std::string::npos ? std::string() : part.substr(eq + 1);
                        std::string key;
                        std::string value;
                        if (!percent_decode(raw_key, key) || !percent_decode(raw_value, value) || key.empty())
                        {
                            error = "invalid URL query";
                            return false;
                        }
                        out.query.emplace_back(std::move(key), std::move(value));
                    }
                    if (amp == std::string::npos)
                    {
                        break;
                    }
                    start = amp + 1;
                }
            }

            const std::size_t slash = location.find('/');
            const std::string authority = slash == std::string::npos ? location : location.substr(0, slash);
            const std::string raw_path = slash == std::string::npos ? std::string() : location.substr(slash + 1);
            if (authority.empty())
            {
                error = "missing URL host";
                return false;
            }
            if (raw_path.find('/') != std::string::npos)
            {
                error = "database path has extra separators";
                return false;
            }
            if (!raw_path.empty() && !percent_decode(raw_path, out.path))
            {
                error = "invalid percent escape in database path";
                return false;
            }

            std::string host_port = authority;
            const std::size_t at = authority.find('@');
            if (at != std::string::npos)
            {
                const std::string userinfo = authority.substr(0, at);
                host_port = authority.substr(at + 1);
                if (host_port.find('@') != std::string::npos || userinfo.empty())
                {
                    error = "invalid URL userinfo";
                    return false;
                }
                const std::size_t colon = userinfo.find(':');
                const std::string raw_user = colon == std::string::npos ? userinfo : userinfo.substr(0, colon);
                const std::string raw_password = colon == std::string::npos ? std::string() : userinfo.substr(colon + 1);
                if (!percent_decode(raw_user, out.username) || !percent_decode(raw_password, out.password))
                {
                    error = "invalid percent escape in credentials";
                    return false;
                }
                out.has_username = true;
                out.has_password = colon != std::string::npos;
            }

            if (host_port.empty())
            {
                error = "missing URL host";
                return false;
            }
            std::string port_text;
            bool has_port_separator = false;
            if (host_port.front() == '[')
            {
                const std::size_t close = host_port.find(']');
                if (close == std::string::npos || close == 1)
                {
                    error = "invalid bracketed host";
                    return false;
                }
                out.host = host_port.substr(1, close - 1);
                const std::string tail = host_port.substr(close + 1);
                if (!tail.empty())
                {
                    if (tail.front() != ':')
                    {
                        error = "invalid text after bracketed host";
                        return false;
                    }
                    has_port_separator = true;
                    port_text = tail.substr(1);
                }
            }
            else
            {
                const std::size_t colon = host_port.find(':');
                if (colon != std::string::npos)
                {
                    if (host_port.find(':', colon + 1) != std::string::npos)
                    {
                        error = "IPv6 hosts must be bracketed";
                        return false;
                    }
                    out.host = host_port.substr(0, colon);
                    has_port_separator = true;
                    port_text = host_port.substr(colon + 1);
                }
                else
                {
                    out.host = host_port;
                }
            }
            if (out.host.empty())
            {
                error = "missing URL host";
                return false;
            }
            for (char ch : out.host)
            {
                const unsigned char byte = static_cast<unsigned char>(ch);
                if (byte <= 0x20 || byte == 0x7F)
                {
                    error = "invalid URL host";
                    return false;
                }
            }
            if (has_port_separator)
            {
                if (!parse_port_text(port_text, out.port))
                {
                    error = "invalid URL port";
                    return false;
                }
                out.has_port = true;
            }
            return true;
        }

        bool sql_parse_ssl_mode(const std::string& value, bool postgres_style, SqlSslMode& out)
        {
            const std::string lower = to_lower_ascii(value);
            if (lower == "disable" || lower == "disabled")
            {
                out = SqlSslMode::disable;
                return true;
            }
            if (lower == "prefer" || lower == "preferred")
            {
                out = SqlSslMode::prefer;
                return true;
            }
            if (lower == "require" || lower == "required")
            {
                out = SqlSslMode::require;
                return true;
            }
            if (postgres_style && (lower == "verify-full" || lower == "verify_full"))
            {
                out = SqlSslMode::require;
                return true;
            }
            return false;
        }

        const char* sql_ssl_mode_name(SqlSslMode mode)
        {
            switch (mode)
            {
                case SqlSslMode::disable:
                    return "disable";
                case SqlSslMode::prefer:
                    return "prefer";
                case SqlSslMode::require:
                    return "require";
            }
            return "prefer";
        }

        bool sql_parse_options_table(lua_State* L, int options_index, long default_timeout_ms, SqlQueryOptions& out)
        {
            out.timeout_ms = default_timeout_ms;
            out.row_mode_named = true;
            out.decode = true;
            out.has_max_rows = false;
            out.max_rows = 0;
            out.has_max_result_bytes = false;
            out.max_result_bytes = 0;
            out.on_response_ref = LUA_NOREF;
            out.on_error_ref = LUA_NOREF;
            if (options_index <= 0 || lua_isnoneornil(L, options_index))
            {
                return true;
            }
            if (!lua_istable(L, options_index))
            {
                return false;
            }
            bool present = false;
            long long integer_value = 0;
            if (!read_strict_integer_field(L, options_index, "timeout_ms", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                out.timeout_ms = clamp_long(integer_value);
                if (out.timeout_ms < 0)
                {
                    out.timeout_ms = 0;
                }
            }
            std::string text_value;
            if (!read_strict_string_field(L, options_index, "row_mode", present, text_value))
            {
                return false;
            }
            if (present)
            {
                if (text_value == "named")
                {
                    out.row_mode_named = true;
                }
                else if (text_value == "array")
                {
                    out.row_mode_named = false;
                }
                else
                {
                    return false;
                }
            }
            bool bool_value = false;
            if (!read_strict_bool_field(L, options_index, "decode", present, bool_value))
            {
                return false;
            }
            if (present)
            {
                out.decode = bool_value;
            }
            if (!read_strict_integer_field(L, options_index, "max_rows", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                if (integer_value <= 0)
                {
                    return false;
                }
                out.has_max_rows = true;
                out.max_rows = static_cast<std::uint64_t>(integer_value);
            }
            if (!read_strict_integer_field(L, options_index, "max_result_bytes", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                if (integer_value <= 0)
                {
                    return false;
                }
                out.has_max_result_bytes = true;
                out.max_result_bytes = static_cast<std::uint64_t>(integer_value);
            }
            out.on_response_ref = take_handler(L, options_index, "on_response");
            out.on_error_ref = take_handler(L, options_index, "on_error");
            return true;
        }

        bool sql_parse_lifecycle_options(
            lua_State* L, int options_index, long default_timeout_ms, long& timeout_ms, int& on_response_ref, int& on_error_ref)
        {
            timeout_ms = default_timeout_ms;
            on_response_ref = LUA_NOREF;
            on_error_ref = LUA_NOREF;
            if (options_index <= 0 || lua_isnoneornil(L, options_index))
            {
                return true;
            }
            if (!lua_istable(L, options_index))
            {
                return false;
            }
            bool present = false;
            long long integer_value = 0;
            if (!read_strict_integer_field(L, options_index, "timeout_ms", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                timeout_ms = clamp_long(integer_value);
                if (timeout_ms < 0)
                {
                    timeout_ms = 0;
                }
            }
            on_response_ref = take_handler(L, options_index, "on_response");
            on_error_ref = take_handler(L, options_index, "on_error");
            return true;
        }

        void sql_release_query_refs(lua_State* L, SqlQueryOptions& options)
        {
            unref_ref(L, options.on_response_ref);
            unref_ref(L, options.on_error_ref);
        }

        bool sql_parse_query_args(
            lua_State* L, int first_optional_index, long default_timeout_ms, std::vector<SqlParam>& params, SqlQueryOptions& options,
            bool& has_params)
        {
            params.clear();
            options = SqlQueryOptions{};
            options.timeout_ms = default_timeout_ms;
            has_params = false;
            const int top = lua_gettop(L);
            const int count = top >= first_optional_index ? top - first_optional_index + 1 : 0;
            if (count > 2)
            {
                return false;
            }
            int params_index = 0;
            int options_index = 0;
            if (count == 2)
            {
                if (!lua_isnil(L, first_optional_index + 1))
                {
                    if (!lua_istable(L, first_optional_index + 1))
                    {
                        return false;
                    }
                    options_index = first_optional_index + 1;
                }
                if (!lua_isnil(L, first_optional_index))
                {
                    if (!lua_istable(L, first_optional_index))
                    {
                        return false;
                    }
                    params_index = first_optional_index;
                }
            }
            else if (count == 1 && !lua_isnil(L, first_optional_index))
            {
                if (!lua_istable(L, first_optional_index))
                {
                    return false;
                }
                bool is_options = false;
                if (!table_classify(L, first_optional_index, is_options))
                {
                    return false;
                }
                if (is_options)
                {
                    options_index = first_optional_index;
                }
                else
                {
                    params_index = first_optional_index;
                }
            }
            if (params_index != 0 && !parse_params_table(L, params_index, params))
            {
                return false;
            }
            has_params = !params.empty();
            if (options_index != 0)
            {
                if (!sql_parse_options_table(L, options_index, default_timeout_ms, options))
                {
                    sql_release_query_refs(L, options);
                    return false;
                }
            }
            return true;
        }

        bool sql_read_common_client_options(lua_State* L, int options_index, SqlClientOptions& out)
        {
            if (options_index <= 0 || lua_isnoneornil(L, options_index))
            {
                return true;
            }
            if (!lua_istable(L, options_index))
            {
                return false;
            }
            bool present = false;
            std::string text_value;
            if (!read_strict_string_field(L, options_index, "username", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.has_username = true;
                out.username = text_value;
            }
            if (!read_strict_string_field(L, options_index, "password", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.has_password = true;
                out.password = text_value;
            }
            if (!read_strict_string_field(L, options_index, "database", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.has_database = true;
                out.database = text_value;
            }
            if (!read_strict_string_field(L, options_index, "ssl_mode", present, text_value))
            {
                return false;
            }
            if (present)
            {
                SqlSslMode mode = out.ssl_mode;
                if (!sql_parse_ssl_mode(text_value, false, mode))
                {
                    return false;
                }
                out.ssl_mode = mode;
            }
            bool bool_value = false;
            if (!read_strict_bool_field(L, options_index, "verify_tls", present, bool_value))
            {
                return false;
            }
            if (present)
            {
                out.verify_tls = bool_value;
            }
            if (!read_strict_string_field(L, options_index, "server_name", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.server_name = text_value;
            }
            if (!read_strict_string_field(L, options_index, "ca_pem", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.ca_pem = text_value;
            }
            if (!read_strict_string_field(L, options_index, "cert_pem", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.cert_pem = text_value;
            }
            if (!read_strict_string_field(L, options_index, "key_pem", present, text_value))
            {
                return false;
            }
            if (present)
            {
                out.key_pem = text_value;
            }
            if (!read_strict_bool_field(L, options_index, "multi_statements", present, bool_value))
            {
                return false;
            }
            if (present)
            {
                out.multi_statements = bool_value;
            }
            long long integer_value = 0;
            if (!read_strict_integer_field(L, options_index, "connect_timeout_ms", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                out.connect_timeout_ms = clamp_long(integer_value);
                if (out.connect_timeout_ms < 0)
                {
                    out.connect_timeout_ms = 0;
                }
            }
            if (!read_strict_integer_field(L, options_index, "command_timeout_ms", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                out.command_timeout_ms = clamp_long(integer_value);
                if (out.command_timeout_ms < 0)
                {
                    out.command_timeout_ms = 0;
                }
            }
            if (!read_strict_bool_field(L, options_index, "reconnect", present, bool_value))
            {
                return false;
            }
            if (present)
            {
                out.reconnect = bool_value;
            }
            if (!read_strict_integer_field(L, options_index, "reconnect_delay_ms", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                out.reconnect_delay_ms = clamp_long(integer_value);
                if (out.reconnect_delay_ms <= 0)
                {
                    out.reconnect_delay_ms = 1;
                }
            }
            if (!read_strict_integer_field(L, options_index, "max_reconnect_attempts", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                out.max_reconnect_attempts = clamp_long(integer_value);
                if (out.max_reconnect_attempts <= 0)
                {
                    out.max_reconnect_attempts = 0;
                }
            }
            if (!read_strict_integer_field(L, options_index, "reconnect_jitter_ms", present, integer_value))
            {
                return false;
            }
            if (present)
            {
                out.reconnect_jitter_ms = clamp_long(integer_value);
                if (out.reconnect_jitter_ms <= 0)
                {
                    out.reconnect_jitter_ms = 0;
                }
            }
            const auto read_limit = [&](const char* name, std::size_t& target, std::size_t fallback) -> bool {
                long long value = 0;
                if (!read_strict_integer_field(L, options_index, name, present, value))
                {
                    return false;
                }
                if (!present)
                {
                    return true;
                }
                if (value <= 0 || static_cast<unsigned long long>(value) > static_cast<unsigned long long>(std::numeric_limits<std::size_t>::max()))
                {
                    if (value <= 0)
                    {
                        target = fallback;
                        return true;
                    }
                    return false;
                }
                target = static_cast<std::size_t>(value);
                return true;
            };
            if (!read_limit("max_packet_bytes", out.max_packet_bytes, k_sql_default_max_packet_bytes))
            {
                return false;
            }
            if (!read_limit("max_result_bytes", out.max_result_bytes, k_sql_default_max_result_bytes))
            {
                return false;
            }
            if (!read_limit("max_rows", out.max_rows, k_sql_default_max_rows))
            {
                return false;
            }
            if (!read_limit("max_columns", out.max_columns, k_sql_default_max_columns))
            {
                return false;
            }
            return true;
        }

        std::string sql_validate_tls(const SqlClientOptions& options)
        {
            if (options.ssl_mode == SqlSslMode::disable && (!options.ca_pem.empty() || !options.cert_pem.empty() || !options.key_pem.empty()))
            {
                return "tls_config";
            }
            if (options.cert_pem.empty() != options.key_pem.empty())
            {
                return "tls_config";
            }
            return {};
        }

        void sql_push_error(lua_State* L, const SqlError& error, std::uint64_t handle)
        {
            lua_createtable(L, 0, 10);
            const std::string& code = error.code.empty() ? std::string("internal") : error.code;
            lua_pushlstring(L, code.data(), code.size());
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, error.message.data(), error.message.size());
            lua_setfield(L, -2, "message");
            lua_pushliteral(L, "sql");
            lua_setfield(L, -2, "module");
            push_lua_unsigned(L, handle);
            lua_setfield(L, -2, "handle");
            const auto set_text = [&](const char* name, const std::string& value) {
                if (!value.empty())
                {
                    lua_pushlstring(L, value.data(), value.size());
                    lua_setfield(L, -2, name);
                }
            };
            set_text("driver", error.driver);
            set_text("sqlstate", error.sqlstate);
            if (error.has_errno)
            {
                push_lua_integer(L, static_cast<long long>(error.errno_value));
                lua_setfield(L, -2, "errno");
            }
            set_text("severity", error.severity);
            set_text("detail", error.detail);
            set_text("hint", error.hint);
            set_text("position", error.position);
            set_text("where", error.where);
            set_text("schema", error.schema);
            set_text("table", error.table);
            set_text("column", error.column);
            set_text("data_type", error.data_type);
            set_text("constraint", error.constraint);
        }

        void sql_push_notice(lua_State* L, const SqlNotice& notice)
        {
            lua_createtable(L, 0, 5);
            const auto set_text = [&](const char* name, const std::string& value) {
                if (!value.empty())
                {
                    lua_pushlstring(L, value.data(), value.size());
                    lua_setfield(L, -2, name);
                }
            };
            set_text("severity", notice.severity);
            set_text("sqlstate", notice.sqlstate);
            set_text("message", notice.message);
            set_text("detail", notice.detail);
            set_text("hint", notice.hint);
        }

        bool sql_escape_postgres_string(const std::string& input, bool standard_conforming_strings, std::string& out)
        {
            out.clear();
            out.reserve(input.size() + 16);
            for (char ch : input)
            {
                if (ch == '\0')
                {
                    return false;
                }
                if (ch == '\'')
                {
                    out += "''";
                }
                else if (ch == '\\' && !standard_conforming_strings)
                {
                    out += "\\\\";
                }
                else
                {
                    out.push_back(ch);
                }
            }
            return true;
        }

        void sql_escape_mysql_string(const std::string& input, bool no_backslash_escapes, std::string& out)
        {
            out.clear();
            out.reserve(input.size() + 16);
            if (no_backslash_escapes)
            {
                for (char ch : input)
                {
                    if (ch == '\'')
                    {
                        out += "''";
                    }
                    else
                    {
                        out.push_back(ch);
                    }
                }
                return;
            }
            for (char ch : input)
            {
                switch (ch)
                {
                    case '\0':
                        out += "\\0";
                        break;
                    case '\n':
                        out += "\\n";
                        break;
                    case '\r':
                        out += "\\r";
                        break;
                    case '\\':
                        out += "\\\\";
                        break;
                    case '\'':
                        out += "\\'";
                        break;
                    case '"':
                        out += "\\\"";
                        break;
                    case '\x1a':
                        out += "\\Z";
                        break;
                    default:
                        out.push_back(ch);
                        break;
                }
            }
        }

        void sql_push_result(lua_State* L, const SqlResult& result, bool row_mode_named)
        {
            if (result.has_results)
            {
                lua_createtable(L, static_cast<int>(result.results.size()), 0);
                for (std::size_t i = 0; i < result.results.size(); ++i)
                {
                    sql_push_result(L, result.results[i], row_mode_named);
                    lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
                }
                return;
            }
            lua_createtable(L, static_cast<int>(result.rows.size()), 0);
            for (std::size_t r = 0; r < result.rows.size(); ++r)
            {
                const std::vector<SqlValue>& row = result.rows[r];
                lua_createtable(L, row_mode_named ? 0 : static_cast<int>(row.size()), row_mode_named ? static_cast<int>(row.size()) : 0);
                for (std::size_t c = 0; c < row.size(); ++c)
                {
                    if (row_mode_named)
                    {
                        const std::string fallback = std::to_string(c + 1);
                        const std::string& name = c < result.columns.size() ? result.columns[c].name : fallback;
                        lua_pushlstring(L, name.data(), name.size());
                        push_value(L, row[c]);
                        lua_rawset(L, -3);
                    }
                    else
                    {
                        push_value(L, row[c]);
                        lua_rawseti(L, -2, static_cast<lua_Integer>(c + 1));
                    }
                }
                lua_rawseti(L, -2, static_cast<lua_Integer>(r + 1));
            }
            lua_createtable(L, 0, 8);
            lua_createtable(L, static_cast<int>(result.columns.size()), 0);
            for (std::size_t i = 0; i < result.columns.size(); ++i)
            {
                push_column(L, result.columns[i]);
                lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
            }
            lua_setfield(L, -2, "columns");
            push_lua_unsigned(L, result.row_count);
            lua_setfield(L, -2, "row_count");
            if (result.has_affected_rows)
            {
                push_lua_unsigned(L, result.affected_rows);
                lua_setfield(L, -2, "affected_rows");
            }
            if (result.has_last_insert_id)
            {
                push_lua_unsigned(L, result.last_insert_id);
                lua_setfield(L, -2, "last_insert_id");
            }
            if (!result.command.empty())
            {
                lua_pushlstring(L, result.command.data(), result.command.size());
                lua_setfield(L, -2, "command");
            }
            if (!result.transaction_status.empty())
            {
                lua_pushlstring(L, result.transaction_status.data(), result.transaction_status.size());
                lua_setfield(L, -2, "transaction_status");
            }
            if (!result.notices.empty())
            {
                lua_createtable(L, static_cast<int>(result.notices.size()), 0);
                for (std::size_t i = 0; i < result.notices.size(); ++i)
                {
                    sql_push_notice(L, result.notices[i]);
                    lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
                }
                lua_setfield(L, -2, "notices");
            }
            lua_createtable(L, 0, 1);
            lua_pushvalue(L, -2);
            lua_setfield(L, -2, "__index");
            lua_setmetatable(L, -3);
            lua_pop(L, 1);
        }
    } // namespace sql_detail
} // namespace selenite
