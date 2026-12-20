local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function b64(text)
    local value = selenite.codecs.base64.decode(text)
    assert(value ~= nil, "base64 decode failed")
    return value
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
        out[i] = string.char(bxor(string.byte(payload, i), string.byte(mask, (i - 1) % 4 + 1)))
    end
    return table.concat(out)
end

local function build_frame(opcode, payload, fin, masked, rsv1)
    if fin == nil then
        fin = true
    end
    if masked == nil then
        masked = true
    end
    local b1 = (fin and 128 or 0) + (rsv1 and 64 or 0) + opcode
    local length = #payload
    local header
    if length <= 125 then
        header = string.char(b1, (masked and 128 or 0) + length)
    elseif length <= 65535 then
        header = string.char(b1, (masked and 128 or 0) + 126, math.floor(length / 256), length % 256)
    else
        local bytes = { string.char(b1, (masked and 128 or 0) + 127) }
        local remaining = length
        for i = 8, 1, -1 do
            bytes[#bytes + 1] = string.char(math.floor(remaining / (2 ^ ((i - 1) * 8))) % 256)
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
    local rsv1 = math.floor((b1 % 128) / 64) == 1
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
        rsv1 = rsv1,
        opcode = opcode,
        masked = masked,
        payload = payload,
        consumed = pos + length - 1,
    }
end

local function raw_ws_connect(port, path, extra_headers)
    local key = "dGhlIHNhbXBsZSBub25jZQ=="
    local request = "GET " .. path .. " HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
        .. "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        .. "Sec-WebSocket-Key: " .. key .. "\r\nSec-WebSocket-Version: 13\r\n"
        .. (extra_headers or "") .. "\r\n"
    local state = {
        http = "",
        buffer = "",
        closed = false,
        ws_mode = false,
    }
    state.sock = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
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
    }))
    assert(pump_until(function()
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

local function header_value(head, wanted)
    for line in (head .. "\r\n"):gmatch("([^\r\n]*)\r\n") do
        local name, value = line:match("^([^:]+):%s*(.*)$")
        if name ~= nil and name:lower() == wanted:lower() then
            return value
        end
    end
    return nil
end

local function send_frame(state, opcode, payload, fin, masked, rsv1)
    assert(state.sock:send(build_frame(opcode, payload, fin, masked, rsv1)), "raw frame send failed")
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

local function close_code_of(frame)
    assert(frame ~= nil, "missing frame")
    assert(frame.opcode == 8 and #frame.payload >= 2, "expected close frame")
    return string.byte(frame.payload, 1) * 256 + string.byte(frame.payload, 2)
end

local probe = assert(selenite.ws.listen("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = 0,
}))
local probe_raw = raw_ws_connect(probe:port(), "/", "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n")
assert(probe_raw.status == 101, "compression probe status: " .. tostring(probe_raw.status))
local probe_extension = header_value(probe_raw.head, "sec-websocket-extensions")
local compression_available = probe_extension ~= nil and probe_extension:lower():find("permessage%-deflate") ~= nil
probe_raw.sock:close()
probe:close()

if not compression_available then
    local fallback_server = assert(selenite.ws.listen("127.0.0.1", 0, {
        compression = true,
        compression_min_bytes = 0,
        on_message = function(self, message, binary)
            self:send(message, { binary = binary })
        end,
    }))
    local opened_compression = nil
    local echoed = nil
    local error_seen = nil
    local fallback_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(fallback_server:port()) .. "/", {
        compression = true,
        compression_min_bytes = 0,
        on_open = function(self)
            opened_compression = self:compression()
            self:send("uncompressed-fallback")
        end,
        on_message = function(_, message)
            echoed = message
        end,
        on_error = function(_, err)
            error_seen = err
        end,
    }))
    assert(pump_until(function()
        return echoed ~= nil or error_seen ~= nil
    end, 5.0), "compression fallback timed out")
    assert(error_seen == nil, "compression fallback error: " .. tostring(error_seen and error_seen.code))
    assert(opened_compression == "", "compression reported without zlib: " .. tostring(opened_compression))
    assert(echoed == "uncompressed-fallback", "compression fallback echo mismatch: " .. tostring(echoed))
    fallback_client:close()
    fallback_server:close()
    pump_until(function() return false end, 0.1)
    print("websocket compression unavailable fallback ok")
    print("E2E_WS_COMPRESSION_OK")
    return
end

