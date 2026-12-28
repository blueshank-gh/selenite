assert(selenite.codecs ~= nil, "selenite.codecs missing")
assert(selenite.codecs.json ~= nil, "selenite.codecs.json missing")
assert(selenite.codecs.xml ~= nil, "selenite.codecs.xml missing")
assert(selenite.codecs.csv ~= nil, "selenite.codecs.csv missing")
assert(selenite.codecs.html ~= nil, "selenite.codecs.html missing")
assert(selenite.codecs.form ~= nil, "selenite.codecs.form missing")
assert(type(selenite.codecs.json.encode) == "function", "json.encode missing")
assert(type(selenite.codecs.json.decode) == "function", "json.decode missing")
assert(type(selenite.codecs.xml.parse) == "function", "xml.parse missing")
assert(type(selenite.codecs.xml.encode) == "function", "xml.encode missing")
assert(type(selenite.codecs.csv.encode) == "function", "csv.encode missing")
assert(type(selenite.codecs.csv.decode) == "function", "csv.decode missing")
assert(type(selenite.codecs.html.escape) == "function", "html.escape missing")
assert(type(selenite.codecs.form.encode) == "function", "form.encode missing")
assert(type(selenite.codecs.form.decode) == "function", "form.decode missing")

local value = {
    name = "lua",
    count = 3,
    ratio = 0.5,
    ok = true,
    tags = { "a", "b", "c" },
    nested = {
        deep = { value = 42 },
        list = { 1, 2, 3 },
    },
    empty = {},
}

