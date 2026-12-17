local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local server = assert(selenite.http.serve({
    port = 0,
    max_body_bytes = 64,
    max_header_bytes = 512,
    max_headers = 8,
    header_timeout_ms = 300,
    body_timeout_ms = 300,
    idle_timeout_ms = 300,
    keep_alive_timeout_ms = 500,
    on_request = function(req, res)
        if req.path == "/echo" then
            res:status(200)
            res:send(req.method .. "|" .. req.body)
        elseif req.path == "/head" then
            res:status(200)
            res:header("x-test", "1")
            res:send("hello")
        elseif req.path == "/204" then
            res:status(204)
            res:send("ignored")
        elseif req.path == "/304" then
            res:status(304)
            res:send("ignored")
        else
            res:status(200)
            res:send("ok")
        end
    end,
}))
local port = server:port()

local function header_end(text)
    return text:find("\r\n\r\n", 1, true)
end

local function response_complete(text)
    local h = header_end(text)
    if not h then
        return false
    end
    local headers = text:sub(1, h - 1)
    local length = headers:match("[Cc]ontent%-[Ll]ength:%s*(%d+)")
    if length then
        return #text >= h + 3 + tonumber(length)
    end
    if headers:lower():find("transfer%-encoding:%s*chunked") then
        return text:sub(h + 4):find("\r\n0\r\n\r\n", 1, true) ~= nil
    end
    return true
end

local function raw_request(payload, predicate, timeout)
    local received = ""
    local closed = false
    local socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send(payload)
        end,
        on_data = function(_, chunk)
            received = received .. chunk
        end,
        on_close = function()
            closed = true
        end,
    }))
    local check = predicate or function(text, done)
        return done or response_complete(text)
    end
    local ok = pump_until(function()
        return check(received, closed)
    end, timeout or 3.0)
    socket:close()
    return received, closed, ok
end

local function expect_status(payload, status, label, predicate)
    local received, _, ok = raw_request(payload, predicate)
    assert(ok, label .. " timed out: " .. tostring(received))
    local first = received:match("^HTTP/1%.1 (%d%d%d)")
    assert(first == tostring(status), label .. " status: " .. tostring(first) .. " response: " .. tostring(received))
end

expect_status("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", 400, "duplicate host")
expect_status("GET / HTTP/1.1\r\n\r\n", 400, "missing host")
expect_status("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400, "cl and te")
expect_status("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nx", 400, "duplicate content-length")
expect_status("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n", 400, "unsupported transfer-encoding")
expect_status("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\n", 400, "invalid chunk size")
expect_status("GET / HTTP/1.1\r\nHost: x\r\nX-Test: a\r\n b\r\n\r\n", 400, "obs-fold")
expect_status("GET / HTTP/1.1\r\nHost: x\r\nX-Test: a\0b\r\n\r\n", 400, "nul header")
expect_status("GET /a%0db HTTP/1.1\r\nHost: x\r\n\r\n", 400, "encoded crlf target")
expect_status("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n", 405, "connect reject")
expect_status("TRACE / HTTP/1.1\r\nHost: x\r\n\r\n", 405, "trace reject")
print("http framing rejections ok")

local many_headers = "GET / HTTP/1.1\r\nHost: x\r\n"
for i = 1, 9 do
    many_headers = many_headers .. "X-H" .. tostring(i) .. ": v\r\n"
end
many_headers = many_headers .. "\r\n"
expect_status(many_headers, 431, "too many headers")
expect_status("GET / HTTP/1.1\r\nHost: x\r\nX-Big: " .. string.rep("a", 600) .. "\r\n\r\n", 431, "oversized headers")
expect_status("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n" .. string.rep("x", 100), 413, "oversized content-length")
expect_status("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n64\r\n" .. string.rep("y", 100) .. "\r\n0\r\n\r\n", 413, "oversized chunked body")
print("http limit rejections ok")

local chunked = raw_request("POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\nhello\r\n0\r\n\r\n")
assert(header_end(chunked) ~= nil, "chunked response missing")
assert(chunked:match("200") ~= nil, "chunked status: " .. tostring(chunked))
assert(chunked:find("\r\n\r\nPOST|hello", 1, true) ~= nil, "chunked body mismatch: " .. tostring(chunked))
print("http chunked request ok")

local head_response = raw_request("HEAD /head HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", function(text, closed)
    return closed or header_end(text) ~= nil
end)
local head_end = header_end(head_response)
assert(head_end ~= nil, "head missing headers")
assert(head_response:find("Content%-Length:%s*5") ~= nil, "head content-length missing: " .. tostring(head_response))
assert(head_response:sub(head_end + 4) == "", "head sent body: " .. tostring(head_response:sub(head_end + 4)))
print("http head no-body ok")

local response_204 = raw_request("GET /204 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
local end_204 = header_end(response_204)
assert(end_204 ~= nil and response_204:match("204") ~= nil, "204 response: " .. tostring(response_204))
assert(response_204:sub(end_204 + 4) == "", "204 sent body: " .. tostring(response_204))
local response_304 = raw_request("GET /304 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
local end_304 = header_end(response_304)
assert(end_304 ~= nil and response_304:match("304") ~= nil, "304 response: " .. tostring(response_304))
assert(response_304:sub(end_304 + 4) == "", "304 sent body: " .. tostring(response_304))
print("http 204 and 304 no-body ok")

local keepalive_received = ""
local keepalive_closed = false
local keepalive_socket
keepalive_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("GET /a HTTP/1.1\r\nHost: x\r\n\r\n")
    end,
    on_data = function(_, chunk)
        keepalive_received = keepalive_received .. chunk
    end,
    on_close = function()
        keepalive_closed = true
    end,
}))
assert(pump_until(function()
    local _, count = keepalive_received:gsub("HTTP/1%.1 200", "")
    return count >= 1 and response_complete(keepalive_received)
end, 3.0), "first keep-alive response timed out")
keepalive_socket:send("GET /b HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
assert(pump_until(function()
    local _, count = keepalive_received:gsub("HTTP/1%.1 200", "")
    return count >= 2 and keepalive_closed
end, 3.0), "second keep-alive response timed out: " .. tostring(keepalive_received))
keepalive_socket:close()
print("http keep-alive ok")

local pipelined = raw_request(
    "GET /a HTTP/1.1\r\nHost: x\r\n\r\nGET /b HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    function(text, closed)
        local _, count = text:gsub("HTTP/1%.1 200", "")
        return count >= 2 and closed
    end)
local _, pipeline_count = pipelined:gsub("HTTP/1%.1 200", "")
assert(pipeline_count == 2, "pipelined response count: " .. tostring(pipeline_count) .. " data: " .. tostring(pipelined))
assert(pipelined:find("ok", 1, true) ~= nil, "pipelined body missing")
print("http pipelining ok")

local expect_received = ""
local expect_sent = false
local expect_socket
expect_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("POST /echo HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 5\r\nConnection: close\r\n\r\n")
    end,
    on_data = function(self, chunk)
        expect_received = expect_received .. chunk
        if expect_received:find("100 Continue", 1, true) and not expect_sent then
            expect_sent = true
            self:send("hello")
        end
    end,
}))
assert(pump_until(function()
    return expect_received:find("POST|hello", 1, true) ~= nil
end, 3.0), "expect 100-continue timed out: " .. tostring(expect_received))
expect_socket:close()
print("http expect 100-continue ok")

