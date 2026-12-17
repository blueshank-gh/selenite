assert(selenite.util ~= nil, "selenite.util missing")
assert(type(selenite.util.uuid) == "function", "selenite.util.uuid missing")
assert(type(selenite.util.url) == "table", "selenite.util.url missing")
assert(type(selenite.util.url.parse) == "function", "selenite.util.url.parse missing")
assert(type(selenite.util.url.encode) == "function", "selenite.util.url.encode missing")
assert(type(selenite.util.url.decode) == "function", "selenite.util.url.decode missing")
assert(type(selenite.util.address) == "table", "selenite.util.address missing")
assert(type(selenite.util.address.resolve) == "function", "selenite.util.address.resolve missing")

local seen = {}
for i = 1, 64 do
    local id, err = selenite.util.uuid()
    assert(type(id) == "string", "uuid must be a string")
    assert(err == nil, "uuid returned an error")
    assert(#id == 36, "uuid length: " .. tostring(#id))
    assert(id:match("^%x%x%x%x%x%x%x%x%-%x%x%x%x%-4%x%x%x%-[89ab]%x%x%x%-%x%x%x%x%x%x%x%x%x%x%x%x$") ~= nil, "uuid shape: " .. tostring(id))
    assert(seen[id] == nil, "uuid repeated")
    seen[id] = true
end
print("util uuid ok")

local parsed, parse_err = selenite.util.url.parse("https://user:pass@example.com:8443/a/b?x=1&y=hello%20world&z=3#frag")
assert(parsed ~= nil and parse_err == nil, "url.parse failed: " .. tostring(parse_err and parse_err.message))
assert(parsed.scheme == "https", "url scheme: " .. tostring(parsed.scheme))
assert(parsed.host == "example.com", "url host: " .. tostring(parsed.host))
assert(parsed.port == 8443, "url port: " .. tostring(parsed.port))
assert(parsed.path == "/a/b", "url path: " .. tostring(parsed.path))
assert(parsed.query == "x=1&y=hello%20world&z=3", "url query: " .. tostring(parsed.query))
assert(parsed.fragment == "frag", "url fragment: " .. tostring(parsed.fragment))
assert(parsed.userinfo == "user:pass", "url userinfo: " .. tostring(parsed.userinfo))
assert(parsed.parameters.x == "1", "url parameter x: " .. tostring(parsed.parameters.x))
assert(parsed.parameters.y == "hello world", "url parameter y: " .. tostring(parsed.parameters.y))
assert(parsed.parameters.z == "3", "url parameter z: " .. tostring(parsed.parameters.z))
print("util url.parse ok")

local simple = assert(selenite.util.url.parse("http://example.com"))
assert(simple.port == nil, "url default port must be nil")
assert(simple.path == "/", "url default path: " .. tostring(simple.path))
assert(simple.query == nil and simple.fragment == nil and simple.userinfo == nil, "url optional fields")
assert(type(simple.parameters) == "table" and next(simple.parameters) == nil, "url empty parameters")

local duplicate = assert(selenite.util.url.parse("http://example.com/?a=1&a=2&flag"))
assert(type(duplicate.parameters.a) == "table", "duplicate parameter should be an array")
assert(duplicate.parameters.a[1] == "1" and duplicate.parameters.a[2] == "2", "duplicate parameter values")
assert(duplicate.parameters.flag == "", "flag parameter should be an empty string")

local ipv6 = assert(selenite.util.url.parse("http://[::1]:8080/ipv6"))
assert(ipv6.host == "::1", "ipv6 host: " .. tostring(ipv6.host))
assert(ipv6.port == 8080, "ipv6 port: " .. tostring(ipv6.port))

local bad_url, bad_url_err = selenite.util.url.parse("not a url")
assert(bad_url == nil and type(bad_url_err) == "table", "invalid url should fail")
assert(bad_url_err.code == "invalid_argument", "invalid url code: " .. tostring(bad_url_err.code))
local bad_port, bad_port_err = selenite.util.url.parse("http://example.com:abc/")
assert(bad_port == nil and bad_port_err ~= nil, "invalid port should fail")
local bad_v6, bad_v6_err = selenite.util.url.parse("http://[::1/")
assert(bad_v6 == nil and bad_v6_err ~= nil, "invalid ipv6 should fail")
print("util url.parse errors ok")

assert(selenite.util.url.encode("a b/c?") == "a%20b%2Fc%3F", "url.encode reserved characters")
assert(selenite.util.url.encode("AZaz09-._~") == "AZaz09-._~", "url.encode unreserved characters")
assert(selenite.util.url.encode("x+y") == "x%2By", "url.encode plus")
assert(selenite.util.url.decode("a%20b%2Fc") == "a b/c", "url.decode")
assert(selenite.util.url.decode("a+b") == "a+b", "url.decode plus is literal")
assert(selenite.util.url.decode("") == "", "url.decode empty")
local bad_decode, bad_decode_err = selenite.util.url.decode("%zz")
assert(bad_decode == nil and bad_decode_err ~= nil, "invalid percent escape should fail")
print("util url.encode/decode ok")

local addresses, address_err = selenite.util.address.resolve("localhost")
assert(type(addresses) == "table" and #addresses >= 1 and address_err == nil, "address.resolve localhost failed")
for _, address in ipairs(addresses) do
    assert(type(address) == "string" and #address > 0, "address string")
end
print("util address.resolve any ok: " .. tostring(#addresses))

local v4, v4_err = selenite.util.address.resolve("localhost", { family = "inet" })
assert(type(v4) == "table" and #v4 >= 1 and v4_err == nil, "address.resolve inet failed")
for _, address in ipairs(v4) do
    assert(address:find(":", 1, true) == nil, "inet address should not contain ':': " .. address)
end
print("util address.resolve inet ok")

local v6, v6_err = selenite.util.address.resolve("localhost", { family = "inet6" })
if v6 ~= nil then
    assert(type(v6) == "table" and #v6 >= 1 and v6_err == nil, "address.resolve inet6 failed")
    for _, address in ipairs(v6) do
        assert(address:find(":", 1, true) ~= nil, "inet6 address should contain ':': " .. address)
    end
    print("util address.resolve inet6 ok")
else
    print("util address.resolve inet6 unavailable")
end

local bad_family, bad_family_err = selenite.util.address.resolve("localhost", { family = "bogus" })
assert(bad_family == nil and type(bad_family_err) == "table", "invalid family should fail")
local empty_host, empty_host_err = selenite.util.address.resolve("")
assert(empty_host == nil and empty_host_err ~= nil, "empty host should fail")
print("util address.resolve errors ok")

print("E2E_UTIL_OK")
