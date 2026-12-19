local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local errors = {}
local opened = false
local received = nil
local server_socket = nil

local server = selenite.http.serve("127.0.0.1", 0, {})
assert(server ~= nil, "selenite.http.serve returned nil")
assert(#server:connections() == 0, "http server started with connections")

server:ws("/ws", {
    on_open = function(self)
        server_socket = self
        assert(self:is_open(), "server socket not open")
        assert(self:id() > 0, "server socket id missing")
    end,
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "server: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
})

local url = "ws://127.0.0.1:" .. tostring(server:port()) .. "/ws"
local client = selenite.ws.connect(url, {
    on_open = function(self)
        opened = true
        self:send("hello-http-ws")
    end,
    on_message = function(self, message, binary)
        if not binary then
            received = message
        end
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "client: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
})
assert(client ~= nil, "selenite.ws.connect returned nil")

assert(pump_until(function() return received ~= nil or #errors > 0 end, 5.0), "http websocket echo timed out")
assert(#errors == 0, "http websocket errors: " .. table.concat(errors, "; "))
assert(opened, "http websocket client did not open")
assert(received == "echo:hello-http-ws", "http websocket echo mismatch: " .. tostring(received))
print("http websocket echo ok: " .. received)

local active = server:connections()
assert(type(active) == "table" and #active == 1, "http websocket connections count mismatch")
assert(active[1] == server_socket, "http websocket connection identity mismatch")
assert(active[1]:id() == server_socket:id(), "http websocket connection id mismatch")
print("http websocket server connections ok")

client:close()
assert(pump_until(function() return #server:connections() == 0 end, 5.0), "http websocket connections did not drain")
server:close()
pump_until(function() return false end, 0.1)

print("E2E_HTTP_WS_OK")
