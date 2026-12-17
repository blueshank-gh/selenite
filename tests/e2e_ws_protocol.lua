local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function bxor(a, b)
    local result = 0
    local power = 1
    for _ = 1, 8 do
        local x = a % 2
        local y = b % 2
        if x ~= y then
            result = result + power
        end
        a = (a - x) / 2
        b = (b - y) / 2
        power = power * 2
    end
    return result
end

local function xor_mask(payload, mask)
    local out = {}
    for i = 1, #payload do
        local byte = string.byte(payload, i)
        local key = string.byte(mask, (i - 1) % 4 + 1)
        out[i] = string.char(bxor(byte, key))
    end
    return table.concat(out)
end

local function build_frame(opcode, payload, fin, masked)
    if fin == nil then
        fin = true
    end
    if masked == nil then
        masked = true
    end
    local b1 = (fin and 128 or 0) + opcode
    local length = #payload
    local header
    if length <= 125 then
        header = string.char(b1, (masked and 128 or 0) + length)
    elseif length <= 65535 then
        header = string.char(b1, (masked and 128 or 0) + 126, math.floor(length / 256), length % 256)
    else
        local bytes = {}
        bytes[1] = string.char(b1, (masked and 128 or 0) + 127)
        local remaining = length
        for i = 8, 1, -1 do
            local divisor = 2 ^ ((i - 1) * 8)
            bytes[#bytes + 1] = string.char(math.floor(remaining / divisor) % 256)
        end
        header = table.concat(bytes)
    end
    if masked then
        local mask = string.char(1, 2, 3, 4)
        return header .. mask .. xor_mask(payload, mask)
    end
    return header .. payload
end

local function try_parse_frame(buffer)
    if #buffer < 2 then
        return nil
    end
    local b1 = string.byte(buffer, 1)
    local b2 = string.byte(buffer, 2)
    local fin = b1 >= 128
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
    local mask
    if masked then
        if #buffer < pos + 3 then
            return nil
        end
        mask = buffer:sub(pos, pos + 3)
        pos = pos + 4
    end
    if #buffer < pos + length - 1 then
        return nil
    end
    local payload = buffer:sub(pos, pos + length - 1)
    if masked then
        payload = xor_mask(payload, mask)
    end
    return {
        fin = fin,
        opcode = opcode,
        masked = masked,
        payload = payload,
        consumed = pos + length - 1,
    }
end

local function raw_connect(port, request)
    local state = {
        http = "",
        buffer = "",
        closed = false,
        ws_mode = false,
        sent = false,
        sock = nil,
    }
    state.sock = selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            state.sent = true
            self:send(request)
        end,
        on_data = function(_, chunk)
            if state.ws_mode then
                state.buffer = state.buffer .. chunk
            else
                state.http = state.http .. chunk
            end
        end,
        on_close = function()
            state.closed = true
        end,
    })
    return state
end

local function raw_ws_connect(port, path, headers)
    local key = "dGhlIHNhbXBsZSBub25jZQ=="
    local request = "GET " .. path .. " HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
        .. "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        .. "Sec-WebSocket-Key: " .. key .. "\r\nSec-WebSocket-Version: 13\r\n"
        .. (headers or "") .. "\r\n"
    local state = raw_connect(port, request)
    assert(state.sock ~= nil, "raw connect returned nil")
    assert(pump_until(function()
        if not state.sent then
            return false
        end
        return state.http:find("\r\n\r\n", 1, true) ~= nil or state.closed
    end, 3.0), "raw websocket handshake timed out")
    local _, header_end = state.http:find("\r\n\r\n", 1, true)
    assert(header_end ~= nil, "raw websocket handshake closed: " .. tostring(state.http))
    state.head = state.http:sub(1, header_end - 4)
    state.status = tonumber(state.head:match("^HTTP/1%.1 (%d+)"))
    state.buffer = state.http:sub(header_end + 1)
    state.http = ""
    state.ws_mode = true
    return state
end

