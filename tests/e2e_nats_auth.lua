local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

assert(selenite.nats ~= nil, "selenite.nats missing")

local function base32_encode(bytes)
    local alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567"
    local out = {}
    local buffer = 0
    local bits = 0
    for i = 1, #bytes do
        buffer = buffer * 256 + bytes[i]
        bits = bits + 8
        while bits >= 5 do
            bits = bits - 5
            local scale = 2 ^ bits
            local index = math.floor(buffer / scale) % 32
            buffer = buffer % scale
            out[#out + 1] = string.sub(alphabet, index + 1, index + 1)
        end
    end
    if bits > 0 then
        local index = (buffer * (2 ^ (5 - bits))) % 32
        out[#out + 1] = string.sub(alphabet, math.floor(index) + 1, math.floor(index) + 1)
    end
    return table.concat(out)
end

local function bxor(a, b)
    local result = 0
    local place = 1
    while a > 0 or b > 0 do
        local ra = a % 2
        local rb = b % 2
        if ra ~= rb then
            result = result + place
        end
        a = math.floor(a / 2)
        b = math.floor(b / 2)
        place = place * 2
    end
    return result
end

local function crc16(bytes, count)
    local crc = 0
    for i = 1, count do
        crc = bxor(crc, bytes[i] * 256)
        for _ = 1, 8 do
            local high = math.floor(crc / 32768)
            crc = (crc % 32768) * 2
            if high == 1 then
                crc = bxor(crc, 0x1021)
            end
            crc = crc % 65536
        end
    end
    return math.floor(crc)
end

local function make_seed(offset)
    offset = offset or 0
    local raw = { 149, 0 }
    for i = 1, 32 do
        raw[#raw + 1] = (i + offset) % 256
    end
    local crc = crc16(raw, #raw)
    raw[#raw + 1] = crc % 256
    raw[#raw + 1] = math.floor(crc / 256)
    return base32_encode(raw)
end

local function base32_decode(text)
    local alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567"
    local values = {}
    for index = 1, #alphabet do
        values[string.sub(alphabet, index, index)] = index - 1
    end
    local out = {}
    local buffer = 0
    local bits = 0
    for index = 1, #text do
        local value = values[string.sub(text, index, index)]
        assert(value ~= nil, "invalid base32")
        buffer = buffer * 32 + value
        bits = bits + 5
        if bits >= 8 then
            bits = bits - 8
            local scale = 2 ^ bits
            out[#out + 1] = math.floor(buffer / scale)
            buffer = buffer % scale
        end
    end
    return out
end

local function decode_base64url(text)
    local padded = string.gsub(text, "-", "+")
    padded = string.gsub(padded, "_", "/")
    while #padded % 4 ~= 0 do
        padded = padded .. "="
    end
    return assert(selenite.codecs.base64.decode(padded))
end

local SEED = make_seed(0)
local SEED2 = make_seed(7)
local JWT = "eyJhbGciOiJlZDI1NTE5LW5rZXkifQ.eyJzdWIiOiJVVEVTVU5LRVkifQ.c2lnbmF0dXJl"
local CREDS = "-----BEGIN NATS USER JWT-----\n" .. JWT
    .. "\n------END NATS USER JWT------\n\n-----BEGIN USER NKEY SEED-----\n" .. SEED
    .. "\n------END USER NKEY SEED------\n"

local PORT = 19555
local server_errors = {}
local client_errors = {}
local connects = {}
local connections = {}

local function handle_line(conn, state, line)
    if string.sub(line, 1, 8) == "CONNECT " then
        local payload = string.sub(line, 9)
        local ok, decoded = pcall(selenite.codecs.json.decode, payload)
        assert(ok and type(decoded) == "table", "invalid CONNECT json: " .. tostring(payload))
        connects[#connects + 1] = decoded
        conn:send("+OK\r\n")
    elseif line == "PING" then
        conn:send("PONG\r\n")
    end
end

local function on_data(conn, chunk)
    local state = connections[conn]
    if not state then
        return
    end
    state.buffer = state.buffer .. chunk
    while true do
        local crlf = string.find(state.buffer, "\r\n", 1, true)
        if not crlf then
            return
        end
        local line = string.sub(state.buffer, 1, crlf - 1)
        state.buffer = string.sub(state.buffer, crlf + 2)
        handle_line(conn, state, line)
    end
end

local listener = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(_, socket)
        connections[socket] = { buffer = "" }
        socket:on_data(on_data)
        socket:on_close(function(conn)
            connections[conn] = nil
        end)
        socket:on_error(function(_, err)
            server_errors[#server_errors + 1] = err
        end)
        socket:send('INFO {"max_payload":1048576,"headers":true,"nonce":"nonce-auth-test"}\r\n')
    end,
    on_error = function(_, err)
        server_errors[#server_errors + 1] = err
    end,
})
assert(listener ~= nil, "nats auth mock tcp_listen failed")
selenite.util.sleep(0.05)

local function connect_with(options)
    local connected = false
    local errors = {}
    local options_copy = {}
    for key, value in pairs(options) do
        options_copy[key] = value
    end
    options_copy.reconnect = false
    options_copy.on_connect = function()
        connected = true
    end
    options_copy.on_error = function(_, err)
        errors[#errors + 1] = err
    end
    local before = #connects
    local client = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), options_copy)
    assert(client ~= nil, "connect returned nil")
    assert(pump_until(function()
        return connected or #errors > 0
    end, 5.0), "connect timed out")
    assert(#errors == 0, "connect error: " .. tostring(errors[1] and errors[1].code))
    assert(#connects == before + 1, "server did not receive CONNECT")
    local connect = connects[#connects]
    assert(client:close() == true, "client close failed")
    pump_until(function()
        return false
    end, 0.05)
    return connect
end

local invalid_seed, invalid_seed_err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), { seed = "not-a-seed" })
assert(invalid_seed == nil and invalid_seed_err == "invalid_argument", "invalid seed accepted")

local seed_without_key, seed_without_key_err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), { nkey = "UAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" })
assert(seed_without_key == nil and seed_without_key_err == "invalid_argument", "nkey without seed accepted")

local invalid_creds, invalid_creds_err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), { creds = "broken" })
assert(invalid_creds == nil and invalid_creds_err == "invalid_argument", "invalid creds accepted")

local last_seed_char = string.sub(SEED, -1)
local corrupt_seed = string.sub(SEED, 1, -2) .. (last_seed_char == "A" and "B" or "A")
local corrupt_client, corrupt_err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), { seed = corrupt_seed })
assert(corrupt_client == nil and corrupt_err == "invalid_argument", "corrupt seed accepted")

local jwt_only_creds = "-----BEGIN NATS USER JWT-----\n" .. JWT .. "\n------END NATS USER JWT------\n"
local missing_seed_client, missing_seed_err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), { creds = jwt_only_creds })
assert(missing_seed_client == nil and missing_seed_err == "invalid_argument", "creds without seed accepted")

