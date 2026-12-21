#include "selenite_codecs.hpp"
#include "selenite_lua_util.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <array>
#include <string>
#include <string_view>
#include <unordered_map>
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
        constexpr std::size_t k_max_csv_input = 8 * 1024 * 1024;
        constexpr std::size_t k_max_csv_output = 64 * 1024 * 1024;
        constexpr std::size_t k_max_csv_rows = 100000;
        constexpr std::size_t k_max_csv_columns = 1024;
        constexpr std::size_t k_max_html_input = 8 * 1024 * 1024;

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
            std::size_t integer_key_count = 0;
            long long min_key = 0;
            long long max_key = 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) == LUA_TNUMBER)
                {
                    const double key = static_cast<double>(lua_tonumber(L, -2));
                    if (key >= 1.0 && key <= 9007199254740992.0 && key == std::floor(key))
                    {
                        const long long integer_key = static_cast<long long>(key);
                        if (integer_key_count == 0)
                        {
                            min_key = integer_key;
                            max_key = integer_key;
                        }
                        else
                        {
                            min_key = std::min(min_key, integer_key);
                            max_key = std::max(max_key, integer_key);
                        }
                        ++integer_key_count;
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

            const bool array_like = all_integer_keys && integer_key_count > 0 && min_key == 1 && max_key == static_cast<long long>(integer_key_count);

            if (array_like)
            {
                Json array = Json::array();
                const std::size_t count = integer_key_count;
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
                object.emplace(std::move(key), std::move(value));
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
                    lua_util::push_lua_integer(L, static_cast<long long>(number));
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
                lua_util::push_lua_integer(L, number);
                return true;
            }
            if (value.is_number_float())
            {
                lua_pushnumber(L, static_cast<lua_Number>(value.get<double>()));
                return true;
            }
            if (value.is_string())
            {
                const std::string& text = value.get_ref<const std::string&>();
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
                    lua_rawset(L, table);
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

        bool json_depth_within_limit(std::string_view source, int limit)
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

            bool decode_entities(std::string_view raw, std::string& out)
            {
                out.reserve(out.size() + raw.size());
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
                    if (end == std::string_view::npos)
                    {
                        return fail("unterminated entity");
                    }
                    const std::string_view entity = raw.substr(i + 1, end - i - 1);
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
                    const std::string_view raw(source_.data() + start, position_ - start);
                    ++position_;
                    std::string value;
                    if (!decode_entities(raw, value))
                    {
                        return false;
                    }
                    bool duplicate = false;
                    if (node.attributes.size() >= 16)
                    {
                        if (attribute_names.empty())
                        {
                            attribute_names.reserve(node.attributes.size() + 1);
                            for (const auto& existing : node.attributes)
                            {
                                attribute_names.insert(existing.first);
                            }
                        }
                        duplicate = !attribute_names.insert(attribute_name).second;
                    }
                    else
                    {
                        for (const auto& existing : node.attributes)
                        {
                            if (existing.first == attribute_name)
                            {
                                duplicate = true;
                                break;
                            }
                        }
                    }
                    if (duplicate)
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
                    const std::string_view raw(source_.data() + start, position_ - start);
                    if (!decode_entities(raw, node.text))
                    {
                        return false;
                    }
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
                lua_rawset(L, -3);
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
            static const std::array<std::int8_t, 256> table = []() {
                std::array<std::int8_t, 256> values{};
                values.fill(static_cast<std::int8_t>(-1));
                for (int i = 0; i < 256; ++i)
                {
                    const unsigned char c = static_cast<unsigned char>(i);
                    if (c >= '0' && c <= '9')
                    {
                        values[static_cast<std::size_t>(i)] = static_cast<std::int8_t>(c - '0');
                    }
                    else if (c >= 'a' && c <= 'f')
                    {
                        values[static_cast<std::size_t>(i)] = static_cast<std::int8_t>(c - 'a' + 10);
                    }
                    else if (c >= 'A' && c <= 'F')
                    {
                        values[static_cast<std::size_t>(i)] = static_cast<std::int8_t>(c - 'A' + 10);
                    }
                }
                return values;
            }();
            return table[value];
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
            std::string out(((length + 2) / 3) * 4, '\0');
            char* dest = out.data();
            std::size_t pos = 0;

            std::size_t i = 0;
            for (; i + 2 < length; i += 3)
            {
                const unsigned int block = (static_cast<unsigned int>(data[i]) << 16) | (static_cast<unsigned int>(data[i + 1]) << 8)
                    | static_cast<unsigned int>(data[i + 2]);
                dest[pos++] = alphabet[(block >> 18) & 0x3F];
                dest[pos++] = alphabet[(block >> 12) & 0x3F];
                dest[pos++] = alphabet[(block >> 6) & 0x3F];
                dest[pos++] = alphabet[block & 0x3F];
            }

            if (i < length)
            {
                const bool two = i + 1 < length;
                unsigned int block = static_cast<unsigned int>(data[i]) << 16;
                if (two)
                {
                    block |= static_cast<unsigned int>(data[i + 1]) << 8;
                }
                dest[pos++] = alphabet[(block >> 18) & 0x3F];
                dest[pos++] = alphabet[(block >> 12) & 0x3F];
                dest[pos++] = two ? alphabet[(block >> 6) & 0x3F] : '=';
                dest[pos++] = '=';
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

            const std::size_t full_groups = data_length / 4;
            const std::size_t remainder = data_length % 4;
            const std::size_t output_length = full_groups * 3 + (remainder == 2 ? 1 : remainder == 3 ? 2 : 0);
            out.resize(output_length);
            char* dest = out.data();
            std::size_t pos = 0;
            static const std::array<std::int8_t, 256> table = []() {
                std::array<std::int8_t, 256> values{};
                values.fill(static_cast<std::int8_t>(-1));
                for (int i = 0; i < 256; ++i)
                {
                    const int value = base64_value(static_cast<unsigned char>(i));
                    if (value >= 0)
                    {
                        values[static_cast<std::size_t>(i)] = static_cast<std::int8_t>(value);
                    }
                }
                return values;
            }();
            std::size_t i = 0;
            for (; i + 3 < data_length; i += 4)
            {
                const int v0 = table[static_cast<unsigned char>(text[i])];
                const int v1 = table[static_cast<unsigned char>(text[i + 1])];
                const int v2 = table[static_cast<unsigned char>(text[i + 2])];
                const int v3 = table[static_cast<unsigned char>(text[i + 3])];
                if ((v0 | v1 | v2 | v3) < 0)
                {
                    error = "base64 string contains an invalid character";
                    return false;
                }
                const unsigned int block = (static_cast<unsigned int>(v0) << 18) | (static_cast<unsigned int>(v1) << 12)
                    | (static_cast<unsigned int>(v2) << 6) | static_cast<unsigned int>(v3);
                dest[pos++] = static_cast<char>((block >> 16) & 0xFFu);
                dest[pos++] = static_cast<char>((block >> 8) & 0xFFu);
                dest[pos++] = static_cast<char>(block & 0xFFu);
            }
            unsigned int buffer = 0;
            int bits = 0;
            for (; i < data_length; ++i)
            {
                const int value = table[static_cast<unsigned char>(text[i])];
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
                    dest[pos++] = static_cast<char>((buffer >> bits) & 0xFFu);
                }
            }
            out.resize(pos);
            return true;
        }

        std::string read_lua_string(lua_State* L, int index)
        {
            std::size_t length = 0;
            const char* data = lua_tolstring(L, index, &length);
            return std::string(data != nullptr ? data : "", length);
        }

        bool read_lua_array(lua_State* L, int index, std::size_t& length, std::string& error, const char* label)
        {
            index = normalize_index(L, index);
            if (!lua_istable(L, index))
            {
                error = std::string(label) + " must be an array";
                return false;
            }
            const std::size_t count = table_length(L, index);
            std::size_t seen = 0;
            lua_pushnil(L);
            while (lua_next(L, index) != 0)
            {
                if (lua_type(L, -2) != LUA_TNUMBER)
                {
                    lua_pop(L, 2);
                    error = std::string(label) + " must be an array";
                    return false;
                }
                const lua_Number number = lua_tonumber(L, -2);
                if (!(number >= 1 && number <= static_cast<lua_Number>(count)))
                {
                    lua_pop(L, 2);
                    error = std::string(label) + " must be an array";
                    return false;
                }
                const lua_Integer integer = static_cast<lua_Integer>(number);
                if (number != static_cast<lua_Number>(integer))
                {
                    lua_pop(L, 2);
                    error = std::string(label) + " must be an array";
                    return false;
                }
                ++seen;
                lua_pop(L, 1);
            }
            if (seen != count)
            {
                error = std::string(label) + " must be an array";
                return false;
            }
            length = count;
            return true;
        }

        bool consume_csv_newline(std::string_view input, std::size_t& position)
        {
            if (position >= input.size())
            {
                return false;
            }
            if (input[position] == '\r')
            {
                ++position;
                if (position < input.size() && input[position] == '\n')
                {
                    ++position;
                }
                return true;
            }
            if (input[position] == '\n')
            {
                ++position;
                return true;
            }
            return false;
        }

        bool parse_csv_rows(std::string_view input, char delimiter, std::vector<std::vector<std::string>>& rows, std::string& error)
        {
            rows.clear();
            std::size_t position = 0;
            if (input.size() >= 3 && static_cast<unsigned char>(input[0]) == 0xEF && static_cast<unsigned char>(input[1]) == 0xBB
                && static_cast<unsigned char>(input[2]) == 0xBF)
            {
                position = 3;
            }
            while (position < input.size())
            {
                if (rows.size() >= k_max_csv_rows)
                {
                    error = "csv input exceeds the row limit (" + std::to_string(k_max_csv_rows) + ")";
                    return false;
                }
                std::vector<std::string> row;
                bool record_end = false;
                while (!record_end)
                {
                    if (row.size() >= k_max_csv_columns)
                    {
                        error = "csv row exceeds the column limit (" + std::to_string(k_max_csv_columns) + ")";
                        return false;
                    }
                    std::string field;
                    if (position < input.size() && input[position] == '"')
                    {
                        ++position;
                        bool closed = false;
                        while (position < input.size())
                        {
                            const char c = input[position++];
                            if (c == '"')
                            {
                                if (position < input.size() && input[position] == '"')
                                {
                                    field.push_back('"');
                                    ++position;
                                }
                                else
                                {
                                    closed = true;
                                    break;
                                }
                            }
                            else
                            {
                                field.push_back(c);
                            }
                        }
                        if (!closed)
                        {
                            error = "unterminated quoted csv field";
                            return false;
                        }
                        row.push_back(std::move(field));
                        if (position >= input.size())
                        {
                            record_end = true;
                        }
                        else if (input[position] == delimiter)
                        {
                            ++position;
                        }
                        else if (input[position] == '\r' || input[position] == '\n')
                        {
                            consume_csv_newline(input, position);
                            record_end = true;
                        }
                        else
                        {
                            error = "unexpected character after closing csv quote";
                            return false;
                        }
                    }
                    else
                    {
                        const std::size_t start = position;
                        while (position < input.size())
                        {
                            const char c = input[position];
                            if (c == delimiter || c == '\r' || c == '\n')
                            {
                                break;
                            }
                            if (c == '"')
                            {
                                error = "unexpected quote in unquoted csv field";
                                return false;
                            }
                            ++position;
                        }
                        field.assign(input.data() + start, position - start);
                        row.push_back(std::move(field));
                        if (position >= input.size())
                        {
                            record_end = true;
                        }
                        else if (input[position] == delimiter)
                        {
                            ++position;
                        }
                        else
                        {
                            consume_csv_newline(input, position);
                            record_end = true;
                        }
                    }
                }
                rows.push_back(std::move(row));
            }
            return true;
        }

        bool validate_csv_headers(const std::vector<std::string>& headers, std::string& error)
        {
            std::unordered_set<std::string> seen;
            for (const auto& header : headers)
            {
                if (header.empty())
                {
                    error = "csv header names must not be empty";
                    return false;
                }
                if (!seen.insert(header).second)
                {
                    error = "duplicate csv header name: " + header;
                    return false;
                }
            }
            return true;
        }

        bool read_csv_headers(lua_State* L, int index, std::vector<std::string>& headers, std::string& error)
        {
            index = normalize_index(L, index);
            std::size_t count = 0;
            if (!read_lua_array(L, index, count, error, "csv header"))
            {
                return false;
            }
            if (count == 0)
            {
                error = "csv header must not be empty";
                return false;
            }
            if (count > k_max_csv_columns)
            {
                error = "csv header exceeds the column limit (" + std::to_string(k_max_csv_columns) + ")";
                return false;
            }
            headers.clear();
            headers.reserve(count);
            for (std::size_t i = 1; i <= count; ++i)
            {
                lua_rawgeti(L, index, static_cast<int>(i));
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    error = "csv header names must be strings";
                    return false;
                }
                headers.push_back(read_lua_string(L, -1));
                lua_pop(L, 1);
            }
            return validate_csv_headers(headers, error);
        }

        bool read_header_row(
            lua_State* L, int row_index, const std::vector<std::string>& headers, const std::unordered_map<std::string, std::size_t>& header_index,
            std::vector<std::string>& values, std::string& error)
        {
            row_index = normalize_index(L, row_index);
            values.assign(headers.size(), std::string());
            bool saw_array = false;
            bool saw_map = false;
            lua_pushnil(L);
            while (lua_next(L, row_index) != 0)
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 2);
                    error = "csv row values must be strings";
                    return false;
                }
                const std::string value = read_lua_string(L, -1);
                if (lua_type(L, -2) == LUA_TNUMBER)
                {
                    if (saw_map)
                    {
                        lua_pop(L, 2);
                        error = "csv row cannot mix array indexes and header names";
                        return false;
                    }
                    saw_array = true;
                    const lua_Number number = lua_tonumber(L, -2);
                    if (!(number >= 1 && number <= static_cast<lua_Number>(headers.size())))
                    {
                        lua_pop(L, 2);
                        error = "csv row column index is out of range";
                        return false;
                    }
                    const lua_Integer integer = static_cast<lua_Integer>(number);
                    if (number != static_cast<lua_Number>(integer))
                    {
                        lua_pop(L, 2);
                        error = "csv row column index is out of range";
                        return false;
                    }
                    values[static_cast<std::size_t>(integer) - 1] = value;
                }
                else if (lua_type(L, -2) == LUA_TSTRING)
                {
                    if (saw_array)
                    {
                        lua_pop(L, 2);
                        error = "csv row cannot mix array indexes and header names";
                        return false;
                    }
                    saw_map = true;
                    const std::string key = read_lua_string(L, -2);
                    const auto found = header_index.find(key);
                    if (found == header_index.end())
                    {
                        lua_pop(L, 2);
                        error = "csv row contains unknown header: " + key;
                        return false;
                    }
                    values[found->second] = value;
                }
                else
                {
                    lua_pop(L, 2);
                    error = "csv row keys must be array indexes or header names";
                    return false;
                }
                lua_pop(L, 1);
            }
            return true;
        }

        void append_csv_field(std::string& out, const std::string& field, char delimiter)
        {
            const bool quote = field.find(delimiter) != std::string::npos || field.find('"') != std::string::npos
                || field.find('\r') != std::string::npos || field.find('\n') != std::string::npos;
            if (!quote)
            {
                out += field;
                return;
            }
            out.push_back('"');
            for (char c : field)
            {
                if (c == '"')
                {
                    out += "\"\"";
                }
                else
                {
                    out.push_back(c);
                }
            }
            out.push_back('"');
        }

        bool append_csv_record(std::string& out, const std::vector<std::string>& fields, char delimiter, std::string& error)
        {
            for (std::size_t i = 0; i < fields.size(); ++i)
            {
                if (i > 0)
                {
                    out.push_back(delimiter);
                }
                append_csv_field(out, fields[i], delimiter);
                if (out.size() > k_max_csv_output)
                {
                    error = "csv output exceeds the size limit (" + std::to_string(k_max_csv_output) + " bytes)";
                    return false;
                }
            }
            out += "\r\n";
            if (out.size() > k_max_csv_output)
            {
                error = "csv output exceeds the size limit (" + std::to_string(k_max_csv_output) + " bytes)";
                return false;
            }
            return true;
        }

        bool decode_form_component(std::string_view input, std::string& out, std::string& error)
        {
            out.clear();
            out.reserve(input.size());
            for (std::size_t i = 0; i < input.size(); ++i)
            {
                const unsigned char value = static_cast<unsigned char>(input[i]);
                if (value == '+')
                {
                    out.push_back(' ');
                    continue;
                }
                if (value == '%')
                {
                    if (i + 2 >= input.size())
                    {
                        error = "malformed percent escape in form body";
                        return false;
                    }
                    const int high = hex_value(static_cast<unsigned char>(input[i + 1]));
                    const int low = hex_value(static_cast<unsigned char>(input[i + 2]));
                    if (high < 0 || low < 0)
                    {
                        error = "malformed percent escape in form body";
                        return false;
                    }
                    out.push_back(static_cast<char>((high << 4) | low));
                    i += 2;
                    continue;
                }
                out.push_back(static_cast<char>(value));
            }
            return true;
        }

        bool form_unreserved(unsigned char value)
        {
            return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') || value == '-' || value == '_'
                || value == '.' || value == '~';
        }

        void append_form_component(std::string& out, std::string_view input)
        {
            static const char digits[] = "0123456789ABCDEF";
            for (unsigned char value : input)
            {
                if (form_unreserved(value))
                {
                    out.push_back(static_cast<char>(value));
                }
                else if (value == ' ')
                {
                    out.push_back('+');
                }
                else
                {
                    out.push_back('%');
                    out.push_back(digits[(value >> 4) & 0x0F]);
                    out.push_back(digits[value & 0x0F]);
                }
            }
        }

        bool parse_form_urlencoded_view(std::string_view input, std::vector<std::pair<std::string, std::string>>& out, std::string& error)
        {
            out.clear();
            std::size_t start = 0;
            while (start <= input.size())
            {
                const std::size_t amp = input.find('&', start);
                const std::size_t end = amp == std::string_view::npos ? input.size() : amp;
                if (end > start)
                {
                    std::size_t equal = input.find('=', start);
                    if (equal == std::string_view::npos || equal >= end)
                    {
                        equal = end;
                    }
                    const std::string_view raw_key = input.substr(start, equal - start);
                    const std::string_view raw_value = equal < end ? input.substr(equal + 1, end - equal - 1) : std::string_view();
                    std::string key;
                    std::string value;
                    if (!decode_form_component(raw_key, key, error) || !decode_form_component(raw_value, value, error))
                    {
                        return false;
                    }
                    out.emplace_back(std::move(key), std::move(value));
                }
                if (amp == std::string_view::npos)
                {
                    break;
                }
                start = amp + 1;
            }
            return true;
        }
    } // namespace

    bool parse_form_urlencoded(const std::string& input, std::vector<std::pair<std::string, std::string>>& out, std::string& error)
    {
        return parse_form_urlencoded_view(input, out, error);
    }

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
                long long value = 0;
                if (!lua_util::lua_to_int64(L, -1, value) || value < 1 || value > 1000000)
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
                long long value = 0;
                if (!lua_util::lua_to_int64(L, -1, value) || value < 1)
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

        const std::string_view source(text != nullptr ? text : "", length);
        if (!json_depth_within_limit(source, max_depth))
        {
            return fail(L, "json_error", "json nesting exceeds the depth limit (" + std::to_string(max_depth) + ")");
        }

        try
        {
            const json value = json::parse(source.begin(), source.end());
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

    int csv_encode(lua_State* L)
    {
        if (!lua_istable(L, 1))
        {
            return fail(L, "invalid_argument", "rows must be a table");
        }

        char delimiter = ',';
        bool has_header = false;
        std::vector<std::string> headers;
        std::unordered_map<std::string, std::size_t> header_index;
        if (!lua_isnoneornil(L, 2))
        {
            if (!lua_istable(L, 2))
            {
                return fail(L, "invalid_argument", "options must be a table");
            }
            lua_getfield(L, 2, "delimiter");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "delimiter must be a string");
                }
                std::size_t length = 0;
                const char* text = lua_tolstring(L, -1, &length);
                if (length != 1 || text[0] == '"' || text[0] == '\r' || text[0] == '\n')
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "delimiter must be a single character that is not a quote or newline");
                }
                delimiter = text[0];
            }
            lua_pop(L, 1);
            lua_getfield(L, 2, "header");
            if (!lua_isnil(L, -1))
            {
                if (!lua_istable(L, -1))
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "header must be an array of strings");
                }
                std::string error;
                if (!read_csv_headers(L, -1, headers, error))
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", error);
                }
                has_header = true;
                for (std::size_t i = 0; i < headers.size(); ++i)
                {
                    header_index.emplace(headers[i], i);
                }
            }
            lua_pop(L, 1);
        }

        std::string error;
        std::size_t row_count = 0;
        if (!read_lua_array(L, 1, row_count, error, "csv rows"))
        {
            return fail(L, "invalid_argument", error);
        }
        if (row_count > k_max_csv_rows || (has_header && row_count + 1 > k_max_csv_rows))
        {
            return fail(L, "invalid_argument", "csv rows exceed the row limit (" + std::to_string(k_max_csv_rows) + ")");
        }

        std::string output;
        if (has_header && !append_csv_record(output, headers, delimiter, error))
        {
            return fail(L, "invalid_argument", error);
        }
        for (std::size_t i = 1; i <= row_count; ++i)
        {
            lua_rawgeti(L, 1, static_cast<int>(i));
            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);
                return fail(L, "invalid_argument", "csv row must be a table");
            }
            std::vector<std::string> fields;
            if (has_header)
            {
                if (!read_header_row(L, -1, headers, header_index, fields, error))
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", error);
                }
            }
            else
            {
                std::size_t column_count = 0;
                if (!read_lua_array(L, -1, column_count, error, "csv row"))
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", error);
                }
                if (column_count > k_max_csv_columns)
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "csv row exceeds the column limit (" + std::to_string(k_max_csv_columns) + ")");
                }
                fields.reserve(column_count);
                for (std::size_t j = 1; j <= column_count; ++j)
                {
                    lua_rawgeti(L, -1, static_cast<int>(j));
                    if (lua_type(L, -1) != LUA_TSTRING)
                    {
                        lua_pop(L, 2);
                        return fail(L, "invalid_argument", "csv row values must be strings");
                    }
                    fields.push_back(read_lua_string(L, -1));
                    lua_pop(L, 1);
                }
            }
            const bool ok = append_csv_record(output, fields, delimiter, error);
            lua_pop(L, 1);
            if (!ok)
            {
                return fail(L, "invalid_argument", error);
            }
        }
        lua_pushlstring(L, output.data(), output.size());
        return 1;
    }

    int csv_decode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        if (length > k_max_csv_input)
        {
            return fail(L, "csv_error", "csv input exceeds the size limit (" + std::to_string(k_max_csv_input) + " bytes)");
        }

        char delimiter = ',';
        bool header = false;
        if (!lua_isnoneornil(L, 2))
        {
            if (!lua_istable(L, 2))
            {
                return fail(L, "invalid_argument", "options must be a table");
            }
            lua_getfield(L, 2, "delimiter");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "delimiter must be a string");
                }
                std::size_t delimiter_length = 0;
                const char* text = lua_tolstring(L, -1, &delimiter_length);
                if (delimiter_length != 1 || text[0] == '"' || text[0] == '\r' || text[0] == '\n')
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "delimiter must be a single character that is not a quote or newline");
                }
                delimiter = text[0];
            }
            lua_pop(L, 1);
            lua_getfield(L, 2, "header");
            if (!lua_isnil(L, -1))
            {
                if (lua_type(L, -1) != LUA_TBOOLEAN)
                {
                    lua_pop(L, 1);
                    return fail(L, "invalid_argument", "header must be a boolean");
                }
                header = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);
        }

        std::vector<std::vector<std::string>> rows;
        std::string error;
        if (!parse_csv_rows(std::string_view(data != nullptr ? data : "", length), delimiter, rows, error))
        {
            return fail(L, "csv_error", error);
        }

        if (!header)
        {
            lua_createtable(L, static_cast<int>(rows.size()), 0);
            for (std::size_t i = 0; i < rows.size(); ++i)
            {
                lua_createtable(L, static_cast<int>(rows[i].size()), 0);
                for (std::size_t j = 0; j < rows[i].size(); ++j)
                {
                    lua_pushlstring(L, rows[i][j].data(), rows[i][j].size());
                    lua_rawseti(L, -2, static_cast<int>(j + 1));
                }
                lua_rawseti(L, -2, static_cast<int>(i + 1));
            }
            return 1;
        }

        if (rows.empty())
        {
            lua_createtable(L, 0, 0);
            return 1;
        }
        const std::vector<std::string>& headers = rows[0];
        if (!validate_csv_headers(headers, error))
        {
            return fail(L, "csv_error", error);
        }
        for (std::size_t i = 1; i < rows.size(); ++i)
        {
            if (rows[i].size() > headers.size())
            {
                return fail(L, "csv_error", "csv row has more fields than headers");
            }
        }
        lua_createtable(L, static_cast<int>(rows.size() - 1), 0);
        for (std::size_t i = 1; i < rows.size(); ++i)
        {
            lua_createtable(L, 0, static_cast<int>(headers.size()));
            for (std::size_t j = 0; j < headers.size(); ++j)
            {
                lua_pushlstring(L, headers[j].data(), headers[j].size());
                if (j < rows[i].size())
                {
                    lua_pushlstring(L, rows[i][j].data(), rows[i][j].size());
                }
                else
                {
                    lua_pushlstring(L, "", 0);
                }
                lua_rawset(L, -3);
            }
            lua_rawseti(L, -2, static_cast<int>(i));
        }
        return 1;
    }

    int html_escape(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        if (length > k_max_html_input)
        {
            return fail(L, "invalid_argument", "html input exceeds the size limit (" + std::to_string(k_max_html_input) + " bytes)");
        }
        std::string output;
        output.reserve(length);
        for (std::size_t i = 0; i < length; ++i)
        {
            switch (data[i])
            {
                case '&':
                    output += "&amp;";
                    break;
                case '<':
                    output += "&lt;";
                    break;
                case '>':
                    output += "&gt;";
                    break;
                case '"':
                    output += "&quot;";
                    break;
                case '\'':
                    output += "&#39;";
                    break;
                default:
                    output.push_back(data[i]);
                    break;
            }
        }
        lua_pushlstring(L, output.data(), output.size());
        return 1;
    }

    int form_encode(lua_State* L)
    {
        if (!lua_istable(L, 1))
        {
            return fail(L, "invalid_argument", "fields must be a table");
        }
        std::vector<std::pair<std::string_view, std::string_view>> fields;
        lua_pushnil(L);
        while (lua_next(L, 1) != 0)
        {
            if (lua_type(L, -2) != LUA_TSTRING)
            {
                lua_pop(L, 2);
                return fail(L, "invalid_argument", "form field names must be strings");
            }
            if (lua_type(L, -1) != LUA_TSTRING)
            {
                lua_pop(L, 2);
                return fail(L, "invalid_argument", "form field values must be strings");
            }
            std::size_t key_length = 0;
            std::size_t value_length = 0;
            const char* key = lua_tolstring(L, -2, &key_length);
            const char* value = lua_tolstring(L, -1, &value_length);
            fields.emplace_back(std::string_view(key, key_length), std::string_view(value, value_length));
            lua_pop(L, 1);
        }
        std::sort(fields.begin(), fields.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
        std::string output;
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            if (i > 0)
            {
                output.push_back('&');
            }
            append_form_component(output, fields[i].first);
            output.push_back('=');
            append_form_component(output, fields[i].second);
        }
        lua_pushlstring(L, output.data(), output.size());
        return 1;
    }

    int form_decode(lua_State* L)
    {
        if (lua_type(L, 1) != LUA_TSTRING)
        {
            return fail(L, "invalid_argument", "value must be a string");
        }
        std::size_t length = 0;
        const char* data = lua_tolstring(L, 1, &length);
        std::vector<std::pair<std::string, std::string>> fields;
        std::string error;
        if (!parse_form_urlencoded_view(std::string_view(data != nullptr ? data : "", length), fields, error))
        {
            return fail(L, "invalid_form", error);
        }
        lua_createtable(L, 0, static_cast<int>(fields.size()));
        for (const auto& field : fields)
        {
            lua_pushlstring(L, field.first.data(), field.first.size());
            lua_pushlstring(L, field.second.data(), field.second.size());
            lua_rawset(L, -3);
        }
        return 1;
    }
} // namespace selenite
