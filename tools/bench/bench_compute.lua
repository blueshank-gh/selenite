local now = selenite.util.now
local floor = math.floor
local format = string.format
local concat = table.concat
local rep = string.rep
local ceil = math.ceil

local CHUNK = "selenite-benchmark-payload-0123456789-ABCDEFGHIJKLMNOPQRSTUVWXYZ-abcdefghijklmnopqrstuvwxyz|"

local function pattern_string(length)
    local repeated = rep(CHUNK, ceil(length / #CHUNK))
    return repeated:sub(1, length)
end

local function run_loop(fn, iterations)
    for i = 1, iterations do
        fn(i)
    end
end

local function format_time(ns)
    if ns >= 1e9 then
        return format("%.2f s/op", ns / 1e9)
    elseif ns >= 1e6 then
        return format("%.2f ms/op", ns / 1e6)
    elseif ns >= 1e3 then
        return format("%.2f us/op", ns / 1e3)
    end
    return format("%.1f ns/op", ns)
end

local function format_rate(bytes_per_second)
    if bytes_per_second >= 1e9 then
        return format("%.2f GB/s", bytes_per_second / 1e9)
    elseif bytes_per_second >= 1e6 then
        return format("%.2f MB/s", bytes_per_second / 1e6)
    elseif bytes_per_second >= 1e3 then
        return format("%.2f KB/s", bytes_per_second / 1e3)
    end
    return format("%.0f B/s", bytes_per_second)
end

local scenario_count = 0

local function benchmark(name, bytes_per_op, fn, check)
    local sample = fn(1)
    if check ~= nil then
        check(sample)
    end
    local iterations = 32
    local elapsed = 0
    while iterations <= 50000000 do
        local started = now()
        run_loop(fn, iterations)
        elapsed = now() - started
        if elapsed >= 0.015 then
            break
        end
        iterations = iterations * 4
    end
    if elapsed <= 0 then
        elapsed = 1e-6
    end
    local target = 0.12
    local chosen = floor(iterations * target / elapsed)
    if chosen < 1 then
        chosen = 1
    elseif chosen > 50000000 then
        chosen = 50000000
    end
    local warmup = math.max(1, floor(chosen * 0.1))
    run_loop(fn, warmup)
    local started = now()
    run_loop(fn, chosen)
    local dt = now() - started
    if dt <= 0 then
        dt = 1e-9
    end
    local ops_per_second = chosen / dt
    local ns_per_op = (dt * 1e9) / chosen
    local rate = "-"
    if bytes_per_op ~= nil and bytes_per_op > 0 then
        rate = format_rate(ops_per_second * bytes_per_op)
    end
    scenario_count = scenario_count + 1
    print(format("%-34s %12d %14.0f %14s %14s", name, chosen, ops_per_second, format_time(ns_per_op), rate))
end

local function skip(name, reason)
    scenario_count = scenario_count + 1
    print(format("%-34s skipped (%s)", name, reason))
end

assert(selenite ~= nil, "selenite global missing")
assert(selenite.buffer ~= nil, "selenite.buffer missing")
assert(selenite.codecs ~= nil, "selenite.codecs missing")
assert(selenite.sodium ~= nil, "selenite.sodium missing")
assert(type(now) == "function", "selenite.util.now missing")

local started_all = now()
print(format("%-34s %12s %14s %14s %14s", "scenario", "ops", "ops/s", "time/op", "bytes/s"))

local payload_4k = pattern_string(4096)
local payload_64k = pattern_string(65536)

local scalar32 = selenite.buffer.new(4)
benchmark("buffer.u32 write+read", nil, function()
    scalar32:seek(0)
    scalar32:write_u32(0xDEADBEEF)
    scalar32:seek(0)
    return scalar32:read_u32()
end, function(value)
    assert(value == 0xDEADBEEF, "u32 round trip mismatch")
end)

local scalar64 = selenite.buffer.new(8)
local scalar64_value = 1234567890123
benchmark("buffer.u64 write+read", nil, function()
    scalar64:seek(0)
    scalar64:write_u64(scalar64_value)
    scalar64:seek(0)
    return scalar64:read_u64()
end, function(value)
    assert(value == scalar64_value, "u64 round trip mismatch")
end)

local function string_round_trip(payload)
    local length = #payload
    local buffer = selenite.buffer.new(length)
    return function()
        buffer:seek(0)
        buffer:write_string(payload)
        buffer:seek(0)
        return buffer:read_string(length)
    end, function(value)
        assert(value == payload, "buffer string round trip mismatch")
    end
end

local fn_4k, check_4k = string_round_trip(payload_4k)
benchmark("buffer.string write+read 4KiB", #payload_4k * 2, fn_4k, check_4k)
local fn_64k, check_64k = string_round_trip(payload_64k)
benchmark("buffer.string write+read 64KiB", #payload_64k * 2, fn_64k, check_64k)

local function bench_buffer_encoding(label, make_buffer, method_name, payload)
    local buffer = make_buffer(payload)
    local expected = buffer[method_name](buffer)
    assert(type(expected) == "string" and #expected > 0, label .. " validation failed")
    benchmark(label, #payload, function()
        return buffer[method_name](buffer)
    end, function(value)
        assert(value == expected, label .. " output mismatch")
    end)
end

local function make_buffer(payload)
    local buffer = selenite.buffer.new(#payload)
    buffer:write_string(payload)
    return buffer
end

for _, spec in ipairs({ { "64B", 64 }, { "4KiB", 4096 }, { "64KiB", 65536 } }) do
    local payload = pattern_string(spec[2])
    bench_buffer_encoding("buffer.hex encode " .. spec[1], make_buffer, "hex", payload)
    bench_buffer_encoding("buffer.base64 encode " .. spec[1], make_buffer, "base64", payload)
end

local codecs = selenite.codecs
assert(type(codecs.hex) == "table", "codecs.hex missing")
assert(type(codecs.hex.encode) == "function" and type(codecs.hex.decode) == "function", "codecs.hex functions missing")
assert(type(codecs.base64) == "table", "codecs.base64 missing")
assert(type(codecs.base64.encode) == "function" and type(codecs.base64.decode) == "function", "codecs.base64 functions missing")

for _, spec in ipairs({ { "64B", 64 }, { "4KiB", 4096 }, { "64KiB", 65536 } }) do
    local payload = pattern_string(spec[2])
    local hex_text = assert(codecs.hex.encode(payload))
    local base64_text = assert(codecs.base64.encode(payload))
    benchmark("codecs.hex encode " .. spec[1], #payload, function()
        return codecs.hex.encode(payload)
    end, function(value)
        assert(value == hex_text, "hex encode mismatch")
    end)
    benchmark("codecs.hex decode " .. spec[1], #payload, function()
        return codecs.hex.decode(hex_text)
    end, function(value)
        assert(value == payload, "hex decode mismatch")
    end)
    benchmark("codecs.base64 encode " .. spec[1], #payload, function()
        return codecs.base64.encode(payload)
    end, function(value)
        assert(value == base64_text, "base64 encode mismatch")
    end)
    benchmark("codecs.base64 decode " .. spec[1], #payload, function()
        return codecs.base64.decode(base64_text)
    end, function(value)
        assert(value == payload, "base64 decode mismatch")
    end)
end

assert(type(codecs.json) == "table", "codecs.json missing")
assert(type(codecs.json.encode) == "function" and type(codecs.json.decode) == "function", "codecs.json functions missing")
assert(type(codecs.xml) == "table" and type(codecs.xml.parse) == "function", "codecs.xml missing")
assert(type(codecs.csv) == "table" and type(codecs.csv.decode) == "function", "codecs.csv missing")
assert(type(codecs.form) == "table" and type(codecs.form.decode) == "function", "codecs.form missing")

local representative = {
    id = 424242,
    name = "selenite-benchmark-representative-object",
    active = true,
    score = 98.75,
    tags = { "alpha", "beta", "gamma", "delta", "epsilon" },
    nested = {
        region = "eu-west-1",
        retries = 3,
        flags = { true, false, true },
        note = pattern_string(256),
    },
    items = {},
}
for i = 1, 10 do
    representative.items[i] = {
        id = i,
        label = "item-" .. i,
        value = i * 1.5,
        enabled = (i % 2 == 0),
    }
end
local object_json = assert(codecs.json.encode(representative))
assert(#object_json >= 900 and #object_json <= 1400, "representative object size drift: " .. #object_json)
benchmark("codecs.json encode object 1KiB", #object_json, function()
    return codecs.json.encode(representative)
end, function(value)
    assert(value == object_json, "json object encode mismatch")
end)
benchmark("codecs.json decode object 1KiB", #object_json, function()
    return codecs.json.decode(object_json)
end, function(value)
    assert(type(value) == "table" and value.name == representative.name and value.nested.note == representative.nested.note, "json object decode mismatch")
    assert(#value.tags == 5 and value.items[10].label == "item-10", "json object decode nested mismatch")
end)

local function make_string_array(target_bytes)
    local item = pattern_string(48)
    local count = math.max(1, floor(target_bytes / (#item + 3)))
    local array = {}
    for i = 1, count do
        array[i] = item
    end
    return array, item, count
end

for _, spec in ipairs({ { "1KiB", 1024 }, { "64KiB", 65536 } }) do
    local array, item, count = make_string_array(spec[2])
    local array_json = assert(codecs.json.encode(array))
    benchmark("codecs.json encode array " .. spec[1], #array_json, function()
        return codecs.json.encode(array)
    end, function(value)
        assert(value == array_json, "json array encode mismatch")
    end)
    benchmark("codecs.json decode array " .. spec[1], #array_json, function()
        return codecs.json.decode(array_json)
    end, function(value)
        assert(type(value) == "table" and #value == count and value[1] == item, "json array decode mismatch")
    end)
end

local xml_parts = { '<catalog version="1" region="eu" owner="bench">' }
for i = 1, 12 do
    xml_parts[#xml_parts + 1] = format('<item id="%d" kind="test-%d" weight="%d" note="value-%d &amp; more">text %d</item>', i, i, i * 7, i, i)
end
xml_parts[#xml_parts + 1] = "</catalog>"
local xml_text = concat(xml_parts)
benchmark("codecs.xml parse element+attr", #xml_text, function()
    return codecs.xml.parse(xml_text)
end, function(doc)
    assert(type(doc) == "table" and doc.name == "catalog", "xml parse root mismatch")
    assert(doc.attributes.region == "eu" and doc.attributes.owner == "bench", "xml parse attributes mismatch")
    assert(#doc.children == 12 and doc.children[1].name == "item", "xml parse children mismatch")
    assert(doc.children[1].attributes.note == "value-1 & more", "xml parse entity mismatch")
    assert(doc.children[12].text == "text 12", "xml parse text mismatch")
end)

local csv_parts = { "id,name,note,city,country,score\r\n" }
for i = 1, 64 do
    csv_parts[#csv_parts + 1] = format('%d,"name-%d","a,b ""q""",City%d,US,%d.5\r\n', i, i, i, (i * 7) % 100)
end
local csv_text = concat(csv_parts)
benchmark("codecs.csv decode 64 rows", #csv_text, function()
    return codecs.csv.decode(csv_text)
end, function(rows)
    assert(type(rows) == "table" and #rows == 65, "csv row count mismatch: " .. tostring(rows and #rows))
    assert(rows[1][1] == "id" and rows[1][2] == "name", "csv header mismatch")
    assert(rows[10][2] == "name-9" and rows[10][3] == 'a,b "q"', "csv cell mismatch")
end)

local form_parts = { "name=Ada+Lovelace", "note=a%2Bb%26c%3Dd" }
for i = 1, 20 do
    form_parts[#form_parts + 1] = format("field%d=value+%d%%2F%d", i, i, i)
end
local form_text = concat(form_parts, "&")
benchmark("codecs.form decode 22 fields", #form_text, function()
    return codecs.form.decode(form_text)
end, function(values)
    assert(type(values) == "table", "form decode type mismatch")
    assert(values.name == "Ada Lovelace" and values.note == "a+b&c=d", "form decode values mismatch")
    assert(values.field1 == "value 1/1" and values.field20 == "value 20/20", "form decode indexed mismatch")
end)

local sodium = selenite.sodium
assert(type(sodium) == "table", "sodium namespace missing")
assert(type(sodium.hash) == "table" and type(sodium.hash.sha256) == "function", "sodium.hash.sha256 missing")
assert(type(sodium.hmac) == "table" and type(sodium.hmac.sha256) == "function", "sodium.hmac.sha256 missing")
assert(type(sodium.secretbox) == "table", "sodium.secretbox missing")
assert(type(sodium.sign) == "table", "sodium.sign missing")
assert(type(sodium.randombytes) == "function", "sodium.randombytes missing")

local payload_1k = pattern_string(1024)

local sha_1k = sodium.hash.sha256(payload_1k)
benchmark("sodium.sha256 1KiB", #payload_1k, function()
    return sodium.hash.sha256(payload_1k)
end, function(value)
    assert(value == sha_1k and #value == 32, "sha256 1KiB mismatch")
end)

local sha_64k = sodium.hash.sha256(payload_64k)
benchmark("sodium.sha256 64KiB", #payload_64k, function()
    return sodium.hash.sha256(payload_64k)
end, function(value)
    assert(value == sha_64k and #value == 32, "sha256 64KiB mismatch")
end)

local hmac_key = pattern_string(32)
local hmac_tag = sodium.hmac.sha256(payload_1k, hmac_key)
benchmark("sodium.hmac-sha256 1KiB", #payload_1k, function()
    return sodium.hmac.sha256(payload_1k, hmac_key)
end, function(value)
    assert(value == hmac_tag and #value == 32, "hmac sha256 mismatch")
end)

local secretbox = sodium.secretbox
assert(type(secretbox.encrypt) == "function" and type(secretbox.decrypt) == "function", "secretbox functions missing")
local secretbox_key = pattern_string(32)
local secretbox_nonce = pattern_string(24)

local function bench_secretbox(label, payload)
    local ciphertext_expected = secretbox.encrypt(payload, secretbox_key, secretbox_nonce)
    assert(type(ciphertext_expected) == "string", "secretbox encrypt failed")
    assert(secretbox.decrypt(ciphertext_expected, secretbox_key, secretbox_nonce) == payload, "secretbox validation failed")
    benchmark(label, #payload * 2, function()
        local ciphertext = secretbox.encrypt(payload, secretbox_key, secretbox_nonce)
        return secretbox.decrypt(ciphertext, secretbox_key, secretbox_nonce)
    end, function(value)
        assert(value == payload, "secretbox round trip mismatch")
    end)
end

bench_secretbox("sodium.secretbox enc+dec 1KiB", payload_1k)
bench_secretbox("sodium.secretbox enc+dec 64KiB", payload_64k)

local sign = sodium.sign
assert(type(sign.keypair) == "function" and type(sign.sign) == "function" and type(sign.verify) == "function", "sign functions missing")
local sign_public, sign_secret = sign.keypair()
assert(type(sign_public) == "string" and type(sign_secret) == "string", "sign keypair failed")
benchmark("sodium.sign+verify 1KiB", #payload_1k * 2, function()
    local signature = sign.sign(payload_1k, sign_secret)
    return sign.verify(payload_1k, signature, sign_public)
end, function(value)
    assert(value == true, "sign verify failed")
end)

benchmark("sodium.randombytes 32B", 32, function()
    return sodium.randombytes(32)
end, function(value)
    assert(type(value) == "string" and #value == 32, "randombytes mismatch")
end)

local aead = sodium.aead
if type(aead) ~= "table" then
    skip("sodium.aead", "module missing")
else
    local function probe_aead(label, namespace, nonce_length, payload)
        if type(namespace) ~= "table" then
            skip(label, "module missing")
            return
        end
        if type(namespace.key) ~= "function" or type(namespace.encrypt) ~= "function" or type(namespace.decrypt) ~= "function" then
            skip(label, "function missing")
            return
        end
        local ok_key, key, key_err = pcall(namespace.key, "bench-context")
        if not ok_key then
            skip(label, "key error: " .. tostring(key))
            return
        end
        if type(key) ~= "string" then
            local fallback_ok, fallback_key = pcall(namespace.key)
            if not fallback_ok or type(fallback_key) ~= "string" then
                skip(label, "key unavailable: " .. tostring(key_err and key_err.code))
                return
            end
            key = fallback_key
        end
        if #key ~= 32 then
            skip(label, "unexpected key length " .. #key)
            return
        end
        local nonce = pattern_string(nonce_length)
        local ok_encrypt, ciphertext, encrypt_err = pcall(namespace.encrypt, payload, key, nonce)
        if not ok_encrypt then
            skip(label, "encrypt error: " .. tostring(ciphertext))
            return
        end
        if ciphertext == nil then
            skip(label, "unsupported: " .. tostring(encrypt_err and encrypt_err.code))
            return
        end
        local plain = namespace.decrypt(ciphertext, key, nonce)
        if plain ~= payload then
            skip(label, "round trip validation failed")
            return
        end
        benchmark(label, #payload * 2, function()
            local encrypted = namespace.encrypt(payload, key, nonce)
            return namespace.decrypt(encrypted, key, nonce)
        end, function(value)
            assert(value == payload, label .. " round trip mismatch")
        end)
    end

    if type(aead.chacha20poly1305) == "table" then
        probe_aead("sodium.aead.chacha enc+dec 1KiB", aead.chacha20poly1305, 12, payload_1k)
        probe_aead("sodium.aead.chacha enc+dec 64KiB", aead.chacha20poly1305, 12, payload_64k)
    else
        skip("sodium.aead.chacha enc+dec 1KiB", "module missing")
        skip("sodium.aead.chacha enc+dec 64KiB", "module missing")
    end
    probe_aead("sodium.aead.xchacha enc+dec 1KiB", aead.xchacha20poly1305, 24, payload_1k)
    probe_aead("sodium.aead.aes256gcm enc+dec 1KiB", aead.aes256gcm, 12, payload_1k)
    probe_aead("sodium.aead.aegis256 enc+dec 1KiB", aead.aegis256, 32, payload_1k)
end

print(format("total %.2fs across %d scenarios", now() - started_all, scenario_count))
io.stdout:flush()