local function send_frame(state, opcode, payload, fin, masked)
    assert(state.sock:send(build_frame(opcode, payload, fin, masked)), "frame send failed")
end

local function read_frame(state, timeout)
    local frame
    local ok = pump_until(function()
        frame = try_parse_frame(state.buffer)
        return frame ~= nil or state.closed
    end, timeout or 3.0)
    if frame then
        state.buffer = state.buffer:sub(frame.consumed + 1)
        return frame
    end
    return nil, state.closed and "closed" or "timeout"
end

local function http_raw(port, request, predicate, timeout)
    local state = raw_connect(port, request)
    assert(state.sock ~= nil, "raw connect returned nil")
    local ok = pump_until(function()
        return state.sent and predicate(state.http, state.closed)
    end, timeout or 3.0)
    state.sock:close()
    return state.http, ok, state.closed
end

local server = assert(selenite.http.serve({
    port = 0,
    on_request = function(_, res)
        res:status(404)
        res:send("missing")
    end,
}))
local port = server:port()

server:ws("/rfc", {})
local close_seen = 0
local message_count = 0
server:ws("/plain", {
    on_message = function(self, message, binary)
        message_count = message_count + 1
        if binary then
            self:send_binary(message)
        else
            self:send("echo:" .. message)
        end
    end,
    on_close = function()
        close_seen = close_seen + 1
    end,
})

local rfc = raw_ws_connect(port, "/rfc")
assert(rfc.status == 101, "rfc status: " .. tostring(rfc.status) .. " head: " .. tostring(rfc.head))
assert(rfc.head:find("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", 1, true) ~= nil, "rfc accept mismatch: " .. tostring(rfc.head))
rfc.sock:close()
print("websocket rfc handshake vector ok")

