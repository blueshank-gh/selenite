#include "selenite_codecs.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace selenite
{
    namespace
    {
        using json = nlohmann::json;

        constexpr int k_max_json_depth = 128;
        constexpr int k_default_json_depth_limit = 128;
        constexpr std::size_t k_max_json_input = 8 * 1024 * 1024;
        constexpr std::size_t k_max_xml_input = 8 * 1024 * 1024;
        constexpr int k_max_xml_depth = 128;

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

        template<typename Json> bool lua_to_json_impl(lua_State* L, int index, Json& out, int depth, std::string& error)
        {
            index = normalize_index(L, index);
            if (!lua_checkstack(L, 4))
            {
                error = "lua stack limit exceeded";
                return false;
            }

            switch (lua_type(L, index))
            {
                case LUA_TNIL:
                    out = nullptr;
                    return true;
                case LUA_TBOOLEAN:
                    out = lua_toboolean(L, index) != 0;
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
                        out = static_cast<long long>(value);
                    }
                    else
                    {
                        out = value;
                    }
                    return true;
                }
                case LUA_TSTRING:
                {
                    std::size_t length = 0;
                    const char* value = lua_tolstring(L, index, &length);
                    out = std::string(value != nullptr ? value : "", length);
                    return true;
                }
                case LUA_TTABLE:
                    break;
                default:
                    error = "unsupported value";
                    return false;
            }

            if (depth >= k_max_json_depth)
            {
                error = "table nesting too deep";
                return false;
            }

            bool all_integer_keys = true;
            std::vector<long long> integer_keys;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) == LUA_TNUMBER)
                {
                    const double key = static_cast<double>(lua_tonumber(L, -2));
                    if (key >= 1.0 && key <= 9007199254740992.0 && key == std::floor(key))
                    {
                        integer_keys.push_back(static_cast<long long>(key));
                    }
                    else
                    {
                        all_integer_keys = false;
                    }
                }
                else
                {
                    all_integer_keys = false;
                }
                lua_pop(L, 1);
            }

            bool array_like = all_integer_keys && !integer_keys.empty();
            if (array_like)
            {
                std::sort(integer_keys.begin(), integer_keys.end());
                for (std::size_t i = 0; i < integer_keys.size(); ++i)
                {
                    if (integer_keys[i] != static_cast<long long>(i + 1))
                    {
                        array_like = false;
                        break;
                    }
                }
            }

            if (array_like)
            {
                Json array = Json::array();
                const std::size_t count = integer_keys.size();
                for (std::size_t i = 1; i <= count; ++i)
                {
                    lua_rawgeti(L, index, static_cast<int>(i));
                    Json value;
                    const bool ok = lua_to_json_impl<Json>(L, -1, value, depth + 1, error);
                    lua_pop(L, 1);
                    if (!ok)
                    {
                        return false;
                    }
                    array.push_back(std::move(value));
                }
                out = std::move(array);
                return true;
            }

            Json object = Json::object();
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    error = "object keys must be strings";
                    return false;
                }

                std::size_t key_length = 0;
                const char* key_value = lua_tolstring(L, -2, &key_length);
                std::string key(key_value != nullptr ? key_value : "", key_length);

                Json value;
                const bool ok = lua_to_json_impl<Json>(L, -1, value, depth + 1, error);
                if (!ok)
                {
                    lua_pop(L, 2);
                    return false;
                }
                object[key] = std::move(value);
                lua_pop(L, 1);
            }

            out = std::move(object);
            return true;
        }

        bool lua_to_json(lua_State* L, int index, json& out, int depth, std::string& error)
        {
            return lua_to_json_impl<json>(L, index, out, depth, error);
        }

        bool lua_to_ordered_json(lua_State* L, int index, nlohmann::ordered_json& out, int depth, std::string& error)
        {
            return lua_to_json_impl<nlohmann::ordered_json>(L, index, out, depth, error);
        }

        bool json_to_lua(lua_State* L, const json& value, int depth, int max_depth, std::string& error)
        {
            if (depth > max_depth)
            {
                error = "json nesting exceeds the depth limit";
                return false;
            }
            if (!lua_checkstack(L, 4))
            {
                error = "json nesting exceeds the Lua stack limit";
                return false;
            }
            if (value.is_null())
            {
                lua_pushnil(L);
                return true;
            }
            if (value.is_boolean())
            {
                lua_pushboolean(L, value.get<bool>() ? 1 : 0);
                return true;
            }
            if (value.is_number_unsigned())
            {
                const unsigned long long number = value.get<unsigned long long>();
                if (number <= 9223372036854775807ULL)
                {
                    lua_pushinteger(L, static_cast<lua_Integer>(static_cast<long long>(number)));
                }
                else
                {
                    lua_pushnumber(L, static_cast<lua_Number>(number));
                }
                return true;
            }
            if (value.is_number_integer())
            {
                const long long number = value.get<long long>();
                if (number >= static_cast<long long>(std::numeric_limits<lua_Integer>::min())
                    && number <= static_cast<long long>(std::numeric_limits<lua_Integer>::max()))
                {
                    lua_pushinteger(L, static_cast<lua_Integer>(number));
                }
                else
                {
                    lua_pushnumber(L, static_cast<lua_Number>(number));
                }
                return true;
            }
            if (value.is_number_float())
            {
                lua_pushnumber(L, static_cast<lua_Number>(value.get<double>()));
                return true;
            }
            if (value.is_string())
            {
                const std::string text = value.get<std::string>();
                lua_pushlstring(L, text.data(), text.size());
                return true;
            }
            if (value.is_array())
            {
                lua_createtable(L, static_cast<int>(value.size()), 0);
                int table = lua_gettop(L);
                int index = 1;
                for (const auto& item : value)
                {
                    if (!json_to_lua(L, item, depth + 1, max_depth, error))
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                    lua_rawseti(L, table, index++);
                }
                return true;
            }
            if (value.is_object())
            {
                lua_createtable(L, 0, static_cast<int>(value.size()));
                int table = lua_gettop(L);
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    lua_pushlstring(L, it.key().data(), it.key().size());
                    if (!json_to_lua(L, it.value(), depth + 1, max_depth, error))
                    {
                        lua_pop(L, 2);
                        return false;
                    }
                    lua_settable(L, table);
                }
                return true;
            }

            error = "unsupported json value";
            return false;
        }

        bool table_option_bool(lua_State* L, int index, const char* name, bool fallback)
        {
            if (!lua_istable(L, index))
            {
                return fallback;
            }
            lua_getfield(L, index, name);
            bool value = fallback;
            if (lua_type(L, -1) == LUA_TBOOLEAN)
            {
                value = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);
            return value;
        }

        bool json_depth_within_limit(const std::string& source, int limit)
        {
            int depth = 0;
            bool in_string = false;
            bool escaped = false;
            for (char c : source)
            {
                if (in_string)
                {
                    if (escaped)
                    {
                        escaped = false;
                    }
                    else if (c == '\\')
                    {
                        escaped = true;
                    }
                    else if (c == '"')
                    {
                        in_string = false;
                    }
                    continue;
                }
                if (c == '"')
                {
                    in_string = true;
                    continue;
                }
                if (c == '{' || c == '[')
                {
                    ++depth;
                    if (depth > limit)
                    {
                        return false;
                    }
                }
                else if ((c == '}' || c == ']') && depth > 0)
                {
                    --depth;
                }
            }
            return true;
        }

        struct XmlNode
        {
            std::string name;
            std::vector<std::pair<std::string, std::string>> attributes;
            std::string text;
            std::vector<XmlNode> children;
        };

        bool is_name_start(unsigned char c)
        {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == ':';
        }

        bool is_name_char(unsigned char c)
        {
            return is_name_start(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
        }

        bool valid_name(const std::string& name)
        {
            if (name.empty() || !is_name_start(static_cast<unsigned char>(name[0])))
            {
                return false;
            }
            for (char c : name)
            {
                if (!is_name_char(static_cast<unsigned char>(c)))
                {
                    return false;
                }
            }
            return true;
        }

        bool contains_ci(const std::string& text, const char* literal)
        {
            const std::size_t length = std::strlen(literal);
            if (text.size() < length)
            {
                return false;
            }
            for (std::size_t i = 0; i + length <= text.size(); ++i)
            {
                bool match = true;
                for (std::size_t j = 0; j < length; ++j)
                {
                    char a = text[i + j];
                    char b = literal[j];
                    if (a >= 'A' && a <= 'Z')
                    {
                        a = static_cast<char>(a - 'A' + 'a');
                    }
                    if (b >= 'A' && b <= 'Z')
                    {
                        b = static_cast<char>(b - 'A' + 'a');
                    }
                    if (a != b)
                    {
                        match = false;
                        break;
                    }
                }
                if (match)
                {
                    return true;
                }
            }
            return false;
        }

        class XmlParser
        {
        public:
            explicit XmlParser(const std::string& source)
                : source_(source)
            {
            }

            bool parse(XmlNode& root, std::string& out_error)
            {
                const bool ok = parse_document(root);
                out_error = error_;
                return ok;
            }

        private:
            bool fail(const char* message)
            {
                if (error_.empty())
                {
                    error_ = message;
                }
                return false;
            }

            bool at_end() const
            {
                return position_ >= source_.size();
            }

            bool starts(const char* literal) const
            {
                const std::size_t length = std::strlen(literal);
                if (source_.size() - position_ < length)
                {
                    return false;
                }
                return source_.compare(position_, length, literal) == 0;
            }

            void skip_whitespace()
            {
                while (!at_end())
                {
                    const char c = source_[position_];
                    if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                    {
                        break;
                    }
                    ++position_;
                }
            }

            bool skip_comment()
            {
                const std::size_t end = source_.find("-->", position_ + 4);
                if (end == std::string::npos)
                {
                    return fail("unterminated comment");
                }
                position_ = end + 3;
                return true;
            }

            bool skip_processing_instruction()
            {
                const std::size_t end = source_.find("?>", position_ + 2);
                if (end == std::string::npos)
                {
                    return fail("unterminated processing instruction");
                }
                position_ = end + 2;
                return true;
            }

            bool skip_cdata(std::string& text)
            {
                const std::size_t start = position_ + 9;
                const std::size_t end = source_.find("]]>", start);
                if (end == std::string::npos)
                {
                    return fail("unterminated CDATA section");
                }
                text.append(source_, start, end - start);
                position_ = end + 3;
                return true;
            }

            bool skip_misc()
            {
                for (;;)
                {
                    skip_whitespace();
                    if (starts("<!--"))
                    {
                        if (!skip_comment())
                        {
                            return false;
                        }
                        continue;
                    }
                    if (starts("<?"))
                    {
                        if (!skip_processing_instruction())
                        {
                            return false;
                        }
                        continue;
                    }
                    return true;
                }
            }

            bool parse_name(std::string& out)
            {
                if (at_end() || !is_name_start(static_cast<unsigned char>(source_[position_])))
                {
                    return fail("invalid element name");
                }
                const std::size_t start = position_;
                ++position_;
                while (!at_end() && is_name_char(static_cast<unsigned char>(source_[position_])))
                {
                    ++position_;
                }
                out.assign(source_, start, position_ - start);
                return true;
            }

            bool decode_entities(const std::string& raw, std::string& out)
            {
                out.clear();
                out.reserve(raw.size());
                std::size_t i = 0;
                while (i < raw.size())
                {
                    const char c = raw[i];
                    if (c != '&')
                    {
                        out.push_back(c);
                        ++i;
                        continue;
                    }
                    const std::size_t end = raw.find(';', i + 1);
                    if (end == std::string::npos)
                    {
                        return fail("unterminated entity");
                    }
                    const std::string entity = raw.substr(i + 1, end - i - 1);
                    if (entity == "amp")
                    {
                        out.push_back('&');
                    }
                    else if (entity == "lt")
                    {
                        out.push_back('<');
                    }
                    else if (entity == "gt")
                    {
                        out.push_back('>');
                    }
                    else if (entity == "quot")
                    {
                        out.push_back('"');
                    }
                    else if (entity == "apos")
                    {
                        out.push_back('\'');
                    }
                    else
                    {
                        return fail("unsupported entity");
                    }
                    i = end + 1;
                }
                return true;
            }

            bool parse_element(XmlNode& node, int depth)
            {
                if (depth > k_max_xml_depth)
                {
                    return fail("depth limit exceeded");
                }
                if (at_end() || source_[position_] != '<')
                {
                    return fail("expected element");
                }
                ++position_;
                if (!parse_name(node.name))
                {
                    return false;
                }

                std::unordered_set<std::string> attribute_names;
                for (;;)
                {
                    skip_whitespace();
                    if (at_end())
                    {
                        return fail("unterminated start tag");
                    }
                    if (starts("/>"))
                    {
                        position_ += 2;
                        return true;
                    }
                    if (source_[position_] == '>')
                    {
                        ++position_;
                        break;
                    }

                    std::string attribute_name;
                    if (!parse_name(attribute_name))
                    {
                        return false;
                    }
                    skip_whitespace();
                    if (at_end() || source_[position_] != '=')
                    {
                        return fail("expected '=' after attribute name");
                    }
                    ++position_;
                    skip_whitespace();
                    if (at_end() || (source_[position_] != '"' && source_[position_] != '\''))
                    {
                        return fail("expected quoted attribute value");
                    }
                    const char quote = source_[position_++];
                    const std::size_t start = position_;
                    while (!at_end() && source_[position_] != quote)
                    {
                        if (source_[position_] == '<')
                        {
                            return fail("invalid '<' in attribute value");
                        }
                        ++position_;
                    }
                    if (at_end())
                    {
                        return fail("unterminated attribute value");
                    }
                    const std::string raw = source_.substr(start, position_ - start);
                    ++position_;
                    std::string value;
                    if (!decode_entities(raw, value))
                    {
                        return false;
                    }
                    if (!attribute_names.insert(attribute_name).second)
                    {
                        return fail("duplicate attribute");
                    }
                    node.attributes.emplace_back(std::move(attribute_name), std::move(value));
                }

                for (;;)
                {
                    if (at_end())
                    {
                        return fail("unterminated element");
                    }
                    if (starts("</"))
                    {
                        position_ += 2;
                        std::string closing;
                        if (!parse_name(closing))
                        {
                            return false;
                        }
                        skip_whitespace();
                        if (at_end() || source_[position_] != '>')
                        {
                            return fail("malformed end tag");
                        }
                        ++position_;
                        if (closing != node.name)
                        {
                            return fail("mismatched end tag");
                        }
                        return true;
                    }
                    if (starts("<!--"))
                    {
                        if (!skip_comment())
                        {
                            return false;
                        }
                        continue;
                    }
                    if (starts("<![CDATA["))
                    {
                        if (!skip_cdata(node.text))
                        {
                            return false;
                        }
                        continue;
                    }
                    if (starts("<?"))
                    {
                        if (!skip_processing_instruction())
                        {
                            return false;
                        }
                        continue;
                    }
                    if (starts("<!"))
                    {
                        return fail("unsupported markup");
                    }
                    if (source_[position_] == '<')
                    {
                        XmlNode child;
                        if (!parse_element(child, depth + 1))
                        {
                            return false;
                        }
                        node.children.push_back(std::move(child));
                        continue;
                    }

                    const std::size_t start = position_;
                    while (!at_end() && source_[position_] != '<')
                    {
                        ++position_;
                    }
                    const std::string raw = source_.substr(start, position_ - start);
                    std::string text;
                    if (!decode_entities(raw, text))
                    {
                        return false;
                    }
                    node.text += text;
                }
            }

            bool parse_document(XmlNode& root)
            {
                if (contains_ci(source_, "<!doctype") || contains_ci(source_, "<!entity"))
                {
                    return fail("DOCTYPE and custom entities are not supported");
                }
                if (source_.size() >= 3 && static_cast<unsigned char>(source_[0]) == 0xEF && static_cast<unsigned char>(source_[1]) == 0xBB
                    && static_cast<unsigned char>(source_[2]) == 0xBF)
                {
                    position_ = 3;
                }
                if (!skip_misc())
                {
                    return false;
                }
                if (at_end())
                {
                    return fail("no root element");
                }
                if (source_[position_] != '<')
                {
                    return fail("expected root element");
                }
                if (!parse_element(root, 1))
                {
                    return false;
                }
                if (!skip_misc())
                {
                    return false;
                }
                if (!at_end())
                {
                    return fail("trailing content after root element");
                }
                return true;
            }

            const std::string& source_;
            std::size_t position_ = 0;
            std::string error_;
        };

        void escape_xml(const std::string& input, bool attribute, std::string& out)
        {
            for (char c : input)
            {
                switch (c)
                {
                    case '&':
                        out += "&amp;";
                        break;
                    case '<':
                        out += "&lt;";
                        break;
                    case '>':
                        out += "&gt;";
                        break;
                    case '"':
                        if (attribute)
                        {
                            out += "&quot;";
                        }
                        else
                        {
                            out.push_back(c);
                        }
                        break;
                    case '\'':
                        if (attribute)
                        {
                            out += "&apos;";
                        }
                        else
                        {
                            out.push_back(c);
                        }
                        break;
                    default:
                        out.push_back(c);
                        break;
                }
            }
        }

        std::size_t table_length(lua_State* L, int index)
        {
#if defined(DYN_SOL_USE_LUA52) || defined(DYN_SOL_USE_LUA53) || defined(DYN_SOL_USE_LUA54)
            return static_cast<std::size_t>(lua_rawlen(L, index));
#else
            return static_cast<std::size_t>(lua_objlen(L, index));
#endif
        }

        bool encode_node(lua_State* L, int index, int depth, std::string& out, std::string& error)
        {
            index = normalize_index(L, index);
            if (depth > k_max_xml_depth)
            {
                error = "depth limit exceeded";
                return false;
            }
            if (!lua_checkstack(L, 8))
            {
                error = "lua stack limit exceeded";
                return false;
            }
            if (!lua_istable(L, index))
            {
                error = "node must be a table";
                return false;
            }

            lua_getfield(L, index, "name");
            if (lua_type(L, -1) != LUA_TSTRING)
            {
                lua_pop(L, 1);
                error = "name must be a string";
                return false;
            }
            std::size_t name_length = 0;
            const char* name_data = lua_tolstring(L, -1, &name_length);
            std::string name(name_data != nullptr ? name_data : "", name_length);
            lua_pop(L, 1);
            if (!valid_name(name))
            {
                error = "invalid element name";
                return false;
            }

            std::vector<std::pair<std::string, std::string>> attributes;
            lua_getfield(L, index, "attributes");
            if (lua_istable(L, -1))
            {
                const int attributes_table = lua_gettop(L);
                lua_pushnil(L);
                while (lua_next(L, attributes_table) != 0)
                {
                    if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                    {
                        lua_pop(L, 2);
                        error = "attribute names and values must be strings";
                        return false;
                    }
                    std::size_t key_length = 0;
                    std::size_t value_length = 0;
                    const char* key_data = lua_tolstring(L, -2, &key_length);
                    const char* value_data = lua_tolstring(L, -1, &value_length);
                    std::string attribute_name(key_data != nullptr ? key_data : "", key_length);
                    if (!valid_name(attribute_name))
                    {
                        lua_pop(L, 2);
                        error = "invalid attribute name";
                        return false;
                    }
                    attributes.emplace_back(std::move(attribute_name), std::string(value_data != nullptr ? value_data : "", value_length));
                    lua_pop(L, 1);
                }
                lua_pop(L, 1);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                error = "attributes must be a table";
                return false;
            }
            else
            {
                lua_pop(L, 1);
            }

            std::sort(attributes.begin(), attributes.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (std::size_t i = 1; i < attributes.size(); ++i)
            {
                if (attributes[i - 1].first == attributes[i].first)
                {
                    error = "duplicate attribute";
                    return false;
                }
            }

            std::string text;
            lua_getfield(L, index, "text");
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                std::size_t text_length = 0;
                const char* text_data = lua_tolstring(L, -1, &text_length);
                text.assign(text_data != nullptr ? text_data : "", text_length);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                error = "text must be a string";
                return false;
            }
            lua_pop(L, 1);

            lua_getfield(L, index, "children");
            bool children_are_table = false;
            std::size_t child_count = 0;
            if (lua_istable(L, -1))
            {
                children_are_table = true;
                child_count = table_length(L, -1);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                error = "children must be a table";
                return false;
            }

            out.push_back('<');
            out += name;
            for (const auto& attribute : attributes)
            {
                out.push_back(' ');
                out += attribute.first;
                out += "=\"";
                escape_xml(attribute.second, true, out);
                out.push_back('"');
            }

            if (text.empty() && child_count == 0)
            {
                out += "/>";
                lua_pop(L, 1);
                return true;
            }

            out.push_back('>');
            escape_xml(text, false, out);
            if (children_are_table)
            {
                const int children_table = lua_gettop(L);
                for (std::size_t i = 1; i <= child_count; ++i)
                {
                    lua_rawgeti(L, children_table, static_cast<int>(i));
                    if (lua_isnil(L, -1))
                    {
                        lua_pop(L, 1);
                        continue;
                    }
                    const bool ok = encode_node(L, -1, depth + 1, out, error);
                    lua_pop(L, 1);
                    if (!ok)
                    {
                        lua_pop(L, 1);
                        return false;
                    }
                }
            }
            out += "</";
            out += name;
            out.push_back('>');
            lua_pop(L, 1);
            return true;
        }

        bool push_node(lua_State* L, const XmlNode& node)
        {
            if (!lua_checkstack(L, 8))
            {
                return false;
            }
            lua_createtable(L, 0, 4);
            lua_pushlstring(L, node.name.data(), node.name.size());
            lua_setfield(L, -2, "name");

            lua_createtable(L, 0, static_cast<int>(node.attributes.size()));
            for (const auto& attribute : node.attributes)
            {
                lua_pushlstring(L, attribute.first.data(), attribute.first.size());
                lua_pushlstring(L, attribute.second.data(), attribute.second.size());
                lua_settable(L, -3);
            }
            lua_setfield(L, -2, "attributes");

            lua_pushlstring(L, node.text.data(), node.text.size());
            lua_setfield(L, -2, "text");

            lua_createtable(L, static_cast<int>(node.children.size()), 0);
            int index = 1;
            for (const auto& child : node.children)
            {
                if (!push_node(L, child))
                {
                    lua_pop(L, 2);
                    lua_pushnil(L);
                    return false;
                }
                lua_rawseti(L, -2, index++);
            }
            lua_setfield(L, -2, "children");
            return true;
        }

        int hex_value(unsigned char value)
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

        std::string encode_hex(const unsigned char* data, std::size_t length)
        {
            static const char digits[] = "0123456789abcdef";
            std::string out(length * 2, '\0');
            for (std::size_t i = 0; i < length; ++i)
            {
                out[i * 2] = digits[(data[i] >> 4) & 0x0F];
                out[i * 2 + 1] = digits[data[i] & 0x0F];
            }
            return out;
        }

        bool decode_hex(const char* text, std::size_t length, std::string& out, std::string& error)
        {
            if (length % 2 != 0)
            {
                error = "hex string must have an even length";
                return false;
            }
            out.resize(length / 2);
            for (std::size_t i = 0; i < length; i += 2)
            {
                const int high = hex_value(static_cast<unsigned char>(text[i]));
                const int low = hex_value(static_cast<unsigned char>(text[i + 1]));
                if (high < 0 || low < 0)
                {
                    error = "hex string contains an invalid character";
                    return false;
                }
                out[i / 2] = static_cast<char>((high << 4) | low);
            }
            return true;
        }

        int base64_value(unsigned char value)
        {
            if (value >= 'A' && value <= 'Z')
            {
                return value - 'A';
            }
            if (value >= 'a' && value <= 'z')
            {
                return value - 'a' + 26;
            }
            if (value >= '0' && value <= '9')
            {
                return value - '0' + 52;
            }
            if (value == '+')
            {
                return 62;
            }
            if (value == '/')
            {
                return 63;
            }
            return -1;
        }

        std::string encode_base64(const unsigned char* data, std::size_t length)
        {
            static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            out.reserve(((length + 2) / 3) * 4);

            std::size_t i = 0;
            for (; i + 2 < length; i += 3)
            {
                const unsigned int block = (static_cast<unsigned int>(data[i]) << 16) | (static_cast<unsigned int>(data[i + 1]) << 8)
                    | static_cast<unsigned int>(data[i + 2]);
                out.push_back(alphabet[(block >> 18) & 0x3F]);
                out.push_back(alphabet[(block >> 12) & 0x3F]);
                out.push_back(alphabet[(block >> 6) & 0x3F]);
                out.push_back(alphabet[block & 0x3F]);
            }

            if (i < length)
            {
                const bool two = i + 1 < length;
                unsigned int block = static_cast<unsigned int>(data[i]) << 16;
                if (two)
                {
                    block |= static_cast<unsigned int>(data[i + 1]) << 8;
                }
                out.push_back(alphabet[(block >> 18) & 0x3F]);
                out.push_back(alphabet[(block >> 12) & 0x3F]);
                out.push_back(two ? alphabet[(block >> 6) & 0x3F] : '=');
                out.push_back('=');
            }
            return out;
        }

        bool decode_base64(const char* text, std::size_t length, std::string& out, std::string& error)
        {
            std::size_t padding = 0;
            if (length >= 1 && text[length - 1] == '=')
            {
                padding = 1;
                if (length >= 2 && text[length - 2] == '=')
                {
                    padding = 2;
                }
            }

            const std::size_t data_length = length - padding;
            if (padding > 0 && (length % 4) != 0)
            {
                error = "base64 string has invalid padding";
                return false;
            }
            if (data_length % 4 == 1)
            {
                error = "base64 string has an invalid length";
                return false;
            }
            if (padding > 0)
            {
                const std::size_t remainder = data_length % 4;
                const std::size_t expected = remainder == 0 ? 0 : 4 - remainder;
                if (padding != expected)
                {
                    error = "base64 string has invalid padding";
                    return false;
                }
            }

            out.clear();
            out.reserve((data_length * 3) / 4 + 3);
            unsigned int buffer = 0;
            int bits = 0;
            for (std::size_t i = 0; i < data_length; ++i)
            {
                const int value = base64_value(static_cast<unsigned char>(text[i]));
                if (value < 0)
                {
                    error = "base64 string contains an invalid character";
                    return false;
                }
                buffer = (buffer << 6) | static_cast<unsigned int>(value);
                bits += 6;
                if (bits >= 8)
                {
                    bits -= 8;
                    out.push_back(static_cast<char>((buffer >> bits) & 0xFFu));
                }
            }
            return true;
        }
    } // namespace

    bool json_encode_value(lua_State* L, int index, bool pretty, bool sort_keys, std::string& out, std::string& error, std::string* code)
    {
        const int indent = pretty ? 2 : -1;
        auto set_code = [&](const char* value) {
            if (code != nullptr)
            {
                *code = value;
            }
        };
        try
        {
            if (sort_keys)
            {
                json value;
                if (index <= 0)
                {
                    value = nullptr;
                }
                else if (!lua_to_json(L, index, value, 0, error))
                {
                    set_code("invalid_argument");
                    return false;
                }
                out = value.dump(indent);
            }
            else
            {
                nlohmann::ordered_json value;
                if (index <= 0)
                {
                    value = nullptr;
                }
                else if (!lua_to_ordered_json(L, index, value, 0, error))
                {
                    set_code("invalid_argument");
                    return false;
                }
                out = value.dump(indent);
            }
            return true;
        }
        catch (const std::exception& exception)
        {
            error = exception.what();
            set_code("json_error");
            return false;
        }
    }

    int json_encode(lua_State* L)
    {
        bool pretty = false;
        bool sort_keys = true;
        if (lua_istable(L, 2))
        {
            pretty = table_option_bool(L, 2, "pretty", false);
            sort_keys = table_option_bool(L, 2, "sort_keys", true);
        }
        else if (!lua_isnoneornil(L, 2))
        {
            return fail(L, "invalid_argument", "options must be a table");
        }

        std::string error;
        std::string code;
        const int index = lua_gettop(L) >= 1 ? 1 : 0;
        std::string text;
        if (!json_encode_value(L, index, pretty, sort_keys, text, error, &code))
        {
            return fail(L, code.empty() ? "invalid_argument" : code.c_str(), error);
        }
        lua_pushlstring(L, text.data(), text.size());
        return 1;
    }

    int json_decode(lua_State* L)
    {
        std::size_t length = 0;
        const char* text = luaL_checklstring(L, 1, &length);

        int max_depth = k_default_json_depth_limit;
        std::size_t max_input = k_max_json_input;
        if (!lua_isnoneornil(L, 2))
        {
            if (!lua_istable(L, 2))
            {
                return fail(L, "invalid_argument", "options must be a table");
            }
            lua_getfield(L, 2, "depth_limit");
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                lua_getfield(L, 2, "max_depth");
            }
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                const long long value = static_cast<long long>(lua_tointeger(L, -1));
                if (value < 1 || value > 1000000)
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "depth_limit must be between 1 and 1000000");
                }
                max_depth = static_cast<int>(value);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return fail(L, "invalid_argument", "depth_limit must be a number");
            }
            lua_pop(L, 1);

            lua_getfield(L, 2, "max_input_bytes");
            if (lua_type(L, -1) == LUA_TNUMBER)
            {
                const long long value = static_cast<long long>(lua_tointeger(L, -1));
                if (value < 1)
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "max_input_bytes must be positive");
                }
                max_input = static_cast<std::size_t>(value);
            }
            else if (!lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                return fail(L, "invalid_argument", "max_input_bytes must be a number");
            }
            lua_pop(L, 1);
        }

        if (length > max_input)
        {
            return fail(L, "json_error", "json input exceeds the size limit (" + std::to_string(max_input) + " bytes)");
        }

        std::string source(text != nullptr ? text : "", length);
        if (!json_depth_within_limit(source, max_depth))
        {
            return fail(L, "json_error", "json nesting exceeds the depth limit (" + std::to_string(max_depth) + ")");
        }

        try
        {
            const json value = json::parse(source);
            std::string error;
            if (!json_to_lua(L, value, 0, max_depth, error))
            {
                return fail(L, "json_error", error);
            }
            return 1;
        }
        catch (const std::exception& exception)
        {
            return fail(L, "json_error", exception.what());
        }
    }

    int xml_parse(lua_State* L)
    {
        std::size_t length = 0;
        const char* text = luaL_checklstring(L, 1, &length);
        if (length > k_max_xml_input)
        {
            return fail(L, "invalid_argument", "xml input is too large");
        }

        try
        {
            std::string source(text != nullptr ? text : "", length);
            XmlParser parser(source);
            XmlNode root;
            std::string error;
            if (!parser.parse(root, error))
            {
                return fail(L, "xml_error", error);
            }
            const int top = lua_gettop(L);
            if (!push_node(L, root))
            {
                lua_settop(L, top);
                return fail(L, "xml_error", "xml nesting exceeds the Lua stack limit");
            }
            return 1;
        }
        catch (const std::exception& exception)
        {
            return fail(L, "xml_error", exception.what());
        }
    }

    int xml_encode(lua_State* L)
    {
        if (!lua_istable(L, 1))
        {
            return fail(L, "invalid_argument", "node must be a table");
        }

        std::string output;
        std::string error;
        if (!encode_node(L, 1, 0, output, error))
        {
            return fail(L, "invalid_argument", error);
        }
        lua_pushlstring(L, output.data(), output.size());
        return 1;
    }

    int hex_encode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(data != nullptr ? data : "");
        const std::string text = encode_hex(bytes, length);
        lua_pushlstring(L, text.data(), text.size());
        return 1;
    }

    int hex_decode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* text = lua_tolstring(L, 1, &length);
        std::string binary;
        std::string error;
        if (!decode_hex(text != nullptr ? text : "", length, binary, error))
        {
            return fail(L, "invalid_argument", error);
        }
        lua_pushlstring(L, binary.data(), binary.size());
        return 1;
    }

    int base64_encode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(data != nullptr ? data : "");
        const std::string text = encode_base64(bytes, length);
        lua_pushlstring(L, text.data(), text.size());
        return 1;
    }

    int base64_decode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* text = lua_tolstring(L, 1, &length);
        std::string binary;
        std::string error;
        if (!decode_base64(text != nullptr ? text : "", length, binary, error))
        {
            return fail(L, "invalid_argument", error);
        }
        lua_pushlstring(L, binary.data(), binary.size());
        return 1;
    }

    int base64_xencode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a hex string");
        }
        std::size_t length = 0;
        const char* text = lua_tolstring(L, 1, &length);
        std::string binary;
        std::string error;
        if (!decode_hex(text != nullptr ? text : "", length, binary, error))
        {
            return fail(L, "invalid_argument", error);
        }
        const std::string encoded = encode_base64(reinterpret_cast<const unsigned char*>(binary.data()), binary.size());
        lua_pushlstring(L, encoded.data(), encoded.size());
        return 1;
    }

    int base64_xdecode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a base64 string");
        }
        std::size_t length = 0;
        const char* text = lua_tolstring(L, 1, &length);
        std::string binary;
        std::string error;
        if (!decode_base64(text != nullptr ? text : "", length, binary, error))
        {
            return fail(L, "invalid_argument", error);
        }
        const std::string encoded = encode_hex(reinterpret_cast<const unsigned char*>(binary.data()), binary.size());
        lua_pushlstring(L, encoded.data(), encoded.size());
        return 1;
    }
} // namespace selenite
