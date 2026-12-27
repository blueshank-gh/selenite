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
local text_received = nil
local binary_received = nil
local client_opened = false
local client_protocol = nil
local server_protocol = nil
local server_socket = nil

local server = selenite.ws.listen("127.0.0.1", 0, {
    subprotocols = { "chat" },
    on_open = function(self)
        server_socket = self
        assert(self:id() > 0, "server socket id missing")
        server_protocol = self:protocol()
        assert(self:is_open(), "server socket not open")
        assert(not self:is_closed(), "server socket reported closed")
    end,
    on_message = function(self, message, binary)
        if binary then
            self:send_binary("bin:" .. message)
        else
            self:send("echo:" .. message)
        end
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "server: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
})
assert(server ~= nil, "selenite.ws.listen returned nil")

local url = "ws://127.0.0.1:" .. tostring(server:port()) .. "/echo"
local client = selenite.ws.connect(url, {
    subprotocols = { "unknown", "chat" },
    on_open = function(self)
        client_opened = true
        client_protocol = self:protocol()
        assert(self:is_open(), "client socket not open")
        assert(not self:is_closed(), "client socket reported closed")
        self:send("hello-ws")
        self:send_binary("hello-binary")
    end,
    on_message = function(self, message, binary)
        if binary then
            binary_received = message
        else
            text_received = message
        end
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "client: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
})
assert(client ~= nil, "selenite.ws.connect returned nil")

assert(pump_until(function() return (text_received ~= nil and binary_received ~= nil) or #errors > 0 end, 5.0), "websocket echo timed out")
assert(#errors == 0, "websocket errors: " .. table.concat(errors, "; "))
assert(client_opened, "client did not open")
assert(text_received == "echo:hello-ws", "websocket echo mismatch: " .. tostring(text_received))
assert(binary_received == "bin:hello-binary", "websocket binary echo mismatch: " .. tostring(binary_received))
assert(client_protocol == "chat", "client subprotocol: " .. tostring(client_protocol))
assert(server_protocol == "chat", "server subprotocol: " .. tostring(server_protocol))
print("websocket echo ok: " .. text_received)
print("websocket binary ok: " .. binary_received)
print("websocket subprotocol ok: " .. tostring(client_protocol))

local active = server:connections()
assert(type(active) == "table" and #active == 1, "websocket server connections count mismatch")
assert(active[1] == server_socket, "websocket server connection identity mismatch")
assert(active[1]:id() == server_socket:id(), "websocket server connection id mismatch")
print("websocket server connections ok")

client:close()
assert(client:is_closed(), "client socket not closed after close")
assert(not client:is_open(), "client socket still open after close")
assert(pump_until(function() return #server:connections() == 0 end, 5.0), "websocket server connections did not drain")

local manual_events = {}
local manual_socket = selenite.ws.connect(url, {
    on_open = function()
        manual_events[#manual_events + 1] = "open"
    end,
    on_message = function(_, message)
        manual_events[#manual_events + 1] = message
    end,
    on_error = function(_, err)
        manual_events[#manual_events + 1] = tostring(err.code)
    end,
})
assert(manual_socket ~= nil, "manual websocket connect returned nil")
assert(pump_until(function()
    return manual_socket:status() == "connected" and #manual_events >= 1
end, 5.0), "manual websocket did not open")
assert(manual_socket:disconnect() == true, "websocket disconnect failed")
assert(manual_socket:disconnect() == false, "second websocket disconnect should be false")
assert(manual_socket:status() == "disconnected", "websocket disconnect status")
assert(manual_socket:is_closed(), "websocket not closed after disconnect")
assert(manual_socket:connect() == true, "websocket connect failed")
assert(manual_socket:connect() == false, "second websocket connect should be false")
assert(pump_until(function()
    return manual_socket:status() == "connected" and #manual_events >= 2
end, 5.0), "manual websocket did not reconnect")
assert(manual_events[2] == "open", "manual websocket second open event")
manual_socket:send("again")
assert(pump_until(function()
    return manual_events[#manual_events] == "echo:again"
end, 5.0), "manual websocket echo after reconnect")
manual_socket:close()
local manual_closed_connect, manual_closed_connect_err = manual_socket:connect()
assert(manual_closed_connect == nil and manual_closed_connect_err == "closed", "websocket connect after close")
assert(pump_until(function() return #server:connections() == 0 end, 5.0), "manual websocket did not drain")
server:close()
pump_until(function() return false end, 0.1)

print("E2E_WS_OK")
