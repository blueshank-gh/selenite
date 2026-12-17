local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local server = assert(selenite.http.serve("127.0.0.1", 0, {}))
local port = server:port()
local base = "http://127.0.0.1:" .. tostring(port)
local ws_base = "ws://127.0.0.1:" .. tostring(port)

server:get("/auth", function(req, res)
    res:status(200)
    res:send("ok")
end)

server:ws("/secure", {
    on_handshake = function(ctx)
        if ctx.request.query.token == "ok" then
            ctx:accept()
        else
            ctx:reject(403, "forbidden")
        end
    end,
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
})

local auth_requests = {}
server:ws("/async", {
    on_handshake = function(ctx)
        auth_requests[#auth_requests + 1] = selenite.http.get(base .. "/auth", function(response)
            if response and response.status == 200 then
                ctx:accept()
            else
                ctx:reject(401, "denied")
            end
        end)
    end,
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
})

server:ws("/timeout", {
    handshake_timeout_ms = 300,
    on_handshake = function(ctx) end,
})

local function connect(route, handlers)
    return selenite.ws.connect(ws_base .. route, handlers)
end

local authorized = { opened = false, message = nil, error = nil }
local authorized_client = assert(connect("/secure?token=ok", {
    on_open = function(self)
        authorized.opened = true
        self:send("hi")
    end,
    on_message = function(self, message, binary)
        if not binary then
            authorized.message = message
        end
    end,
    on_error = function(self, err)
        authorized.error = err
    end,
}))
assert(pump_until(function() return authorized.message ~= nil or authorized.error ~= nil end, 5.0), "authorized handshake timed out")
assert(authorized.error == nil, "authorized handshake error: " .. tostring(authorized.error and authorized.error.code))
assert(authorized.opened, "authorized client did not open")
assert(authorized.message == "echo:hi", "authorized echo mismatch: " .. tostring(authorized.message))
authorized_client:close()

local denied = { opened = false, error = nil }
local denied_client = assert(connect("/secure", {
    on_open = function(self)
        denied.opened = true
    end,
    on_error = function(self, err)
        denied.error = err
    end,
}))
assert(pump_until(function() return denied.error ~= nil or denied.opened end, 5.0), "rejected handshake timed out")
assert(not denied.opened, "rejected client opened")
assert(denied.error ~= nil, "rejected handshake had no error")
denied_client:close()

local deferred = { opened = false, message = nil, error = nil }
local deferred_client = assert(connect("/async", {
    on_open = function(self)
        deferred.opened = true
        self:send("hi")
    end,
    on_message = function(self, message, binary)
        if not binary then
            deferred.message = message
        end
    end,
    on_error = function(self, err)
        deferred.error = err
    end,
}))
assert(pump_until(function() return deferred.message ~= nil or deferred.error ~= nil end, 5.0), "async handshake timed out")
assert(deferred.error == nil, "async handshake error: " .. tostring(deferred.error and deferred.error.code))
assert(deferred.opened, "async client did not open")
assert(deferred.message == "echo:hi", "async echo mismatch: " .. tostring(deferred.message))
deferred_client:close()

local timed = { opened = false, error = nil }
local timed_client = assert(connect("/timeout", {
    on_open = function(self)
        timed.opened = true
    end,
    on_error = function(self, err)
        timed.error = err
    end,
}))
assert(pump_until(function() return timed.error ~= nil or timed.opened end, 5.0), "timeout handshake timed out")
assert(not timed.opened, "timeout client opened")
assert(timed.error ~= nil, "timeout handshake had no error")
timed_client:close()

local bypass_response = nil
local bypass_socket = selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("GET /secure HTTP/1.1\r\nHost: 127.0.0.1:" .. tostring(port)
            .. "\r\nUpgrade: websocket, h2c\r\nConnection: Upgrade\r\n"
            .. "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n")
    end,
    on_data = function(_, chunk)
        bypass_response = (bypass_response or "") .. chunk
    end,
})
assert(bypass_socket ~= nil, "raw handshake socket returned nil")
assert(pump_until(function() return bypass_response ~= nil and bypass_response:find("\r\n\r\n", 1, true) ~= nil end, 5.0), "raw handshake timed out")
assert(bypass_response:find("101 Switching Protocols", 1, true) == nil, "upgrade token list bypassed handshake: " .. tostring(bypass_response))
assert(bypass_response:find("403", 1, true) ~= nil, "upgrade token list expected 403: " .. tostring(bypass_response))
bypass_socket:close()
print("websocket handshake token-list auth ok")

server:close()
pump_until(function() return false end, 0.1)

print("E2E_WS_HANDSHAKE_OK")
