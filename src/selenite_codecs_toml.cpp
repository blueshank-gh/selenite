#include "selenite_codecs.hpp"
#include "selenite_lua_util.hpp"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace selenite
{
    namespace
    {
        constexpr int k_max_toml_depth = 128;
        constexpr int k_default_toml_depth_limit = 128;
        constexpr std::size_t k_max_toml_input = 8 * 1024 * 1024;
        constexpr std::size_t k_max_toml_nodes = 1000000;

        int fail(lua_State* L, const char* code, const std::string& message)
        {
            lua_pushnil(L);
            lua_createtable(L, 0, 3);
            lua_pushstring(L, code);
            lua_setfield(L, -2, "code");
            lua_pushlstring(L, message.data(), message.size());
            lua_setfield(L, -2, "message");
            lua_pushstring(L, "codecs");
            lua_setfield(L, -2, "module");
            return 2;
        }

        int normalize_index(lua_State* L, int index)
        {
            if (index < 0)
            {
                return lua_gettop(L) + index + 1;
            }
            return index;
        }

        bool parse_decode_options(
            lua_State* L, int index, int& max_depth, std::size_t& max_input, const char*& error_code, std::string& error_message)
        {
            max_depth = k_default_toml_depth_limit;
            max_input = k_max_toml_input;
            error_code = "invalid_argument";
            if (lua_isnoneornil(L, index))
            {
                return true;
            }
            if (!lua_istable(L, index))
            {
                error_message = "options must be a table";
                return false;
            }
            lua_getfield(L, index, "depth_limit");
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                lua_getfield(L, index, "max_depth");
            }
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                long long value = 0;
                if (!lua_util::lua_to_int64(L, -1, value) || value < 1 || value > 1000000)
                {
                    lua_pop(L, 1);
                    error_message = "depth_limit must be between 1 and 1000000";
                    return false;
                }
                max_depth = static_cast<int>(value);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                error_message = "depth_limit must be a number";
                return false;
            }
            lua_pop(L, 1);

            lua_getfield(L, index, "max_input_bytes");
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                long long value = 0;
                if (!lua_util::lua_to_int64(L, -1, value) || value < 1
                    || static_cast<unsigned long long>(value) > static_cast<unsigned long long>(std::numeric_limits<std::size_t>::max()))
                {
                    lua_pop(L, 1);
                    error_message = "max_input_bytes must be positive";
                    return false;
                }
                max_input = static_cast<std::size_t>(value);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                error_message = "max_input_bytes must be a number";
                return false;
            }
            lua_pop(L, 1);
            return true;
        }

        bool toml_depth_within_limit(std::string_view source, int limit)
        {
            enum class State
            {
                Normal,
                BasicString,
                MultilineBasicString,
                LiteralString,
                MultilineLiteralString,
                Comment
            };
            State state = State::Normal;
            int depth = 0;
            std::size_t i = 0;
            const std::size_t size = source.size();
            while (i < size)
            {
                const char c = source[i];
                switch (state)
                {
                    case State::Normal:
                        if (c == '#')
                        {
                            state = State::Comment;
                            ++i;
                        }
                        else if (c == '"' && i + 2 < size && source[i + 1] == '"' && source[i + 2] == '"')
                        {
                            state = State::MultilineBasicString;
                            i += 3;
                        }
                        else if (c == '\'' && i + 2 < size && source[i + 1] == '\'' && source[i + 2] == '\'')
                        {
                            state = State::MultilineLiteralString;
                            i += 3;
                        }
                        else if (c == '"')
                        {
                            state = State::BasicString;
                            ++i;
                        }
                        else if (c == '\'')
                        {
                            state = State::LiteralString;
                            ++i;
                        }
                        else if (c == '[' || c == '{')
                        {
                            if (++depth > limit)
                            {
                                return false;
                            }
                            ++i;
                        }
                        else if (c == ']' || c == '}')
                        {
                            if (depth > 0)
                            {
                                --depth;
                            }
                            ++i;
                        }
                        else
                        {
                            ++i;
                        }
                        break;
                    case State::BasicString:
                        if (c == '\\')
                        {
                            i += (i + 1 < size) ? 2 : 1;
                        }
                        else if (c == '"')
                        {
                            state = State::Normal;
                            ++i;
                        }
                        else
                        {
                            ++i;
                        }
                        break;
                    case State::MultilineBasicString:
                        if (c == '\\')
                        {
                            i += (i + 1 < size) ? 2 : 1;
                        }
                        else if (c == '"' && i + 2 < size && source[i + 1] == '"' && source[i + 2] == '"')
                        {
                            state = State::Normal;
                            i += 3;
                        }
                        else
                        {
                            ++i;
                        }
                        break;
                    case State::LiteralString:
                        if (c == '\'')
                        {
                            state = State::Normal;
                        }
                        ++i;
                        break;
                    case State::MultilineLiteralString:
                        if (c == '\'' && i + 2 < size && source[i + 1] == '\'' && source[i + 2] == '\'')
                        {
                            state = State::Normal;
                            i += 3;
                        }
                        else
                        {
                            ++i;
                        }
                        break;
                    case State::Comment:
                        if (c == '\n' || c == '\r')
                        {
                            state = State::Normal;
                        }
                        ++i;
                        break;
                }
            }
            return true;
        }

        bool classify_lua_table(lua_State* L, int index, bool& is_array, std::size_t& count, std::string& error)
        {
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            index = normalize_index(L, index);
            is_array = false;
            count = 0;
            bool has_string = false;
            bool has_integer = false;
            bool has_other = false;
            std::size_t integer_count = 0;
            long long min_key = 0;
            long long max_key = 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) == LUA_TSTRING)
                {
                    has_string = true;
                }
                else if (lua_type(L, -2) == LUA_TNUMBER)
                {
                    const double key = static_cast<double>(lua_tonumber(L, -2));
                    if (key >= 1.0 && key <= 9007199254740992.0 && key == std::floor(key))
                    {
                        const long long integer_key = static_cast<long long>(key);
                        if (!has_integer)
                        {
                            min_key = integer_key;
                            max_key = integer_key;
                            has_integer = true;
                        }
                        else
                        {
                            min_key = std::min(min_key, integer_key);
                            max_key = std::max(max_key, integer_key);
                        }
                        ++integer_count;
                    }
                    else
                    {
                        has_other = true;
                    }
                }
                else
                {
                    has_other = true;
                }
                lua_pop(L, 1);
            }
            if (has_other)
            {
                error = "table keys must be strings or a dense 1-based array";
                return false;
            }
            if (!has_string && !has_integer)
            {
                return true;
            }
            if (!has_string && has_integer && min_key == 1 && max_key == static_cast<long long>(integer_count))
            {
                is_array = true;
                count = integer_count;
                return true;
            }
            if (has_string && !has_integer)
            {
                return true;
            }
            error = "table keys must be strings or a dense 1-based array";
            return false;
        }

        bool number_to_toml(lua_State* L, int index, bool& is_integer, long long& integer_value, double& floating_value, std::string& error)
        {
            const double value = static_cast<double>(lua_tonumber(L, index));
            if (!std::isfinite(value))
            {
                error = "number is not finite";
                return false;
            }
            if (value == std::floor(value) && value >= -9007199254740992.0 && value <= 9007199254740992.0)
            {
                is_integer = true;
                integer_value = static_cast<long long>(value);
            }
            else
            {
                is_integer = false;
                floating_value = value;
            }
            return true;
        }

        bool lua_to_toml_object(lua_State* L, int index, toml::table& out, int depth, std::size_t& nodes, std::string& error);
        bool lua_to_toml_array(lua_State* L, int index, std::size_t count, toml::array& out, int depth, std::size_t& nodes, std::string& error);

        bool insert_lua_into_toml_table(
            lua_State* L, int value_index, toml::table& out, const std::string& key, int depth, std::size_t& nodes, std::string& error)
        {
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            value_index = normalize_index(L, value_index);
            switch (lua_type(L, value_index))
            {
                case LUA_TBOOLEAN:
                    out.insert(key, lua_toboolean(L, value_index) != 0);
                    return true;
                case LUA_TNUMBER:
                {
                    bool is_integer = false;
                    long long integer_value = 0;
                    double floating_value = 0.0;
                    if (!number_to_toml(L, value_index, is_integer, integer_value, floating_value, error))
                    {
                        return false;
                    }
                    if (is_integer)
                    {
                        out.insert(key, integer_value);
                    }
                    else
                    {
                        out.insert(key, floating_value);
                    }
                    return true;
                }
                case LUA_TSTRING:
                {
                    std::size_t length = 0;
                    const char* data = lua_tolstring(L, value_index, &length);
                    out.insert(key, std::string(data != nullptr ? data : "", length));
                    return true;
                }
                case LUA_TTABLE:
                {
                    bool is_array = false;
                    std::size_t count = 0;
                    if (!classify_lua_table(L, value_index, is_array, count, error))
                    {
                        return false;
                    }
                    if (is_array)
                    {
                        toml::array array;
                        if (!lua_to_toml_array(L, value_index, count, array, depth + 1, nodes, error))
                        {
                            return false;
                        }
                        out.insert(key, std::move(array));
                    }
                    else
                    {
                        toml::table table;
                        if (!lua_to_toml_object(L, value_index, table, depth + 1, nodes, error))
                        {
                            return false;
                        }
                        out.insert(key, std::move(table));
                    }
                    return true;
                }
                default:
                    error = "unsupported value";
                    return false;
            }
        }

        bool push_lua_into_toml_array(lua_State* L, int value_index, toml::array& out, int depth, std::size_t& nodes, std::string& error)
        {
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            value_index = normalize_index(L, value_index);
            switch (lua_type(L, value_index))
            {
                case LUA_TBOOLEAN:
                    out.push_back(lua_toboolean(L, value_index) != 0);
                    return true;
                case LUA_TNUMBER:
                {
                    bool is_integer = false;
                    long long integer_value = 0;
                    double floating_value = 0.0;
                    if (!number_to_toml(L, value_index, is_integer, integer_value, floating_value, error))
                    {
                        return false;
                    }
                    if (is_integer)
                    {
                        out.push_back(integer_value);
                    }
                    else
                    {
                        out.push_back(floating_value);
                    }
                    return true;
                }
                case LUA_TSTRING:
                {
                    std::size_t length = 0;
                    const char* data = lua_tolstring(L, value_index, &length);
                    out.push_back(std::string(data != nullptr ? data : "", length));
                    return true;
                }
                case LUA_TTABLE:
                {
                    bool is_array = false;
                    std::size_t count = 0;
                    if (!classify_lua_table(L, value_index, is_array, count, error))
                    {
                        return false;
                    }
                    if (is_array)
                    {
                        toml::array array;
                        if (!lua_to_toml_array(L, value_index, count, array, depth + 1, nodes, error))
                        {
                            return false;
                        }
                        out.push_back(std::move(array));
                    }
                    else
                    {
                        toml::table table;
                        if (!lua_to_toml_object(L, value_index, table, depth + 1, nodes, error))
                        {
                            return false;
                        }
                        out.push_back(std::move(table));
                    }
                    return true;
                }
                default:
                    error = "unsupported value";
                    return false;
            }
        }

        bool lua_to_toml_object(lua_State* L, int index, toml::table& out, int depth, std::size_t& nodes, std::string& error)
        {
            if (depth >= k_max_toml_depth)
            {
                error = "table nesting too deep";
                return false;
            }
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            index = normalize_index(L, index);
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    error = "object keys must be strings";
                    return false;
                }
                if (++nodes > k_max_toml_nodes)
                {
                    lua_pop(L, 2);
                    error = "toml document exceeds the node limit";
                    return false;
                }
                std::size_t key_length = 0;
                const char* key_data = lua_tolstring(L, -2, &key_length);
                std::string key(key_data != nullptr ? key_data : "", key_length);
                if (!insert_lua_into_toml_table(L, -1, out, key, depth, nodes, error))
                {
                    lua_pop(L, 2);
                    return false;
                }
                lua_pop(L, 1);
            }
            return true;
        }

        bool lua_to_toml_array(lua_State* L, int index, std::size_t count, toml::array& out, int depth, std::size_t& nodes, std::string& error)
        {
            if (depth >= k_max_toml_depth)
            {
                error = "table nesting too deep";
                return false;
            }
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            if (count > k_max_toml_nodes)
            {
                error = "toml document exceeds the node limit";
                return false;
            }
            index = normalize_index(L, index);
            for (std::size_t i = 1; i <= count; ++i)
            {
                lua_rawgeti(L, index, static_cast<int>(i));
                if (++nodes > k_max_toml_nodes)
                {
                    lua_pop(L, 1);
                    error = "toml document exceeds the node limit";
                    return false;
                }
                if (!push_lua_into_toml_array(L, -1, out, depth, nodes, error))
                {
                    lua_pop(L, 1);
                    return false;
                }
                lua_pop(L, 1);
            }
            return true;
        }

        bool toml_node_to_lua(lua_State* L, const toml::node& node, int depth, int max_depth, std::size_t& nodes, std::string& error)
        {
            if (depth > max_depth)
            {
                error = "toml nesting exceeds the depth limit";
                return false;
            }
            if (++nodes > k_max_toml_nodes)
            {
                error = "toml node count exceeds the limit";
                return false;
            }
            if (!lua_checkstack(L, 4))
            {
                error = "toml nesting exceeds the Lua stack limit";
                return false;
            }
            if (node.is_table())
            {
                const toml::table* table = node.as_table();
                lua_createtable(L, 0, static_cast<int>(table->size()));
                const int table_index = lua_gettop(L);
                for (auto it = table->begin(); it != table->end(); ++it)
                {
                    const std::string_view key = it->first.str();
                    lua_pushlstring(L, key.data(), key.size());
                    if (!toml_node_to_lua(L, it->second, depth + 1, max_depth, nodes, error))
                    {
                        lua_pop(L, 2);
                        return false;
                    }
                    lua_settable(L, table_index);
                }
                return true;
            }
            if (node.is_array())
            {
                const toml::array* array = node.as_array();
                lua_createtable(L, static_cast<int>(array->size()), 0);
                const int table_index = lua_gettop(L);
                for (std::size_t i = 0; i < array->size(); ++i)
                {
                    if (!toml_node_to_lua(L, (*array)[i], depth + 1, max_depth, nodes, error))
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    lua_rawseti(L, table_index, static_cast<int>(i) + 1);
                }
                return true;
            }
            if (node.is_string())
            {
                const std::string& value = node.as_string()->get();
                lua_pushlstring(L, value.data(), value.size());
                return true;
            }
            if (node.is_integer())
            {
                lua_util::push_lua_integer(L, node.as_integer()->get());
                return true;
            }
            if (node.is_floating_point())
            {
                lua_pushnumber(L, static_cast<lua_Number>(node.as_floating_point()->get()));
                return true;
            }
            if (node.is_boolean())
            {
                lua_pushboolean(L, node.as_boolean()->get() ? 1 : 0);
                return true;
            }
            if (node.is_date())
            {
                std::ostringstream stream;
                stream << node.as_date()->get();
                const std::string text = stream.str();
                lua_pushlstring(L, text.data(), text.size());
                return true;
            }
            if (node.is_time())
            {
                std::ostringstream stream;
                stream << node.as_time()->get();
                const std::string text = stream.str();
                lua_pushlstring(L, text.data(), text.size());
                return true;
            }
            if (node.is_date_time())
            {
                std::ostringstream stream;
                stream << node.as_date_time()->get();
                const std::string text = stream.str();
                lua_pushlstring(L, text.data(), text.size());
                return true;
            }
            error = "unsupported toml value";
            return false;
        }
    } // namespace

    int toml_encode(lua_State* L)
    {
        if (lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TTABLE)
        {
            return fail(L, "invalid_argument", "toml document root must be a table");
        }
        bool is_array = false;
        std::size_t count = 0;
        std::string error;
        if (!classify_lua_table(L, 1, is_array, count, error))
        {
            return fail(L, "invalid_argument", error);
        }
        if (is_array)
        {
            return fail(L, "invalid_argument", "toml document root must be a table, not an array");
        }
        try
        {
            toml::table root;
            std::size_t nodes = 0;
            if (!lua_to_toml_object(L, 1, root, 0, nodes, error))
            {
                return fail(L, "invalid_argument", error);
            }
            std::ostringstream stream;
            stream << toml::toml_formatter{ root };
            const std::string text = stream.str();
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }
        catch (const std::exception& exception)
        {
            return fail(L, "toml_error", exception.what());
        }
    }

    int toml_decode(lua_State* L)
    {
        std::size_t length = 0;
        const char* text = luaL_checklstring(L, 1, &length);
        int max_depth = k_default_toml_depth_limit;
        std::size_t max_input = k_max_toml_input;
        const char* error_code = "invalid_argument";
        std::string message;
        if (!parse_decode_options(L, 2, max_depth, max_input, error_code, message))
        {
            return fail(L, error_code, message);
        }
        if (length > max_input)
        {
            return fail(L, "toml_error", "toml input exceeds the size limit (" + std::to_string(max_input) + " bytes)");
        }
        const std::string_view source(text != nullptr ? text : "", length);
        if (!toml_depth_within_limit(source, max_depth))
        {
            return fail(L, "toml_error", "toml nesting exceeds the depth limit (" + std::to_string(max_depth) + ")");
        }
        try
        {
            const toml::table table = toml::parse(source);
            std::size_t nodes = 0;
            std::string error;
            if (!toml_node_to_lua(L, table, 0, max_depth, nodes, error))
            {
                return fail(L, "toml_error", error);
            }
            return 1;
        }
        catch (const std::exception& exception)
        {
            return fail(L, "toml_error", exception.what());
        }
    }
} // namespace selenite
