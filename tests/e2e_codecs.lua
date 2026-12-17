assert(selenite.codecs ~= nil, "selenite.codecs missing")
assert(selenite.codecs.json ~= nil, "selenite.codecs.json missing")
assert(selenite.codecs.xml ~= nil, "selenite.codecs.xml missing")
assert(type(selenite.codecs.json.encode) == "function", "json.encode missing")
assert(type(selenite.codecs.json.decode) == "function", "json.decode missing")
assert(type(selenite.codecs.xml.parse) == "function", "xml.parse missing")
assert(type(selenite.codecs.xml.encode) == "function", "xml.encode missing")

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

print("E2E_CODECS_OK")
