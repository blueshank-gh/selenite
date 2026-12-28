#include "selenite_codecs.hpp"
#include "selenite_lua_util.hpp"

#include <fkYAML/node.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace selenite
{
    namespace
    {
        constexpr int k_max_yaml_depth = 128;
        constexpr int k_default_yaml_depth_limit = 128;
        constexpr std::size_t k_max_yaml_input = 8 * 1024 * 1024;
        constexpr std::size_t k_max_yaml_nodes = 1000000;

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
            max_depth = k_default_yaml_depth_limit;
            max_input = k_max_yaml_input;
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

        bool lua_to_yaml_node(lua_State* L, int index, fkyaml::node& out, int depth, std::size_t& nodes, std::string& error)
        {
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            index = normalize_index(L, index);
            switch (lua_type(L, index))
            {
                case LUA_TNIL:
                    out = fkyaml::node();
                    return true;
                case LUA_TBOOLEAN:
                    out = fkyaml::node(lua_toboolean(L, index) != 0);
                    return true;
                case LUA_TNUMBER:
                {
                    const double value = static_cast<double>(lua_tonumber(L, index));
                    if (!std::isfinite(value))
                    {
                        error = "number is not finite";
                        return false;
                    }
                    if (value == std::floor(value) && value >= -9007199254740992.0 && value <= 9007199254740992.0)
                    {
                        out = fkyaml::node(static_cast<std::int64_t>(value));
                    }
                    else
                    {
                        out = fkyaml::node(value);
                    }
                    return true;
                }
                case LUA_TSTRING:
                {
                    std::size_t length = 0;
                    const char* data = lua_tolstring(L, index, &length);
                    out = fkyaml::node(std::string(data != nullptr ? data : "", length));
                    return true;
                }
                case LUA_TTABLE:
                    break;
                default:
                    error = "unsupported value";
                    return false;
            }

            if (depth >= k_max_yaml_depth)
            {
                error = "table nesting too deep";
                return false;
            }
            bool is_array = false;
            std::size_t count = 0;
            if (!classify_lua_table(L, index, is_array, count, error))
            {
                return false;
            }
            if (is_array)
            {
                if (count > k_max_yaml_nodes)
                {
                    error = "yaml document exceeds the node limit";
                    return false;
                }
                fkyaml::node sequence = fkyaml::node::sequence();
                auto& items = sequence.as_seq();
                items.reserve(count);
                for (std::size_t i = 1; i <= count; ++i)
                {
                    lua_rawgeti(L, index, static_cast<int>(i));
                    if (++nodes > k_max_yaml_nodes)
                    {
                        lua_pop(L, 1);
                        error = "yaml document exceeds the node limit";
                        return false;
                    }
                    fkyaml::node child;
                    if (!lua_to_yaml_node(L, -1, child, depth + 1, nodes, error))
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    lua_pop(L, 1);
                    items.emplace_back(std::move(child));
                }
                out = std::move(sequence);
                return true;
            }

            fkyaml::node mapping = fkyaml::node::mapping();
            auto& fields = mapping.as_map();
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    error = "object keys must be strings";
                    return false;
                }
                if (++nodes > k_max_yaml_nodes)
                {
                    lua_pop(L, 2);
                    error = "yaml document exceeds the node limit";
                    return false;
                }
                std::size_t key_length = 0;
                const char* key_data = lua_tolstring(L, -2, &key_length);
                std::string key(key_data != nullptr ? key_data : "", key_length);
                fkyaml::node child;
                if (!lua_to_yaml_node(L, -1, child, depth + 1, nodes, error))
                {
                    lua_pop(L, 2);
                    return false;
                }
                fields.emplace(fkyaml::node(std::move(key)), std::move(child));
                lua_pop(L, 1);
            }
            out = std::move(mapping);
            return true;
        }

        bool yaml_key_to_lua(lua_State* L, const fkyaml::node& key, std::string& error)
        {
            switch (key.get_type())
            {
                case fkyaml::node_type::STRING:
                {
                    const std::string& value = key.as_str();
                    lua_pushlstring(L, value.data(), value.size());
                    return true;
                }
                case fkyaml::node_type::INTEGER:
                    lua_util::push_lua_integer(L, key.as_int());
                    return true;
                case fkyaml::node_type::FLOAT:
                {
                    const double value = static_cast<double>(key.as_float());
                    if (!std::isfinite(value))
                    {
                        error = "yaml mapping keys must be finite numbers";
                        return false;
                    }
                    lua_pushnumber(L, static_cast<lua_Number>(value));
                    return true;
                }
                case fkyaml::node_type::BOOLEAN:
                    lua_pushboolean(L, key.as_bool() ? 1 : 0);
                    return true;
                case fkyaml::node_type::NULL_OBJECT:
                    error = "yaml mapping keys must not be null";
                    return false;
                default:
                    error = "yaml mapping keys must be strings, numbers, or booleans";
                    return false;
            }
        }

        bool yaml_node_to_lua(lua_State* L, const fkyaml::node& node, int depth, int max_depth, std::size_t& nodes, std::string& error)
        {
            if (depth > max_depth)
            {
                error = "yaml nesting exceeds the depth limit";
                return false;
            }
            if (++nodes > k_max_yaml_nodes)
            {
                error = "yaml node count exceeds the limit";
                return false;
            }
            if (!lua_checkstack(L, 4))
            {
                error = "yaml nesting exceeds the Lua stack limit";
                return false;
            }
            switch (node.get_type())
            {
                case fkyaml::node_type::SEQUENCE:
                {
                    const auto& items = node.as_seq();
                    lua_createtable(L, static_cast<int>(items.size()), 0);
                    const int table_index = lua_gettop(L);
                    int index = 1;
                    for (const fkyaml::node& item : items)
                    {
                        if (!yaml_node_to_lua(L, item, depth + 1, max_depth, nodes, error))
                        {
                            lua_pop(L, 1);
                            return false;
                        }
                        lua_rawseti(L, table_index, index++);
                    }
                    return true;
                }
                case fkyaml::node_type::MAPPING:
                {
                    const auto& fields = node.as_map();
                    lua_createtable(L, 0, static_cast<int>(fields.size()));
                    const int table_index = lua_gettop(L);
                    for (const auto& entry : fields)
                    {
                        if (!yaml_key_to_lua(L, entry.first, error))
                        {
                            lua_pop(L, 1);
                            return false;
                        }
                        if (!yaml_node_to_lua(L, entry.second, depth + 1, max_depth, nodes, error))
                        {
                            lua_pop(L, 2);
                            return false;
                        }
                        lua_settable(L, table_index);
                    }
                    return true;
                }
                case fkyaml::node_type::NULL_OBJECT:
                    lua_pushnil(L);
                    return true;
                case fkyaml::node_type::BOOLEAN:
                    lua_pushboolean(L, node.as_bool() ? 1 : 0);
                    return true;
                case fkyaml::node_type::INTEGER:
                    lua_util::push_lua_integer(L, node.as_int());
                    return true;
                case fkyaml::node_type::FLOAT:
                    lua_pushnumber(L, static_cast<lua_Number>(node.as_float()));
                    return true;
                case fkyaml::node_type::STRING:
                {
                    const std::string& value = node.as_str();
                    lua_pushlstring(L, value.data(), value.size());
                    return true;
                }
            }
            error = "unsupported yaml value";
            return false;
        }
    } // namespace

    int yaml_encode(lua_State* L)
    {
        try
        {
            fkyaml::node root;
            if (lua_gettop(L) >= 1)
            {
                std::size_t nodes = 0;
                std::string error;
                if (!lua_to_yaml_node(L, 1, root, 0, nodes, error))
                {
                    return fail(L, "invalid_argument", error);
                }
            }
            const std::string text = fkyaml::node::serialize(root);
            lua_pushlstring(L, text.data(), text.size());
            return 1;
        }
        catch (const std::exception& exception)
        {
            return fail(L, "yaml_error", exception.what());
        }
    }

    int yaml_decode(lua_State* L)
    {
        std::size_t length = 0;
        const char* text = luaL_checklstring(L, 1, &length);
        int max_depth = k_default_yaml_depth_limit;
        std::size_t max_input = k_max_yaml_input;
        const char* error_code = "invalid_argument";
        std::string message;
        if (!parse_decode_options(L, 2, max_depth, max_input, error_code, message))
        {
            return fail(L, error_code, message);
        }
        if (length > max_input)
        {
            return fail(L, "yaml_error", "yaml input exceeds the size limit (" + std::to_string(max_input) + " bytes)");
        }
        try
        {
            const std::string source(text != nullptr ? text : "", length);
            const fkyaml::node root = fkyaml::node::deserialize(source);
            std::size_t nodes = 0;
            std::string error;
            if (!yaml_node_to_lua(L, root, 0, max_depth, nodes, error))
            {
                return fail(L, "yaml_error", error);
            }
            return 1;
        }
        catch (const std::exception& exception)
        {
            return fail(L, "yaml_error", exception.what());
        }
    }
} // namespace selenite