local ws = raw_ws_connect(port, "/plain")
assert(ws.status == 101, "plain status: " .. tostring(ws.status))
send_frame(ws, 1, "hi", true, true)
local frame = assert(read_frame(ws))
assert(frame.opcode == 1 and frame.payload == "echo:hi", "text echo: " .. tostring(frame.opcode) .. " " .. tostring(frame.payload))
assert(frame.masked == false, "server frame was masked")
send_frame(ws, 2, "\0\1\255", true, true)
local binary_frame = assert(read_frame(ws))
assert(binary_frame.opcode == 2 and binary_frame.payload == "\0\1\255", "binary echo mismatch")
send_frame(ws, 1, "he", false, true)
send_frame(ws, 0, "llo", true, true)
local fragmented = assert(read_frame(ws))
assert(fragmented.opcode == 1 and fragmented.payload == "echo:hello", "fragmented echo: " .. tostring(fragmented.payload))
send_frame(ws, 9, "pp", true, true)
local pong = assert(read_frame(ws))
assert(pong.opcode == 10 and pong.payload == "pp", "pong mismatch")
send_frame(ws, 8, string.char(3, 232) .. "bye", true, true)
local close_frame = assert(read_frame(ws))
assert(close_frame.opcode == 8, "close echo opcode: " .. tostring(close_frame.opcode))
assert(#close_frame.payload >= 2, "close payload too short")
local close_code = string.byte(close_frame.payload, 1) * 256 + string.byte(close_frame.payload, 2)
assert(close_code == 1000, "close echo code: " .. tostring(close_code))
assert(pump_until(function() return ws.closed end, 3.0), "close handshake did not close socket")
assert(close_seen == 1, "close callback count: " .. tostring(close_seen))
ws.sock:close()
print("websocket frames, ping, pong, and close ok")

local unmasked = raw_ws_connect(port, "/plain")
send_frame(unmasked, 1, "x", true, false)
local masked_close = assert(read_frame(unmasked))
assert(masked_close.opcode == 8, "unmasked close opcode: " .. tostring(masked_close.opcode))
local masked_code = string.byte(masked_close.payload, 1) * 256 + string.byte(masked_close.payload, 2)
assert(masked_code == 1002, "unmasked close code: " .. tostring(masked_code))
assert(pump_until(function() return unmasked.closed end, 3.0), "unmasked frame not closed")
unmasked.sock:close()
print("websocket masking rejection ok")

local bad_utf8 = raw_ws_connect(port, "/plain")
send_frame(bad_utf8, 1, "\255", true, true)
local utf8_close = assert(read_frame(bad_utf8))
local utf8_code = string.byte(utf8_close.payload, 1) * 256 + string.byte(utf8_close.payload, 2)
assert(utf8_close.opcode == 8 and utf8_code == 1007, "utf8 close code: " .. tostring(utf8_code))
bad_utf8.sock:close()
print("websocket utf-8 validation ok")

local bad_close = raw_ws_connect(port, "/plain")
send_frame(bad_close, 8, string.char(3, 237), true, true)
local bad_close_frame = assert(read_frame(bad_close))
local bad_close_code = string.byte(bad_close_frame.payload, 1) * 256 + string.byte(bad_close_frame.payload, 2)
assert(bad_close_frame.opcode == 8 and bad_close_code == 1002, "invalid close code response: " .. tostring(bad_close_code))
bad_close.sock:close()
print("websocket close code validation ok")

local bad_version_request = "GET /plain HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
    .. "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    .. "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 12\r\n\r\n"
local bad_version_data, bad_version_ok = http_raw(port, bad_version_request, function(text, closed)
    return text:find("\r\n\r\n", 1, true) ~= nil or closed
end)
assert(bad_version_ok, "bad version timed out")
assert(tonumber(bad_version_data:match("^HTTP/1%.1 (%d+)")) == 426, "bad version status: " .. tostring(bad_version_data))

local bad_key_request = "GET /plain HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
    .. "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    .. "Sec-WebSocket-Key: short\r\nSec-WebSocket-Version: 13\r\n\r\n"
local bad_key_data, bad_key_ok = http_raw(port, bad_key_request, function(text, closed)
    return text:find("\r\n\r\n", 1, true) ~= nil or closed
end)
assert(bad_key_ok, "bad key timed out")
assert(tonumber(bad_key_data:match("^HTTP/1%.1 (%d+)")) == 400, "bad key status: " .. tostring(bad_key_data))

local duplicate_key_request = "GET /plain HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
    .. "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    .. "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    .. "Sec-WebSocket-Version: 13\r\n\r\n"
local duplicate_key_data, duplicate_key_ok = http_raw(port, duplicate_key_request, function(text, closed)
    return text:find("\r\n\r\n", 1, true) ~= nil or closed
end)
assert(duplicate_key_ok, "duplicate key timed out")
assert(tonumber(duplicate_key_data:match("^HTTP/1%.1 (%d+)")) == 400, "duplicate key status: " .. tostring(duplicate_key_data))

local bad_upgrade_request = "GET /plain HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
    .. "\r\nUpgrade: h2c\r\nConnection: Upgrade\r\n"
    .. "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
local bad_upgrade_data, bad_upgrade_ok = http_raw(port, bad_upgrade_request, function(text, closed)
    return text:find("\r\n\r\n", 1, true) ~= nil or closed
end)
assert(bad_upgrade_ok, "bad upgrade timed out")
assert(tonumber(bad_upgrade_data:match("^HTTP/1%.1 (%d+)")) == 400, "bad upgrade status: " .. tostring(bad_upgrade_data))
print("websocket handshake validation ok")

local protocol_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    subprotocols = { "chat", "superchat" },
    on_message = function(self, message)
        self:send("echo:" .. message)
    end,
}))
local protocol_ws = raw_ws_connect(protocol_server:port(), "/", "Sec-WebSocket-Protocol: superchat, chat\r\n")
assert(protocol_ws.status == 101, "protocol status: " .. tostring(protocol_ws.status))
local selected = protocol_ws.head:match("[Ss]ec%-[Ww]eb[Ss]ocket%-[Pp]rotocol:%s*([^\r\n]+)")
assert(selected == "chat" or selected == "superchat", "selected protocol: " .. tostring(selected))
protocol_ws.sock:close()