assert(probe_extension:lower():find("server_no_context_takeover", 1, true) ~= nil,
    "server no_context_takeover missing: " .. tostring(probe_extension))
assert(probe_extension:lower():find("client_no_context_takeover", 1, true) ~= nil,
    "client no_context_takeover missing: " .. tostring(probe_extension))
print("websocket compression negotiation ok: " .. probe_extension)

local raw_message = "compressed-from-raw-client-" .. string.rep("abc123", 60)
local raw_compressed = b64("Ss7PLShKLS5OTdFNK8rP1S1KLNdNzslMzSvRTUxKNjQyHiVpTQIA")
local raw_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = 1048576,
    on_message = function(self, message, binary)
        if not binary then
            self:send("ack:" .. message)
        end
    end,
}))
local raw_port = raw_server:port()

local raw = raw_ws_connect(raw_port, "/", "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n")
assert(header_value(raw.head, "sec-websocket-extensions") ~= nil, "server did not accept compression")
send_frame(raw, 1, raw_compressed, true, true, true)
local raw_reply, raw_error = read_frame(raw)
assert(raw_reply ~= nil, "raw compressed reply: " .. tostring(raw_error))
assert(raw_reply.opcode == 1 and not raw_reply.rsv1, "raw reply frame flags: " .. tostring(raw_reply.opcode))
assert(raw_reply.payload == "ack:" .. raw_message, "raw compressed message mismatch: " .. tostring(raw_reply.payload))
print("websocket server compressed message decode ok")

local split = math.floor(#raw_compressed / 2)
send_frame(raw, 1, raw_compressed:sub(1, split), false, true, true)
send_frame(raw, 0, raw_compressed:sub(split + 1), true, true, false)
local fragment_reply, fragment_error = read_frame(raw)
assert(fragment_reply ~= nil, "fragmented compressed reply: " .. tostring(fragment_error))
assert(fragment_reply.opcode == 1 and not fragment_reply.rsv1, "fragmented reply flags")
assert(fragment_reply.payload == "ack:" .. raw_message, "fragmented compressed message mismatch")
raw.sock:close()
print("websocket fragmented compressed message ok")

local plain_raw = raw_ws_connect(raw_port, "/", "")
assert(header_value(plain_raw.head, "sec-websocket-extensions") == nil,
    "server offered compression without client offer: " .. tostring(header_value(plain_raw.head, "sec-websocket-extensions")))
send_frame(plain_raw, 1, "plain-message", true, true, false)
local plain_reply = assert(read_frame(plain_raw))
assert(plain_reply.opcode == 1 and not plain_reply.rsv1 and plain_reply.payload == "ack:plain-message",
    "uncompressed message mismatch: " .. tostring(plain_reply.payload))
plain_raw.sock:close()
print("websocket compression stays off without client offer")

local bad_compressed = raw_ws_connect(raw_port, "/", "Sec-WebSocket-Extensions: permessage-deflate\r\n")
assert(header_value(bad_compressed.head, "sec-websocket-extensions") ~= nil, "bad compressed handshake")
send_frame(bad_compressed, 1, "not-deflate", true, true, true)
local bad_close = assert(read_frame(bad_compressed))
assert(close_code_of(bad_close) == 1002, "invalid compressed payload close code: " .. tostring(close_code_of(bad_close)))
bad_compressed.sock:close()
print("websocket invalid compressed payload rejected")

local bomb_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = 0,
    max_body_bytes = 64,
}))
local bomb = b64("7MEBDQAAAMKgbO9fyh4OKAAAAODdAA==")
assert(#bomb < 64, "bomb payload should fit compressed limit")
local bomb_raw = raw_ws_connect(bomb_server:port(), "/", "Sec-WebSocket-Extensions: permessage-deflate\r\n")
assert(header_value(bomb_raw.head, "sec-websocket-extensions") ~= nil, "bomb handshake")
send_frame(bomb_raw, 1, bomb, true, true, true)
local bomb_close = assert(read_frame(bomb_raw))
assert(close_code_of(bomb_close) == 1009, "compressed bomb close code: " .. tostring(close_code_of(bomb_close)))
bomb_raw.sock:close()
bomb_server:close()
print("websocket compressed message limit ok")

local plain_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    compression = false,
}))
local rsv_raw = raw_ws_connect(plain_server:port(), "/", "Sec-WebSocket-Extensions: permessage-deflate\r\n")
assert(header_value(rsv_raw.head, "sec-websocket-extensions") == nil, "disabled server accepted compression")
send_frame(rsv_raw, 1, "unexpected-rsv1", true, true, true)
local rsv_close = assert(read_frame(rsv_raw))
assert(close_code_of(rsv_close) == 1002, "rsv1 without negotiation close code: " .. tostring(close_code_of(rsv_close)))
rsv_raw.sock:close()
plain_server:close()

