local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function band32(a, b)
    local result = 0
    local bit = 1
    for _ = 1, 32 do
        local x = a % 2
        local y = b % 2
        if x == 1 and y == 1 then
            result = result + bit
        end
        a = (a - x) / 2
        b = (b - y) / 2
        bit = bit * 2
    end
    return result
end

local function bor32(a, b)
    local result = 0
    local bit = 1
    for _ = 1, 32 do
        local x = a % 2
        local y = b % 2
        if x == 1 or y == 1 then
            result = result + bit
        end
        a = (a - x) / 2
        b = (b - y) / 2
        bit = bit * 2
    end
    return result
end

local function bxor32(a, b)
    local result = 0
    local bit = 1
    for _ = 1, 32 do
        local x = a % 2
        local y = b % 2
        if x ~= y then
            result = result + bit
        end
        a = (a - x) / 2
        b = (b - y) / 2
        bit = bit * 2
    end
    return result
end

local function bnot32(a)
    return 4294967295 - (a % 4294967296)
end

local function rol32(value, bits)
    value = value % 4294967296
    if bits == 0 then
        return value
    end
    local divisor = 2 ^ (32 - bits)
    local high = math.floor(value / divisor)
    local low = value % divisor
    return low * (2 ^ bits) + high
end

local function sha1(message)
    local bit_length = #message * 8
    local padded = message .. string.char(0x80)
    while #padded % 64 ~= 56 do
        padded = padded .. "\0"
    end
    local length_bytes = {}
    for i = 8, 1, -1 do
        length_bytes[9 - i] = string.char(math.floor(bit_length / (2 ^ ((i - 1) * 8))) % 256)
    end
    padded = padded .. table.concat(length_bytes)
    local h0 = 0x67452301
    local h1 = 0xEFCDAB89
    local h2 = 0x98BADCFE
    local h3 = 0x10325476
    local h4 = 0xC3D2E1F0
    for offset = 1, #padded, 64 do
        local w = {}
        for i = 0, 15 do
            local base = offset + i * 4
            w[i + 1] = string.byte(padded, base) * 16777216
                + string.byte(padded, base + 1) * 65536
                + string.byte(padded, base + 2) * 256
                + string.byte(padded, base + 3)
        end
        for i = 17, 80 do
            w[i] = rol32(bxor32(bxor32(bxor32(w[i - 3], w[i - 8]), w[i - 14]), w[i - 16]), 1)
        end
        local a, b, c, d, e = h0, h1, h2, h3, h4
        for i = 1, 80 do
            local f
            local k
            if i <= 20 then
                f = bor32(band32(b, c), band32(bnot32(b), d))
                k = 0x5A827999
            elseif i <= 40 then
                f = bxor32(bxor32(b, c), d)
                k = 0x6ED9EBA1
            elseif i <= 60 then
                f = bor32(bor32(band32(b, c), band32(b, d)), band32(c, d))
                k = 0x8F1BBCDC
            else
                f = bxor32(bxor32(b, c), d)
                k = 0xCA62C1D6
            end
            local temp = (rol32(a, 5) + f + e + k + w[i]) % 4294967296
            e = d
            d = c
            c = rol32(b, 30)
            b = a
            a = temp
        end
        h0 = (h0 + a) % 4294967296
        h1 = (h1 + b) % 4294967296
        h2 = (h2 + c) % 4294967296
        h3 = (h3 + d) % 4294967296
        h4 = (h4 + e) % 4294967296
    end
    local out = {}
    for _, value in ipairs({ h0, h1, h2, h3, h4 }) do
        out[#out + 1] = string.char(
            math.floor(value / 16777216) % 256,
            math.floor(value / 65536) % 256,
            math.floor(value / 256) % 256,
            value % 256
        )
    end
    return table.concat(out)
end