local nkey_connect = connect_with({ seed = SEED, name = "nkey-client" })
assert(type(nkey_connect.nkey) == "string" and string.sub(nkey_connect.nkey, 1, 1) == "U", "missing nkey public key")
assert(type(nkey_connect.sig) == "string" and #nkey_connect.sig == 86, "missing nkey signature")
assert(nkey_connect.auth_token == nil and nkey_connect.user == nil, "nkey auth included password/token")

local public_raw = base32_decode(nkey_connect.nkey)
local public_key = {}
for index = 2, 33 do
    public_key[#public_key + 1] = string.char(public_raw[index])
end
if selenite.sodium and selenite.sodium.sign then
    local signature = decode_base64url(nkey_connect.sig)
    local verified, verify_err = selenite.sodium.sign.verify("nonce-auth-test", signature, table.concat(public_key))
    assert(verified == true, "nkey signature did not verify: " .. tostring(verify_err and verify_err.code))
end

local mismatched_client, mismatched_err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), { seed = SEED2, nkey = nkey_connect.nkey })
assert(mismatched_client == nil and mismatched_err == "invalid_argument", "mismatched nkey accepted")
print("nats nkey auth ok")

local jwt_connect = connect_with({ jwt = JWT, seed = SEED, name = "jwt-client" })
assert(jwt_connect.jwt == JWT, "missing jwt")
assert(type(jwt_connect.sig) == "string" and #jwt_connect.sig == 86, "missing jwt signature")
assert(jwt_connect.nkey == nil, "jwt auth should not send nkey")
print("nats jwt auth ok")

local creds_connect = connect_with({ creds = CREDS, name = "creds-client" })
assert(creds_connect.jwt == JWT, "creds jwt missing")
assert(type(creds_connect.sig) == "string" and #creds_connect.sig == 86, "creds signature missing")
print("nats creds auth ok")

for _, err in ipairs(server_errors) do
    assert(err.code == "socket_error", "unexpected server transport error: " .. tostring(err.code))
end
assert(#client_errors == 0, "client errors")

listener:close()
pump_until(function()
    return false
end, 0.1)

print("E2E_NATS_AUTH_OK")
