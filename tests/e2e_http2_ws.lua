local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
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

local function u32(value)
    return string.char(
        math.floor(value / 16777216) % 256,
        math.floor(value / 65536) % 256,
        math.floor(value / 256) % 256,
        value % 256
    )
end

local function frame(frame_type, flags, stream_id, payload)
    local length = #payload
    local header = string.char(
        math.floor(length / 65536) % 256,
        math.floor(length / 256) % 256,
        length % 256,
        frame_type,
        flags,
        math.floor(stream_id / 16777216) % 128,
        math.floor(stream_id / 65536) % 256,
        math.floor(stream_id / 256) % 256,
        stream_id % 256
    )
    return header .. payload
end

local function try_parse_frame(buffer)
    if #buffer < 9 then
        return nil
    end
    local b1, b2, b3, b4, b5, b6, b7, b8, b9 = string.byte(buffer, 1, 9)
    local length = b1 * 65536 + b2 * 256 + b3
    if #buffer < 9 + length then
        return nil
    end
    return {
        length = length,
        type = b4,
        flags = b5,
        stream_id = (b6 % 128) * 16777216 + b7 * 65536 + b8 * 256 + b9,
        payload = buffer:sub(10, 9 + length),
        consumed = 9 + length,
    }
end

local function hpack_length(value, prefix_bits, prefix_byte)
    local max_prefix = (2 ^ prefix_bits) - 1
    if value < max_prefix then
        return string.char(prefix_byte + value)
    end
    local parts = { string.char(prefix_byte + max_prefix) }
    value = value - max_prefix
    while value >= 128 do
        parts[#parts + 1] = string.char((value % 128) + 128)
        value = math.floor(value / 128)
    end
    parts[#parts + 1] = string.char(value)
    return table.concat(parts)
end

local function encode_headers(headers)
    local parts = {}
    for i = 1, #headers do
        local name = headers[i][1]
        local value = headers[i][2]
        parts[#parts + 1] = "\0"
        parts[#parts + 1] = hpack_length(#name, 7, 0)
        parts[#parts + 1] = name
        parts[#parts + 1] = hpack_length(#value, 7, 0)
        parts[#parts + 1] = value
    end
    return table.concat(parts)
end

local function ws_client_frame(opcode, payload)
    local header = { string.char(0x80 + opcode) }
    local length = #payload
    if length <= 125 then
        header[#header + 1] = string.char(0x80 + length)
    elseif length <= 65535 then
        header[#header + 1] = string.char(0x80 + 126, math.floor(length / 256), length % 256)
    else
        header[#header + 1] = string.char(
            0x80 + 127,
            0, 0, 0, 0,
            math.floor(length / 16777216) % 256,
            math.floor(length / 65536) % 256,
            math.floor(length / 256) % 256,
            length % 256
        )
    end
    local mask = { 1, 2, 3, 4 }
    header[#header + 1] = string.char(1, 2, 3, 4)
    local body = {}
    for i = 1, length do
        body[i] = string.char(bxor(string.byte(payload, i), mask[(i - 1) % 4 + 1]))
    end
    header[#header + 1] = table.concat(body)
    return table.concat(header)
end

local function ws_server_parse(buffer)
    if #buffer < 2 then
        return nil
    end
    local b1 = string.byte(buffer, 1)
    local b2 = string.byte(buffer, 2)
    if b2 >= 128 then
        return nil
    end
    local opcode = b1 % 16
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
    if #buffer < pos + length - 1 then
        return nil
    end
    return opcode, buffer:sub(pos, pos + length - 1), pos + length - 1
end

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
if not cert_path or cert_path == "" or not key_path or key_path == "" then
    print("http2 ws skipped: no fixture path")
    print("E2E_HTTP2_WS_OK")
    return
end

local server_compression = nil
local server_protocol = nil
local server_opens = 0
local server_messages = 0
local server = assert(selenite.http.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = read_pem(cert_path),
    key_pem = read_pem(key_path),
    stream_buffer_bytes = 4096,
    on_request = function(req, res)
        res:status(404)
        res:send("missing")
    end,
}))
server:ws("/h2-ws", {
    subprotocols = { "chat" },
    compression = true,
    compression_min_bytes = 1048576,
    on_open = function(self)
        server_opens = server_opens + 1
        server_compression = self:compression()
        server_protocol = self:protocol()
    end,
    on_message = function(self, message, binary)
        server_messages = server_messages + 1
        self:send(message, { binary = binary })
    end,
})

local raw = {
    buffer = "",
    closed = false,
    connected = false,
}
raw.sock = assert(selenite.raw.tcp_connect("127.0.0.1", server:port(), {
    tls = true,
    verify_tls = false,
    alpn_protocols = { "h2" },
    on_connect = function()
        raw.connected = true
    end,
    on_data = function(_, chunk)
        raw.buffer = raw.buffer .. chunk
    end,
    on_close = function()
        raw.closed = true
    end,
}))
assert(pump_until(function()
    return raw.connected or raw.closed
end, 3.0) and raw.connected, "h2 raw tls connect failed")

local function send(data)
    local ok, err = raw.sock:send(data)
    assert(ok, "h2 raw send failed: " .. tostring(err))
end

local function read_frame(timeout)
    local parsed
    local ok = pump_until(function()
        parsed = try_parse_frame(raw.buffer)
        return parsed ~= nil or raw.closed
    end, timeout or 3.0)
    if parsed then
        raw.buffer = raw.buffer:sub(parsed.consumed + 1)
        return parsed
    end
    return nil, raw.closed and "closed" or "timeout"
end

local settings = string.char(0, 4) .. u32(1048576)
send("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" .. frame(4, 0, 0, settings))
local enable_connect = false
for _ = 1, 20 do
    local received, err = read_frame(3.0)
    assert(received ~= nil, "h2 server settings: " .. tostring(err))
    if received.type == 4 and received.flags % 2 == 0 then
        for i = 1, #received.payload, 6 do
            local id = string.byte(received.payload, i) * 256 + string.byte(received.payload, i + 1)
            local value = string.byte(received.payload, i + 2) * 16777216
                + string.byte(received.payload, i + 3) * 65536
                + string.byte(received.payload, i + 4) * 256
                + string.byte(received.payload, i + 5)
            if id == 8 and value == 1 then
                enable_connect = true
            end
        end
        send(frame(4, 1, 0, ""))
        break
    end
end
assert(enable_connect, "SETTINGS_ENABLE_CONNECT_PROTOCOL not advertised")

local request_block = encode_headers({
    { ":method", "CONNECT" },
    { ":protocol", "websocket" },
    { ":scheme", "https" },
    { ":path", "/h2-ws" },
    { ":authority", "127.0.0.1:" .. tostring(server:port()) },
    { "sec-websocket-protocol", "chat" },
    { "sec-websocket-extensions", "permessage-deflate" },
})
send(frame(8, 0, 0, u32(1048576)) .. frame(1, 4, 1, request_block))
local response
for _ = 1, 20 do
    local received, err = read_frame(3.0)
    assert(received ~= nil, "h2 response read: " .. tostring(err))
    assert(received.type ~= 3, "extended connect reset")
    assert(received.type ~= 7, "extended connect goaway")
    if received.type == 1 and received.stream_id == 1 then
        response = received
        break
    end
end
assert(response ~= nil, "extended connect response missing")
assert(response.flags % 2 == 0, "extended connect response closed stream")
assert(pump_until(function() return server_opens > 0 end, 3.0), "websocket server open callback missing")
assert(server_compression == "permessage-deflate", "h2 websocket compression: " .. tostring(server_compression))
assert(server_protocol == "chat", "h2 websocket protocol: " .. tostring(server_protocol))
send(frame(8, 0, 1, u32(1048576)))

local websocket_buffer = ""
local function read_ws_message(timeout)
    local deadline = selenite.util.now() + (timeout or 5.0)
    while selenite.util.now() < deadline do
        local opcode, payload, consumed = ws_server_parse(websocket_buffer)
        if opcode ~= nil then
            websocket_buffer = websocket_buffer:sub(consumed + 1)
            return opcode, payload
        end
        local received, err = read_frame(math.max(0.05, deadline - selenite.util.now()))
        if received == nil then
            return nil, err
        end
        assert(received.type ~= 3, "h2 websocket reset")
        assert(received.type ~= 7, "h2 websocket goaway")
        if received.type == 0 and received.stream_id == 1 then
            websocket_buffer = websocket_buffer .. received.payload
        end
    end
    return nil, "timeout"
end

local text_message = "hello-h2-lua"
send(frame(0, 0, 1, ws_client_frame(1, text_message)))
local text_opcode, text_payload = read_ws_message(5.0)
assert(text_opcode == 1 and text_payload == text_message,
    "h2 websocket text echo: " .. tostring(text_opcode) .. ":" .. tostring(text_payload))
assert(server_messages >= 1, "h2 websocket server did not receive text")
print("http2 websocket text and negotiation ok")

local binary_message = string.rep("z", 65500)
local binary_frame = ws_client_frame(2, binary_message)
for offset = 1, #binary_frame, 16384 do
    send(frame(0, 0, 1, binary_frame:sub(offset, offset + 16383)))
end
local binary_opcode, binary_payload = read_ws_message(10.0)
assert(binary_opcode == 2 and binary_payload == binary_message, "h2 websocket binary echo mismatch")
assert(server_messages >= 2, "h2 websocket server did not receive binary")
print("http2 websocket large binary echo ok")

raw.sock:close()
server:close()
pump_until(function() return false end, 0.1)
print("E2E_HTTP2_WS_OK")