local no_protocol = raw_ws_connect(protocol_server:port(), "/", "Sec-WebSocket-Protocol: unknown\r\n")
assert(no_protocol.status == 101, "no protocol status: " .. tostring(no_protocol.status))
assert(no_protocol.head:lower():find("sec%-websocket%-protocol") == nil, "unexpected protocol selected: " .. tostring(no_protocol.head))
no_protocol.sock:close()
protocol_server:close()
print("websocket subprotocol negotiation ok")

local max_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    max_body_bytes = 8,
    on_message = function(self, message)
        self:send(message)
    end,
}))
local max_ws = raw_ws_connect(max_server:port(), "/")
assert(max_ws.status == 101, "max status: " .. tostring(max_ws.status))
send_frame(max_ws, 1, "123456789", true, true)
local max_close = assert(read_frame(max_ws))
local max_code = string.byte(max_close.payload, 1) * 256 + string.byte(max_close.payload, 2)
assert(max_close.opcode == 8 and max_code == 1009, "max message close code: " .. tostring(max_code))
max_ws.sock:close()
max_server:close()
print("websocket max message ok")

local queue_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_message = function(self, message)
        self:send(message)
    end,
}))
local queue_full_count = 0
local queue_sent_count = 0
local queue_opened = false
local queue_client = selenite.ws.connect("ws://127.0.0.1:" .. tostring(queue_server:port()) .. "/", {
    send_queue_capacity = 1,
    on_open = function(self)
        queue_opened = true
        local payload = string.rep("x", 64)
        for _ = 1, 256 do
            local ok, err = self:send(payload)
            if ok then
                queue_sent_count = queue_sent_count + 1
            elseif err == "queue_full" then
                queue_full_count = queue_full_count + 1
            else
                error("unexpected websocket send error: " .. tostring(err))
            end
        end
        self:close()
    end,
})
assert(queue_client ~= nil, "queue client returned nil")
assert(pump_until(function() return queue_opened end, 5.0), "queue client did not open")
assert(queue_sent_count > 0, "queue capacity rejected the first send")
assert(queue_full_count > 0, "queue capacity never reported queue_full")
queue_client:close()
queue_server:close()
print("websocket send queue limit ok")

local after_close = { opened = false, closed = false, callbacks = 0 }
local callback_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_open = function(self)
        self:send("server-first")
    end,
    on_message = function(self, message)
        self:send(message)
    end,
}))
local callback_client = selenite.ws.connect("ws://127.0.0.1:" .. tostring(callback_server:port()) .. "/", {
    on_open = function(self)
        after_close.opened = true
        self:close()
        after_close.closed = true
    end,
    on_message = function()
        if after_close.closed then
            after_close.callbacks = after_close.callbacks + 1
        end
    end,
    on_close = function()
        if after_close.closed then
            after_close.callbacks = after_close.callbacks + 1
        end
    end,
    on_error = function()
        if after_close.closed then
            after_close.callbacks = after_close.callbacks + 1
        end
    end,
})
assert(callback_client ~= nil, "callback client returned nil")
assert(pump_until(function() return after_close.opened end, 5.0), "callback client did not open")
pump_until(function() return false end, 0.2)
assert(after_close.callbacks == 0, "callbacks after close: " .. tostring(after_close.callbacks))
callback_client:close()
callback_server:close()
print("websocket no callbacks after close ok")

local shutdown_server = assert(selenite.ws.listen("127.0.0.1", 0, {}))
local shutdown_ws = raw_ws_connect(shutdown_server:port(), "/")
assert(shutdown_ws.status == 101, "shutdown ws status: " .. tostring(shutdown_ws.status))
assert(shutdown_server:close() == true, "shutdown server close returned false")
assert(pump_until(function() return shutdown_ws.closed end, 3.0), "server close did not close active websocket")
shutdown_ws.sock:close()
print("websocket server close closes active sockets ok")

server:close()
pump_until(function() return false end, 0.05)
print("E2E_WS_PROTOCOL_OK")
