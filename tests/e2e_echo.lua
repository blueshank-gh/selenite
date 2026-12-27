if SELENITE_MODULE_PATH then
    package.preload["selenite"] = function(name)
        local loader, err = package.loadlib(SELENITE_MODULE_PATH, "luaopen_selenite")
        assert(loader, err)
        return loader(name)
    end
    local required = require("selenite")
    assert(type(required) == "table", "require(\"selenite\") did not return a table")
    assert(required == selenite, "require(\"selenite\") did not return the selenite table")
    assert(type(selenite.http) == "table", "selenite.http is missing")
    assert(type(selenite.runtime) == "table", "selenite.runtime is missing")
    print("require(\"selenite\") ok")
else
    assert(type(selenite) == "table", "global selenite table is missing")
end

local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local tcp_received = nil
local udp_received = nil
local accepted_socket = nil
local errors = {}

local server = selenite.raw.tcp_listen("127.0.0.1", 19091, {
    on_accept = function(self, socket)
        accepted_socket = socket
        assert(socket:id() > 0, "accepted socket id missing")
        socket:on_data(function(conn, chunk)
            conn:send(chunk)
        end)
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "tcp server: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}, {
    nodelay = true,
    keepalive = true,
    recv_buffer = 65536,
    send_buffer = 65536,
    backlog = 16,
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
})
assert(server ~= nil, "tcp_listen returned nil")
assert(server:id() > 0, "listener id missing")

-- give the listener a moment to bind before connecting
selenite.util.sleep(0.05)

local connect_calls = 0
local client = selenite.raw.tcp_connect("127.0.0.1", 19091, {
    on_connect = function(self)
        connect_calls = connect_calls + 1
        self:send("hello selenite")
    end,
    on_data = function(self, chunk)
        tcp_received = chunk
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "tcp client: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}, {
    nodelay = true,
    keepalive = true,
    recv_buffer = 65536,
    send_buffer = 65536,
    connect_timeout_ms = 5000,
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
})
assert(client ~= nil, "tcp_connect returned nil")

assert(pump_until(function() return tcp_received ~= nil end, 5.0), "tcp echo timed out")
assert(#errors == 0, "tcp transport errors: " .. table.concat(errors, "; "))
assert(tcp_received == "hello selenite", "tcp echo mismatch: " .. tostring(tcp_received))
print("tcp echo ok: " .. tcp_received)

assert(client:id() > 0, "client id missing")
local not_listener, not_listener_err = client:connections()
assert(not_listener == nil and not_listener_err == "not_listener", "non-listener connections() did not fail")
local active = server:connections()
assert(type(active) == "table" and #active == 1, "listener connections count mismatch")
assert(active[1] == accepted_socket, "listener connection identity mismatch")
assert(active[1]:id() == accepted_socket:id(), "listener connection id mismatch")
print("raw listener connections ok")

assert(client:status() == "connected", "raw client status not connected")
assert(client:disconnect() == true, "raw disconnect failed")
assert(client:disconnect() == false, "second raw disconnect should be false")
assert(client:status() == "disconnected", "raw disconnect status")
local disconnected_send, disconnected_send_err = client:send("x")
assert(disconnected_send == nil and disconnected_send_err == "not_connected", "raw send while disconnected")
tcp_received = nil
assert(client:connect() == true, "raw connect failed")
assert(client:connect() == false, "second raw connect should be false")
assert(pump_until(function()
    return client:status() == "connected" and tcp_received == "hello selenite"
end, 5.0), "raw client did not reconnect")
assert(connect_calls == 2, "raw connect callback count after reconnect")
assert(client:close() == true, "raw client close failed")
assert(client:status() == "closed", "raw client status after close")
local closed_connect, closed_connect_err = client:connect()
assert(closed_connect == nil and closed_connect_err == "closed", "raw connect after close")
assert(pump_until(function() return #server:connections() == 0 end, 5.0), "listener connections did not drain")
server:close()
pump_until(function() return false end, 0.02)

local udp_server = selenite.raw.udp_bind("127.0.0.1", 19092, {
    on_data = function(self, data, peer)
        self:send_to(data, peer.host, peer.port)
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "udp server: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}, {
    recv_buffer = 65536,
    send_buffer = 65536,
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
})
assert(udp_server ~= nil, "udp_bind (server) returned nil")

local udp_client = selenite.raw.udp_bind("127.0.0.1", 0, {
    on_data = function(self, data, peer)
        udp_received = data
    end,
    on_error = function(self, err)
        errors[#errors + 1] = "udp client: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}, {
    recv_buffer = 65536,
    send_buffer = 65536,
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
})
assert(udp_client ~= nil, "udp_bind (client) returned nil")

selenite.util.sleep(0.05)
udp_client:send_to("udp ping", "127.0.0.1", 19092)

assert(pump_until(function() return udp_received ~= nil end, 5.0), "udp echo timed out")
assert(#errors == 0, "udp transport errors: " .. table.concat(errors, "; "))
assert(udp_received == "udp ping", "udp echo mismatch: " .. tostring(udp_received))
print("udp echo ok: " .. udp_received)

udp_client:close()
udp_server:close()
pump_until(function() return false end, 0.02)

local bad_buffer, bad_buffer_err = selenite.raw.tcp_listen("127.0.0.1", 0, {}, { recv_buffer = -1 })
assert(bad_buffer == nil and bad_buffer_err == "invalid_argument", "invalid recv_buffer was accepted")
local bad_backlog, bad_backlog_err = selenite.raw.tcp_listen("127.0.0.1", 0, {}, { backlog = 0 })
assert(bad_backlog == nil and bad_backlog_err == "invalid_argument", "invalid backlog was accepted")
local bad_timeout, bad_timeout_err = selenite.raw.tcp_connect("127.0.0.1", 19091, {}, { connect_timeout_ms = -1 })
assert(bad_timeout == nil and bad_timeout_err == "invalid_argument", "invalid connect_timeout_ms was accepted")
print("raw socket option validation ok")

print("E2E_OK")