local text, err = selenite.codecs.json.encode(value)
assert(type(text) == "string" and err == nil, "json encode failed: " .. tostring(err and err.message))
local back, decode_err = selenite.codecs.json.decode(text)
assert(back ~= nil and decode_err == nil, "json decode failed: " .. tostring(decode_err and decode_err.message))
assert(back.name == "lua", "json name")
assert(back.count == 3, "json count")
assert(math.abs(back.ratio - 0.5) < 1e-12, "json ratio")
assert(back.ok == true, "json boolean")
assert(#back.tags == 3 and back.tags[2] == "b", "json array")
assert(back.nested.deep.value == 42, "json nested object")
assert(#back.nested.list == 3 and back.nested.list[3] == 3, "json nested array")
assert(type(back.empty) == "table" and next(back.empty) == nil, "json empty table becomes object")

assert(selenite.codecs.json.encode({ 1, 2, 3 }) == "[1,2,3]", "consecutive integer keys become an array")
assert(selenite.codecs.json.encode({}) == "{}", "empty table becomes an object")

local null_value, null_err = selenite.codecs.json.decode("null")
assert(null_value == nil and null_err == nil, "json null decodes to nil")

local bad_value, bad_err = selenite.codecs.json.decode('{"a":')
assert(bad_value == nil and bad_err ~= nil, "json decode error should be reported")

local mixed_value, mixed_err = selenite.codecs.json.encode({ [1.5] = 1 })
assert(mixed_value == nil and mixed_err ~= nil, "non-string object key should error")

local sparse_value, sparse_err = selenite.codecs.json.encode({ [1] = "a", [3] = "c" })
assert(sparse_value == nil and sparse_err ~= nil, "non-consecutive integer keys should error")

local source = '<root id="7" kind="demo"><item>one &amp; two</item><item><name>x</name></item><empty/></root>'
local doc, xml_err = selenite.codecs.xml.parse(source)
assert(doc ~= nil and xml_err == nil, "xml parse failed: " .. tostring(xml_err and xml_err.message))
assert(doc.name == "root", "xml root name")
assert(doc.attributes.id == "7", "xml attribute id")
assert(doc.attributes.kind == "demo", "xml attribute kind")
assert(#doc.children == 3, "xml child count")
assert(doc.children[1].name == "item", "xml first child")
assert(doc.children[1].text == "one & two", "xml entity text: " .. tostring(doc.children[1].text))
assert(doc.children[2].children[1].name == "name", "xml nested child")
assert(doc.children[2].children[1].text == "x", "xml nested text")
assert(doc.children[3].name == "empty", "xml self closing child")
assert(doc.children[3].text == "" and #doc.children[3].children == 0, "xml empty child")
assert(type(doc.text) == "string", "xml text field present")

local encoded, encode_err = selenite.codecs.xml.encode(doc)
assert(type(encoded) == "string" and encode_err == nil, "xml encode failed: " .. tostring(encode_err and encode_err.message))
local again, again_err = selenite.codecs.xml.parse(encoded)
assert(again ~= nil and again_err == nil, "xml reparse failed: " .. tostring(again_err and again_err.message))
assert(again.name == "root", "xml round-trip root")
assert(again.attributes.id == "7" and again.attributes.kind == "demo", "xml round-trip attributes")
assert(#again.children == 3, "xml round-trip child count")
assert(again.children[1].text == "one & two", "xml round-trip text")
assert(again.children[2].children[1].text == "x", "xml round-trip nested text")
assert(again.children[3].name == "empty" and #again.children[3].children == 0, "xml round-trip empty child")

local entities, entity_err = selenite.codecs.xml.parse('<r a="&quot;q&quot; &amp; &apos;a&apos;">&lt;x&gt;</r>')
assert(entities ~= nil and entity_err == nil, "xml entities parse failed")
assert(entities.attributes.a == '"q" & \'a\'', "xml attribute entities: " .. tostring(entities.attributes.a))
assert(entities.text == "<x>", "xml text entities: " .. tostring(entities.text))

local manual = {
    name = "note",
    attributes = { to = "a&b" },
    text = "x < y",
    children = { { name = "child", text = "z" } },
}
local manual_text, manual_err = selenite.codecs.xml.encode(manual)
assert(type(manual_text) == "string" and manual_err == nil, "xml manual encode failed")
local manual_back, manual_parse_err = selenite.codecs.xml.parse(manual_text)
assert(manual_back ~= nil and manual_parse_err == nil, "xml manual reparse failed")
assert(manual_back.name == "note", "xml manual name")
assert(manual_back.attributes.to == "a&b", "xml manual attribute escaping")
assert(manual_back.text == "x < y", "xml manual text escaping")
assert(manual_back.children[1].text == "z", "xml manual child")

local doctype, doctype_err = selenite.codecs.xml.parse('<!DOCTYPE root><root/>')
assert(doctype == nil and doctype_err ~= nil, "DOCTYPE should be rejected")

local custom, custom_err = selenite.codecs.xml.parse("<r>&custom;</r>")
assert(custom == nil and custom_err ~= nil, "custom entity should be rejected")

local mismatched, mismatched_err = selenite.codecs.xml.parse("<a><b></a></b>")
assert(mismatched == nil and mismatched_err ~= nil, "mismatched tags should be rejected")

local hex_text = assert(selenite.codecs.hex.encode("\0\1\2\255"))
assert(hex_text == "000102ff", "hex encode: " .. tostring(hex_text))
assert(selenite.codecs.hex.decode(hex_text) == "\0\1\2\255", "hex decode")
local bad_hex, bad_hex_err = selenite.codecs.hex.decode("0g")
assert(bad_hex == nil and bad_hex_err ~= nil, "hex invalid character")
local odd_hex, odd_hex_err = selenite.codecs.hex.decode("abc")
assert(odd_hex == nil and odd_hex_err ~= nil, "hex odd length")

local base64_text = assert(selenite.codecs.base64.encode("hello"))
assert(base64_text == "aGVsbG8=", "base64 encode: " .. tostring(base64_text))
assert(selenite.codecs.base64.decode(base64_text) == "hello", "base64 decode")
assert(selenite.codecs.base64.decode("aGVsbG8") == "hello", "base64 unpadded decode")
local bad_base64, bad_base64_err = selenite.codecs.base64.decode("!!!!")
assert(bad_base64 == nil and bad_base64_err ~= nil, "base64 invalid character")
local bad_padding, bad_padding_err = selenite.codecs.base64.decode("aGVsbG8=x")
assert(bad_padding == nil and bad_padding_err ~= nil, "base64 invalid padding")

local base64_hex = assert(selenite.codecs.base64.xencode("000102ff"))
assert(base64_hex == "AAEC/w==", "base64 xencode: " .. tostring(base64_hex))
assert(selenite.codecs.base64.xdecode(base64_hex) == "000102ff", "base64 xdecode")
local bad_xencode, bad_xencode_err = selenite.codecs.base64.xencode("zz")
assert(bad_xencode == nil and bad_xencode_err ~= nil, "base64 xencode invalid hex")

for length = 0, 8 do
    local sample = ("\0\1\2\3\4\5\6\7"):sub(1, length)
    assert(selenite.codecs.hex.decode(assert(selenite.codecs.hex.encode(sample))) == sample, "hex round trip")
    assert(selenite.codecs.base64.decode(assert(selenite.codecs.base64.encode(sample))) == sample, "base64 round trip")
end

local pretty, pretty_err = selenite.codecs.json.encode({ a = 1, b = { 2, 3 } }, { pretty = true })
assert(type(pretty) == "string" and pretty_err == nil, "json pretty encode failed")
assert(pretty:find("\n", 1, true) ~= nil, "pretty encode should contain newlines")
assert(pretty:find('\n  "a"', 1, true) ~= nil, "pretty encode should indent two spaces")
local pretty_back, pretty_back_err = selenite.codecs.json.decode(pretty)
assert(pretty_back ~= nil and pretty_back_err == nil, "pretty round trip failed")
assert(pretty_back.a == 1 and pretty_back.b[1] == 2 and pretty_back.b[2] == 3, "pretty round trip value")

local sorted = selenite.codecs.json.encode({ b = 1, a = 2, c = { z = 1, y = 2 } }, { sort_keys = true })
assert(sorted == '{"a":2,"b":1,"c":{"y":2,"z":1}}', "sorted encoding: " .. tostring(sorted))
assert(selenite.codecs.json.encode({ b = 1, a = 2 }) == '{"a":2,"b":1}', "default encoding remains sorted")
local unordered, unordered_err = selenite.codecs.json.encode({ b = 1, a = 2, d = 4, c = 3 }, { sort_keys = false })
assert(type(unordered) == "string" and unordered_err == nil, "unsorted encoding failed")
local unordered_back = selenite.codecs.json.decode(unordered)
assert(unordered_back.a == 2 and unordered_back.b == 1 and unordered_back.c == 3 and unordered_back.d == 4, "unsorted round trip")

local function nested_json(depth)
    return string.rep("[", depth) .. "0" .. string.rep("]", depth)
end

local shallow, shallow_err = selenite.codecs.json.decode(nested_json(100))
assert(shallow ~= nil and shallow_err == nil, "json under the depth limit should decode")
local deep, deep_err = selenite.codecs.json.decode(nested_json(200))
assert(deep == nil and type(deep_err) == "table", "json over the depth limit should fail")
assert(deep_err.message:find("depth limit", 1, true) ~= nil, "depth limit message: " .. tostring(deep_err.message))
local raised, raised_err = selenite.codecs.json.decode(nested_json(200), { depth_limit = 256 })
assert(raised ~= nil and raised_err == nil, "raised depth limit should decode")
local limited, limited_err = selenite.codecs.json.decode(nested_json(11), { depth_limit = 10 })
assert(limited == nil and limited_err ~= nil, "custom depth limit should reject")
local bad_depth, bad_depth_err = selenite.codecs.json.decode("[1]", { depth_limit = 0 })
assert(bad_depth == nil and bad_depth_err ~= nil, "invalid depth limit should fail")

local big_padding = string.rep(" ", 9 * 1024 * 1024)
local big_value, big_err = selenite.codecs.json.decode(big_padding)
assert(big_value == nil and type(big_err) == "table", "oversized json should be rejected")
assert(big_err.message:find("size limit", 1, true) ~= nil, "json size limit message: " .. tostring(big_err.message))
local small_value, small_err = selenite.codecs.json.decode('{"a":1}', { max_input_bytes = 4 })
assert(small_value == nil and small_err ~= nil, "custom json input cap should reject")
local capped_value, capped_err = selenite.codecs.json.decode('{"a":1}', { max_input_bytes = 64 })
assert(capped_value ~= nil and capped_err == nil and capped_value.a == 1, "custom json input cap should allow")

local csv_text = assert(selenite.codecs.csv.encode({
    { "name", "note" },
    { "Ada", "a,b" },
    { "Bob", "line\nbreak" },
    { "Q", 'say "hi"' },
}))
assert(
    csv_text == 'name,note\r\nAda,"a,b"\r\nBob,"line\nbreak"\r\nQ,"say ""hi"""\r\n',
    "csv encode quoting: " .. tostring(csv_text)
)
local csv_rows = assert(selenite.codecs.csv.decode(csv_text))
assert(#csv_rows == 4, "csv row count: " .. tostring(#csv_rows))
assert(csv_rows[1][1] == "name" and csv_rows[1][2] == "note", "csv header cells")
assert(csv_rows[2][1] == "Ada" and csv_rows[2][2] == "a,b", "csv comma cell")
assert(csv_rows[3][2] == "line\nbreak", "csv embedded newline")
assert(csv_rows[4][2] == 'say "hi"', "csv escaped quote")

local csv_empty = assert(selenite.codecs.csv.decode(""))
assert(type(csv_empty) == "table" and #csv_empty == 0, "empty csv should decode to empty rows")
local csv_lf = assert(selenite.codecs.csv.decode("a,b\n1,2\n"))
assert(#csv_lf == 2 and csv_lf[2][1] == "1" and csv_lf[2][2] == "2", "csv lf decoding")
local csv_bom = assert(selenite.codecs.csv.decode("\239\187\191a,b\r\n1,2\r\n"))
assert(csv_bom[1][1] == "a" and csv_bom[2][2] == "2", "csv bom decoding")

local csv_people = assert(selenite.codecs.csv.decode("name,age\r\nAda,36\r\nBob\r\n", { header = true }))
assert(#csv_people == 2, "csv header row count")
assert(csv_people[1].name == "Ada" and csv_people[1].age == "36", "csv header values")
assert(type(csv_people[1].age) == "string", "csv values must remain strings")
assert(csv_people[2].name == "Bob" and csv_people[2].age == "", "csv missing cell defaults to empty string")

local csv_header_rows = assert(selenite.codecs.csv.encode({ { "Ada", "36" }, { "Bob" } }, { header = { "name", "age" } }))
assert(csv_header_rows == "name,age\r\nAda,36\r\nBob,\r\n", "csv header array encoding: " .. tostring(csv_header_rows))
local csv_header_maps = assert(selenite.codecs.csv.encode({
    { name = "Ada", age = "36" },
    { name = "Bob" },
}, { header = { "name", "age" } }))
assert(csv_header_maps == csv_header_rows, "csv header map encoding: " .. tostring(csv_header_maps))
local csv_round_trip = assert(selenite.codecs.csv.decode(csv_header_maps, { header = true }))
assert(csv_round_trip[1].name == "Ada" and csv_round_trip[2].age == "", "csv header round trip")

local csv_semicolon = assert(selenite.codecs.csv.encode({ { "a;b", "c" } }, { delimiter = ";" }))
assert(csv_semicolon == '"a;b";c\r\n', "csv custom delimiter: " .. tostring(csv_semicolon))
local csv_semicolon_back = assert(selenite.codecs.csv.decode(csv_semicolon, { delimiter = ";" }))
assert(csv_semicolon_back[1][1] == "a;b" and csv_semicolon_back[1][2] == "c", "csv custom delimiter decoding")

local unterminated_csv, unterminated_csv_err = selenite.codecs.csv.decode('"unterminated')
assert(unterminated_csv == nil and type(unterminated_csv_err) == "table", "unterminated csv quote should fail")
local trailing_csv, trailing_csv_err = selenite.codecs.csv.decode('"a"x')
assert(trailing_csv == nil and type(trailing_csv_err) == "table", "csv trailing quote text should fail")
local bare_quote_csv, bare_quote_csv_err = selenite.codecs.csv.decode('a"b')
assert(bare_quote_csv == nil and type(bare_quote_csv_err) == "table", "csv quote in unquoted field should fail")
local duplicate_header, duplicate_header_err = selenite.codecs.csv.decode("a,a\n1,2\n", { header = true })
assert(duplicate_header == nil and type(duplicate_header_err) == "table", "duplicate csv header should fail")
local extra_header, extra_header_err = selenite.codecs.csv.decode("a,b\n1,2,3\n", { header = true })
assert(extra_header == nil and type(extra_header_err) == "table", "csv extra column should fail")
local bad_csv_value, bad_csv_value_err = selenite.codecs.csv.encode({ { 1 } })
assert(bad_csv_value == nil and type(bad_csv_value_err) == "table", "csv non-string value should fail")
local bad_delimiter, bad_delimiter_err = selenite.codecs.csv.encode({ { "a" } }, { delimiter = "::" })
assert(bad_delimiter == nil and type(bad_delimiter_err) == "table", "csv invalid delimiter should fail")
local bad_header, bad_header_err = selenite.codecs.csv.encode({ { "a" } }, { header = { "x", "x" } })
assert(bad_header == nil and type(bad_header_err) == "table", "csv duplicate header option should fail")
local too_many_columns, too_many_columns_err = selenite.codecs.csv.decode(string.rep("a,", 1024) .. "a")
assert(too_many_columns == nil and type(too_many_columns_err) == "table", "csv column limit should reject")
local too_many_rows, too_many_rows_err = selenite.codecs.csv.decode(string.rep("\n", 100001))
assert(too_many_rows == nil and type(too_many_rows_err) == "table", "csv row limit should reject")
local large_csv, large_csv_err = selenite.codecs.csv.decode(string.rep("a", 8 * 1024 * 1024 + 1))
assert(large_csv == nil and type(large_csv_err) == "table", "csv input limit should reject")

local html_text = assert(selenite.codecs.html.escape([[<a href="x" title='y'>&</a>]]))
assert(html_text == "&lt;a href=&quot;x&quot; title=&#39;y&#39;&gt;&amp;&lt;/a&gt;", "html escape: " .. tostring(html_text))
assert(selenite.codecs.html.escape("plain") == "plain", "html escape plain")
assert(selenite.codecs.html.escape("") == "", "html escape empty")
local bad_html, bad_html_err = selenite.codecs.html.escape(123)
assert(bad_html == nil and type(bad_html_err) == "table", "html escape non-string should fail")
local large_html, large_html_err = selenite.codecs.html.escape(string.rep("a", 8 * 1024 * 1024 + 1))
assert(large_html == nil and type(large_html_err) == "table", "html escape input limit should fail")

local form_text = assert(selenite.codecs.form.encode({ name = "Ada Lovelace", note = "a+b&c=d" }))
assert(form_text == "name=Ada+Lovelace&note=a%2Bb%26c%3Dd", "form encode: " .. tostring(form_text))
assert(selenite.codecs.form.encode({}) == "", "form encode empty")
local form_values, form_err = selenite.codecs.form.decode(form_text)
assert(form_values ~= nil and form_err == nil, "form decode failed: " .. tostring(form_err and form_err.message))
assert(form_values.name == "Ada Lovelace" and form_values.note == "a+b&c=d", "form decode values")
local duplicate_form = assert(selenite.codecs.form.decode("a=1&a=2&flag&&=empty&x=%E2%9C%93"))
assert(duplicate_form.a == "2", "form duplicate last value wins")
assert(duplicate_form.flag == "", "form flag value")
assert(duplicate_form[""] == "empty", "form empty key value")
assert(duplicate_form.x == "\226\156\147", "form percent decoding")
local bad_form, bad_form_err = selenite.codecs.form.decode("a=%zz")
assert(bad_form == nil and type(bad_form_err) == "table" and bad_form_err.code == "invalid_form", "form malformed escape")
local bad_form_value, bad_form_value_err = selenite.codecs.form.encode({ a = 1 })
assert(bad_form_value == nil and type(bad_form_value_err) == "table", "form non-string value should fail")
local bad_form_key, bad_form_key_err = selenite.codecs.form.encode({ [1] = "x" })
assert(bad_form_key == nil and type(bad_form_key_err) == "table", "form non-string key should fail")

assert(type(selenite.codecs.toml) == "table", "toml codec missing")
assert(type(selenite.codecs.yaml) == "table", "yaml codec missing")

local toml = selenite.codecs.toml
local yaml = selenite.codecs.yaml

local toml_text = [=[
title = "Selenite"
enabled = true
count = 42
ratio = 1.5
tags = ["network", "lua"]
created = 2026-12-27T20:00:00Z

[owner]
name = "Ada"

[servers.alpha]
ip = "10.0.0.1"

[[items]]
name = "frame"
qty = 2

[[items]]
name = "packet"
qty = 4
]=]

local toml_doc = assert(toml.decode(toml_text))
assert(toml_doc.title == "Selenite" and toml_doc.enabled == true)
assert(toml_doc.count == 42 and toml_doc.ratio == 1.5)
assert(type(toml_doc.tags) == "table" and #toml_doc.tags == 2 and toml_doc.tags[2] == "lua")
assert(type(toml_doc.created) == "string" and toml_doc.created:find("2026-12-27", 1, true) ~= nil)
assert(toml_doc.owner.name == "Ada")
assert(toml_doc.servers.alpha.ip == "10.0.0.1")
assert(#toml_doc.items == 2 and toml_doc.items[1].name == "frame" and toml_doc.items[2].qty == 4)

local toml_source = {
    title = "Selenite: \"network\"\nline",
    enabled = false,
    count = 7,
    ratio = 2.5,
    tags = { "a", "b" },
    empty = {},
    owner = { name = "Ada", active = true },
    items = {
        { name = "frame", qty = 2 },
        { name = "packet", qty = 4 },
    },
}
local encoded_toml = assert(toml.encode(toml_source))
assert(encoded_toml:find("[[items]]", 1, true) ~= nil)
local toml_roundtrip = assert(toml.decode(encoded_toml))
assert(toml_roundtrip.title == toml_source.title)
assert(toml_roundtrip.enabled == false and toml_roundtrip.count == 7 and toml_roundtrip.ratio == 2.5)
assert(#toml_roundtrip.tags == 2 and toml_roundtrip.tags[1] == "a")
assert(type(toml_roundtrip.empty) == "table" and next(toml_roundtrip.empty) == nil)
assert(toml_roundtrip.owner.name == "Ada" and toml_roundtrip.owner.active == true)
assert(#toml_roundtrip.items == 2 and toml_roundtrip.items[2].name == "packet")

local toml_ordered = assert(toml.encode({ b = 2, a = 1 }))
assert(toml_ordered:find("a = 1", 1, true) < toml_ordered:find("b = 2", 1, true))

local toml_empty = assert(toml.decode("# comment only\n"))
assert(type(toml_empty) == "table" and next(toml_empty) == nil)

local toml_bad_array, toml_bad_array_err = toml.encode({ 1, 2 })
assert(toml_bad_array == nil and toml_bad_array_err.code == "invalid_argument")
local toml_bad_root, toml_bad_root_err = toml.encode("value")
assert(toml_bad_root == nil and toml_bad_root_err.code == "invalid_argument")
local toml_bad_value, toml_bad_value_err = toml.encode({ f = function() end })
assert(toml_bad_value == nil and toml_bad_value_err.code == "invalid_argument")
local toml_bad_number, toml_bad_number_err = toml.encode({ value = 0 / 0 })
assert(toml_bad_number == nil and toml_bad_number_err.code == "invalid_argument")
local toml_sparse, toml_sparse_err = toml.encode({ [1] = 1, [3] = 3 })
assert(toml_sparse == nil and toml_sparse_err.code == "invalid_argument")
local toml_mixed, toml_mixed_err = toml.encode({ a = 1, [1] = 2 })
assert(toml_mixed == nil and toml_mixed_err.code == "invalid_argument")
local toml_cycle = {}
toml_cycle.self = toml_cycle
local toml_cycle_value, toml_cycle_err = toml.encode(toml_cycle)
assert(toml_cycle_value == nil and toml_cycle_err.code == "invalid_argument")

local toml_bad_text, toml_bad_text_err = toml.decode("a = ")
assert(toml_bad_text == nil and toml_bad_text_err.code == "toml_error")
assert(toml_bad_text_err.module == "codecs")
local toml_limited, toml_limited_err = toml.decode(encoded_toml, { max_input_bytes = 8 })
assert(toml_limited == nil and toml_limited_err.code == "toml_error")
local function nested_inline_toml(level)
    if level == 1 then
        return "{ a = 1 }"
    end
    return "{ a = " .. nested_inline_toml(level - 1) .. " }"
end
local deeply_nested_toml = "x = " .. nested_inline_toml(12)
local toml_deep, toml_deep_err = toml.decode(deeply_nested_toml, { depth_limit = 4 })
assert(toml_deep == nil and toml_deep_err.code == "toml_error")
local toml_allowed = assert(toml.decode(deeply_nested_toml, { depth_limit = 20 }))
assert(toml_allowed.x.a.a.a.a.a ~= nil)
local toml_bad_depth, toml_bad_depth_err = toml.decode("a = 1", { depth_limit = 0 })
assert(toml_bad_depth == nil and toml_bad_depth_err.code == "invalid_argument")
local toml_bad_options, toml_bad_options_err = toml.decode("a = 1", "options")
assert(toml_bad_options == nil and toml_bad_options_err.code == "invalid_argument")

local yaml_text = [[
name: selenite
enabled: true
count: 3
ratio: 1.5
nothing: null
list:
  - one
  - two
nested:
  key: value
flow: {a: 1, b: [2, 3]}
base: &base
  x: 1
copy: *base
]]
local yaml_doc = assert(yaml.decode(yaml_text))
assert(yaml_doc.name == "selenite" and yaml_doc.enabled == true)
assert(yaml_doc.count == 3 and yaml_doc.ratio == 1.5)
assert(yaml_doc.nothing == nil)
assert(#yaml_doc.list == 2 and yaml_doc.list[1] == "one" and yaml_doc.list[2] == "two")
assert(yaml_doc.nested.key == "value")
assert(yaml_doc.flow.a == 1 and yaml_doc.flow.b[2] == 3)
assert(yaml_doc.base.x == 1 and yaml_doc.copy.x == 1)

local yaml_keys = assert(yaml.decode("1: one\ntrue: yes\n"))
assert(yaml_keys[1] == "one" and yaml_keys[true] == "yes")

local yaml_bad_key, yaml_bad_key_err = yaml.decode("? [1, 2]\n: value\n")
assert(yaml_bad_key == nil and yaml_bad_key_err.code == "yaml_error")
local yaml_null_key, yaml_null_key_err = yaml.decode("null: value\n")
assert(yaml_null_key == nil and yaml_null_key_err.code == "yaml_error")

local yaml_scalar = assert(yaml.decode("hello"))
assert(yaml_scalar == "hello")
local yaml_number = assert(yaml.decode("42"))
assert(yaml_number == 42)
local yaml_sequence = assert(yaml.decode("[1, 2, 3]"))
assert(#yaml_sequence == 3 and yaml_sequence[3] == 3)

local yaml_source = {
    name = "selenite",
    enabled = false,
    count = 12,
    ratio = 0.25,
    items = { "one", "two", "three" },
    nested = { key = "value: with colon", empty = {} },
}
local encoded_yaml = assert(yaml.encode(yaml_source))
local yaml_roundtrip = assert(yaml.decode(encoded_yaml))
assert(yaml_roundtrip.name == "selenite" and yaml_roundtrip.enabled == false)
assert(yaml_roundtrip.count == 12 and yaml_roundtrip.ratio == 0.25)
assert(#yaml_roundtrip.items == 3 and yaml_roundtrip.items[2] == "two")
assert(yaml_roundtrip.nested.key == "value: with colon")
assert(type(yaml_roundtrip.nested.empty) == "table" and next(yaml_roundtrip.nested.empty) == nil)

local yaml_scalar_text = assert(yaml.encode("hello: world"))
assert(yaml.decode(yaml_scalar_text) == "hello: world")
local yaml_null_text = assert(yaml.encode(nil))
local yaml_null_value, yaml_null_err = yaml.decode(yaml_null_text)
assert(yaml_null_value == nil and yaml_null_err == nil)

local yaml_ordered = assert(yaml.encode({ b = 2, a = 1 }))
assert(yaml_ordered:find("a: 1", 1, true) < yaml_ordered:find("b: 2", 1, true))

local yaml_bad_value, yaml_bad_value_err = yaml.encode({ f = function() end })
assert(yaml_bad_value == nil and yaml_bad_value_err.code == "invalid_argument")
local yaml_bad_number, yaml_bad_number_err = yaml.encode({ value = 0 / 0 })
assert(yaml_bad_number == nil and yaml_bad_number_err.code == "invalid_argument")
local yaml_sparse, yaml_sparse_err = yaml.encode({ [1] = 1, [3] = 3 })
assert(yaml_sparse == nil and yaml_sparse_err.code == "invalid_argument")
local yaml_mixed, yaml_mixed_err = yaml.encode({ a = 1, [1] = 2 })
assert(yaml_mixed == nil and yaml_mixed_err.code == "invalid_argument")
local yaml_cycle = {}
yaml_cycle.self = yaml_cycle
local yaml_cycle_value, yaml_cycle_err = yaml.encode(yaml_cycle)
assert(yaml_cycle_value == nil and yaml_cycle_err.code == "invalid_argument")

local yaml_bad_text, yaml_bad_text_err = yaml.decode("a: [1, 2")
assert(yaml_bad_text == nil and yaml_bad_text_err.code == "yaml_error")
assert(yaml_bad_text_err.module == "codecs")
local yaml_limited, yaml_limited_err = yaml.decode(yaml_text, { max_input_bytes = 8 })
assert(yaml_limited == nil and yaml_limited_err.code == "yaml_error")
local deeply_nested_yaml = string.rep("[", 10) .. "1" .. string.rep("]", 10)
local yaml_deep, yaml_deep_err = yaml.decode(deeply_nested_yaml, { depth_limit = 3 })
assert(yaml_deep == nil and yaml_deep_err.code == "yaml_error")
local yaml_allowed = assert(yaml.decode(deeply_nested_yaml, { depth_limit = 20 }))
local cursor = yaml_allowed
for _ = 1, 10 do
    cursor = cursor[1]
end
assert(cursor == 1)
local yaml_bad_depth, yaml_bad_depth_err = yaml.decode("a: 1", { depth_limit = 0 })
assert(yaml_bad_depth == nil and yaml_bad_depth_err.code == "invalid_argument")
local yaml_bad_options, yaml_bad_options_err = yaml.decode("a: 1", "options")
assert(yaml_bad_options == nil and yaml_bad_options_err.code == "invalid_argument")

print("E2E_CODECS_OK")