local function accept_key(key)
    local encoded = selenite.codecs.base64.encode(sha1(key .. "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))
    assert(encoded ~= nil, "base64 encode failed")
    return encoded
end

assert(accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "sha1 self-test failed")

local function parse_client_frame(buffer)
    if #buffer < 2 then
        return nil
    end
    local b1 = string.byte(buffer, 1)
    local b2 = string.byte(buffer, 2)
    local opcode = b1 % 16
    local masked = b2 >= 128
    local length = b2 % 128
    local pos = 3
    if length == 126 then
        if #buffer < 4 then
            return nil
        end
        length = string.byte(buffer, 3) * 256 + string.byte(buffer, 4)
        pos = 5
    elseif length == 127 then
        if #buffer < 10 then
            return nil
        end
        length = 0
        for i = 3, 10 do
            length = length * 256 + string.byte(buffer, i)
        end
        pos = 11
    end
    if masked then
        if #buffer < pos + 3 then
            return nil
        end
        pos = pos + 4
    end
    if #buffer < pos + length - 1 then
        return nil
    end
    return opcode, pos + length - 1
end

local heartbeat_state = { accepted = 0, pings = 0 }
local heartbeat_port = 19117
local heartbeat_listener = assert(selenite.raw.tcp_listen("127.0.0.1", heartbeat_port, {
    on_accept = function(_, socket)
        heartbeat_state.accepted = heartbeat_state.accepted + 1
        local state = { http = "", frames = "", handshake = false }
        socket:on_data(function(conn, chunk)
            if not state.handshake then
                state.http = state.http .. chunk
                local header_end = state.http:find("\r\n\r\n", 1, true)
                if header_end then
                    local head = state.http:sub(1, header_end - 1)
                    local key = assert(head:match("[Ss]ec%-[Ww]eb[Ss]ocket%-[Kk]ey:%s*([^\r\n]+)"))
                    key = key:gsub("%s+$", "")
                    local accept = accept_key(key)
                    conn:send("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        .. "Sec-WebSocket-Accept: " .. accept .. "\r\n\r\n")
                    state.handshake = true
                    state.frames = state.http:sub(header_end + 4)
                    state.http = ""
                end
            else
                state.frames = state.frames .. chunk
            end
            while state.handshake do
                local opcode, consumed = parse_client_frame(state.frames)
                if opcode == nil then
                    break
                end
                if opcode == 9 then
                    heartbeat_state.pings = heartbeat_state.pings + 1
                end
                state.frames = state.frames:sub(consumed + 1)
            end
        end)
    end,
}))
pump_until(function() return false end, 0.1)

local heartbeat_errors = {}
local heartbeat_closed = false
local heartbeat_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(heartbeat_port) .. "/", {
    heartbeat_interval_ms = 30,
    heartbeat_timeout_ms = 60,
    on_error = function(_, err)
        heartbeat_errors[#heartbeat_errors + 1] = err
    end,
    on_close = function()
        heartbeat_closed = true
    end,
}))
assert(pump_until(function()
    return heartbeat_closed or #heartbeat_errors > 0
end, 5.0), "heartbeat timeout timed out")
assert(#heartbeat_errors >= 1 and heartbeat_errors[1].code == "heartbeat_timeout",
    "heartbeat error: " .. tostring(heartbeat_errors[1] and heartbeat_errors[1].code))
assert(heartbeat_state.pings >= 1, "heartbeat ping count: " .. tostring(heartbeat_state.pings))
assert(heartbeat_state.accepted == 1, "heartbeat reconnect count: " .. tostring(heartbeat_state.accepted))
assert(pump_until(function() return heartbeat_closed end, 2.0), "heartbeat timeout did not close")
heartbeat_client:close()
heartbeat_listener:close()
pump_until(function() return false end, 0.1)
print("websocket heartbeat timeout ok: pings=" .. tostring(heartbeat_state.pings))

local heartbeat_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_message = function(self, message, binary)
        self:send(message, { binary = binary })
    end,
}))
local live_errors = {}
local live_closed = false
local live_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(heartbeat_server:port()) .. "/", {
    heartbeat_interval_ms = 20,
    heartbeat_timeout_ms = 80,
    on_error = function(_, err)
        live_errors[#live_errors + 1] = err
    end,
    on_close = function()
        live_closed = true
    end,
}))
pump_until(function() return false end, 0.25)
assert(not live_closed, "heartbeat closed a healthy connection")
assert(#live_errors == 0, "healthy heartbeat error: " .. tostring(live_errors[1] and live_errors[1].code))
assert(live_client:is_open(), "healthy heartbeat connection not open")
live_client:close()
heartbeat_server:close()
print("websocket heartbeat pong ok")

local reconnect_server_opens = 0
local reconnect_server_socket = nil
local reconnect_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_open = function(self)
        reconnect_server_opens = reconnect_server_opens + 1
        reconnect_server_socket = self
    end,
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
}))
local reconnect_open_count = 0
local reconnect_disconnect_count = 0
local reconnect_count = 0
local reconnect_close_count = 0
local reconnect_errors = {}
local reconnect_id = nil
local first_echo = nil
local second_echo = nil
local reconnect_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(reconnect_server:port()) .. "/", {
    reconnect = true,
    reconnect_delay_ms = 30,
    reconnect_jitter_ms = 0,
    max_reconnect_attempts = 5,
    on_open = function(self)
        reconnect_open_count = reconnect_open_count + 1
        reconnect_id = self:id()
        assert(self:send("first"), "initial reconnect send failed")
    end,
    on_disconnect = function()
        reconnect_disconnect_count = reconnect_disconnect_count + 1
    end,
    on_reconnect = function(self)
        reconnect_count = reconnect_count + 1
        assert(self:id() == reconnect_id, "reconnect changed socket id")
        assert(self:send("after-reconnect"), "post-reconnect send failed")
    end,
    on_message = function(_, message, binary)
        if not binary then
            if first_echo == nil then
                first_echo = message
            else
                second_echo = message
            end
        end
    end,
    on_close = function()
        reconnect_close_count = reconnect_close_count + 1
    end,
    on_error = function(_, err)
        reconnect_errors[#reconnect_errors + 1] = err
    end,
}))
assert(pump_until(function() return first_echo ~= nil or #reconnect_errors > 0 end, 5.0), "initial reconnect echo timed out")
assert(#reconnect_errors == 0, "initial reconnect error: " .. tostring(reconnect_errors[1] and reconnect_errors[1].code))
assert(first_echo == "echo:first", "initial reconnect echo mismatch: " .. tostring(first_echo))
assert(reconnect_server_socket ~= nil, "missing reconnect server socket")
reconnect_server_socket:close()
assert(pump_until(function()
    return second_echo ~= nil or #reconnect_errors > 0
end, 5.0), "websocket reconnect timed out")
assert(#reconnect_errors == 0, "reconnect error: " .. tostring(reconnect_errors[1] and reconnect_errors[1].code))
assert(reconnect_open_count == 1, "initial open count: " .. tostring(reconnect_open_count))
assert(reconnect_disconnect_count >= 1, "disconnect count: " .. tostring(reconnect_disconnect_count))
assert(reconnect_count == 1, "reconnect count: " .. tostring(reconnect_count))
assert(reconnect_server_opens >= 2, "server accept count: " .. tostring(reconnect_server_opens))
assert(second_echo == "echo:after-reconnect", "reconnect echo mismatch: " .. tostring(second_echo))
assert(reconnect_close_count == 0, "reconnect fired close")
assert(reconnect_client:is_open(), "reconnected client not open")
reconnect_client:close()
reconnect_server:close()
print("websocket automatic reconnect ok")

local exhausted_errors = {}
local exhausted_closed = 0
local exhausted_disconnected = 0
local exhausted_echo = nil
local exhausted_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
}))
local exhausted_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(exhausted_server:port()) .. "/", {
    reconnect = true,
    reconnect_delay_ms = 20,
    reconnect_jitter_ms = 0,
    max_reconnect_attempts = 1,
    on_open = function(self)
        assert(self:send("before-close"), "exhaustion initial send failed")
    end,
    on_disconnect = function()
        exhausted_disconnected = exhausted_disconnected + 1
    end,
    on_message = function(_, message, binary)
        if not binary then
            exhausted_echo = message
        end
    end,
    on_error = function(_, err)
        exhausted_errors[#exhausted_errors + 1] = err
    end,
    on_close = function()
        exhausted_closed = exhausted_closed + 1
    end,
}))
assert(pump_until(function() return exhausted_echo ~= nil or #exhausted_errors > 0 end, 5.0), "exhaustion echo timed out")
assert(exhausted_echo == "echo:before-close", "exhaustion echo mismatch: " .. tostring(exhausted_echo))
exhausted_server:close()
assert(pump_until(function()
    return exhausted_closed > 0 and #exhausted_errors > 0
end, 5.0), "reconnect exhaustion timed out")
local saw_exhausted = false
for i = 1, #exhausted_errors do
    if exhausted_errors[i].code == "reconnect_exhausted" then
        saw_exhausted = true
    end
end
assert(saw_exhausted, "reconnect_exhausted error missing")
assert(exhausted_disconnected >= 1, "exhaustion disconnect callback missing")
assert(exhausted_closed == 1, "exhaustion close count: " .. tostring(exhausted_closed))
exhausted_client:close()
print("websocket reconnect exhaustion ok")

local default_server_socket = nil
local default_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_open = function(self)
        default_server_socket = self
    end,
}))
local default_closed = 0
local default_reconnects = 0
local default_disconnects = 0
local default_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(default_server:port()) .. "/", {
    on_disconnect = function()
        default_disconnects = default_disconnects + 1
    end,
    on_reconnect = function()
        default_reconnects = default_reconnects + 1
    end,
    on_close = function()
        default_closed = default_closed + 1
    end,
}))
assert(pump_until(function() return default_server_socket ~= nil end, 5.0), "default server open timed out")
default_server_socket:close()
assert(pump_until(function() return default_closed > 0 end, 5.0), "default close callback timed out")
pump_until(function() return false end, 0.15)
assert(default_reconnects == 0, "default reconnect count: " .. tostring(default_reconnects))
assert(default_disconnects == 0, "default disconnect count: " .. tostring(default_disconnects))
assert(default_closed == 1, "default close count: " .. tostring(default_closed))
default_client:close()
default_server:close()

pump_until(function() return false end, 0.1)
print("E2E_WS_RECONNECT_OK")