local large_payload = string.rep("selenite-compression-", 200)

local http_route_compression = nil
local http_route_errors = {}
local http_compression_server = assert(selenite.http.serve("127.0.0.1", 0, {}))
http_compression_server:ws("/compressed", {
    compression = true,
    compression_min_bytes = 0,
    on_open = function(self)
        http_route_compression = self:compression()
    end,
    on_message = function(self, message, binary)
        if not binary then
            self:send("route:" .. message)
        end
    end,
    on_error = function(_, err)
        http_route_errors[#http_route_errors + 1] = tostring(err.code)
    end,
})
local http_client_compression = nil
local http_route_echo = nil
local http_client_errors = {}
local http_compression_client = assert(selenite.ws.connect(
    "ws://127.0.0.1:" .. tostring(http_compression_server:port()) .. "/compressed",
    {
        compression = true,
        compression_min_bytes = 0,
        on_open = function(self)
            http_client_compression = self:compression()
            assert(self:send(large_payload), "http route compressed send failed")
        end,
        on_message = function(_, message, binary)
            if not binary then
                http_route_echo = message
            end
        end,
        on_error = function(_, err)
            http_client_errors[#http_client_errors + 1] = tostring(err.code)
        end,
    }
))
assert(pump_until(function()
    return http_route_echo ~= nil or #http_route_errors > 0 or #http_client_errors > 0
end, 5.0), "http route compression timed out")
assert(#http_route_errors == 0, "http route server errors: " .. table.concat(http_route_errors, ","))
assert(#http_client_errors == 0, "http route client errors: " .. table.concat(http_client_errors, ","))
assert(http_route_compression == "permessage-deflate", "http route server compression: " .. tostring(http_route_compression))
assert(http_client_compression == "permessage-deflate", "http route client compression: " .. tostring(http_client_compression))
assert(http_route_echo == "route:" .. large_payload, "http route compressed echo mismatch")
http_compression_client:close()
http_compression_server:close()
print("websocket http route compression ok")

local server_compression = nil
local client_compression = nil
local server_errors = {}
local client_errors = {}
local server_received = nil
local client_received = nil
local client_binary = nil
local roundtrip_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = 0,
    on_open = function(self)
        server_compression = self:compression()
        self:send(large_payload)
    end,
    on_message = function(self, message, binary)
        server_received = { message = message, binary = binary }
        if binary then
            self:send_binary(message)
        else
            self:send(message)
        end
    end,
    on_error = function(_, err)
        server_errors[#server_errors + 1] = tostring(err.code)
    end,
}))
local roundtrip_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(roundtrip_server:port()) .. "/", {
    compression = true,
    compression_min_bytes = 0,
    on_open = function(self)
        client_compression = self:compression()
    end,
    on_message = function(self, message, binary)
        if client_received == nil then
            client_received = message
            assert(self:send_binary("\0\1" .. message), "compressed client binary send failed")
        else
            client_binary = message
        end
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = tostring(err.code)
    end,
}))
assert(pump_until(function()
    return client_binary ~= nil or #server_errors > 0 or #client_errors > 0
end, 5.0), "compressed roundtrip timed out")
assert(#server_errors == 0, "compressed server errors: " .. table.concat(server_errors, ","))
assert(#client_errors == 0, "compressed client errors: " .. table.concat(client_errors, ","))
assert(server_compression == "permessage-deflate", "server compression: " .. tostring(server_compression))
assert(client_compression == "permessage-deflate", "client compression: " .. tostring(client_compression))
assert(client_received == large_payload, "compressed server payload mismatch")
assert(server_received ~= nil and server_received.binary, "compressed binary message expected")
assert(server_received.message == "\0\1" .. large_payload, "compressed binary server payload mismatch")
assert(client_binary == "\0\1" .. large_payload, "compressed binary client payload mismatch")
roundtrip_client:close()
roundtrip_server:close()
raw_server:close()
pump_until(function() return false end, 0.1)
print("websocket compressed text and binary roundtrip ok")

print("E2E_WS_COMPRESSION_OK")