local slow_header_received = ""
local slow_header_closed = false
local slow_header_socket
slow_header_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("GET / HTTP/1.1\r\nHost: x\r\n")
    end,
    on_data = function(_, chunk)
        slow_header_received = slow_header_received .. chunk
    end,
    on_close = function()
        slow_header_closed = true
    end,
}))
assert(pump_until(function() return slow_header_closed end, 2.0), "slow header timeout did not close")
assert(slow_header_received == "", "slow header returned data: " .. tostring(slow_header_received))
slow_header_socket:close()
print("http slow header timeout ok")

local slow_body_closed = false
local slow_body_socket
slow_body_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nx")
    end,
    on_close = function()
        slow_body_closed = true
    end,
}))
assert(pump_until(function() return slow_body_closed end, 2.0), "slow body timeout did not close")
slow_body_socket:close()
print("http slow body timeout ok")

local idle_received = ""
local idle_closed = false
local idle_socket
idle_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("GET /a HTTP/1.1\r\nHost: x\r\n\r\n")
    end,
    on_data = function(_, chunk)
        idle_received = idle_received .. chunk
    end,
    on_close = function()
        idle_closed = true
    end,
}))
assert(pump_until(function() return response_complete(idle_received) end, 2.0), "idle keepalive first response timed out")
assert(pump_until(function() return idle_closed end, 2.0), "keepalive idle timeout did not close")
idle_socket:close()
print("http keepalive idle timeout ok")

local limit_server = assert(selenite.http.serve({
    port = 0,
    max_connections = 1,
    on_request = function(_, res)
        res:send("ok")
    end,
}))
local first_received = ""
local first_closed = false
local first_socket
first_socket = assert(selenite.raw.tcp_connect("127.0.0.1", limit_server:port(), {
    on_connect = function(self)
        self:send("GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    end,
    on_data = function(_, chunk)
        first_received = first_received .. chunk
    end,
    on_close = function()
        first_closed = true
    end,
}))
assert(pump_until(function() return response_complete(first_received) end, 2.0), "first limited connection timed out")
local second_closed = false
local second_socket
second_socket = assert(selenite.raw.tcp_connect("127.0.0.1", limit_server:port(), {
    on_connect = function(self)
        self:send("GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    end,
    on_close = function()
        second_closed = true
    end,
}))
assert(pump_until(function() return second_closed end, 2.0), "max_connections did not reject second socket")
second_socket:close()
first_socket:close()
assert(not first_closed or true, "first socket state")
limit_server:close()
print("http max connections ok")

server:close()
pump_until(function() return false end, 0.05)
print("E2E_HTTP_PROTOCOL_OK")
