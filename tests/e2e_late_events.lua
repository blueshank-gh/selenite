local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function wait_queued(timeout)
    local deadline = selenite.util.now() + timeout
    while selenite.runtime.stats().queued == 0 and selenite.util.now() < deadline do
        selenite.util.sleep(0.002)
    end
    return selenite.runtime.stats().queued > 0
end

local function bind_listener(base_port)
    for offset = 0, 50 do
        local state = { accepted = nil, failed = false }
        local port = base_port + offset
        local listener = assert(selenite.raw.tcp_listen("127.0.0.1", port, {
            on_accept = function(_, conn)
                state.accepted = conn
            end,
            on_error = function(_, err)
                if err ~= nil and err.code == "bind_error" then
                    state.failed = true
                end
            end,
        }, {
            read_timeout_ms = 5000,
            write_timeout_ms = 5000,
        }))
        assert(listener ~= nil, "tcp_listen returned nil")
        selenite.util.sleep(0.1)
        selenite.runtime()
        if not state.failed then
            return listener, port, state
        end
        listener:close()
        selenite.runtime()
    end
    error("could not bind a test port")
end

local major, minor = string.match(_VERSION, "(%d+)%.(%d+)")
local base_port = 25000 + (tonumber(major) or 5) * 1000 + (tonumber(minor) or 1) * 100
local listener, port, server_state = bind_listener(base_port)

local connected = false
local late_after_close = false
local client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function()
        connected = true
    end,
    on_data = function()
        late_after_close = true
    end,
    on_error = function()
        late_after_close = true
    end,
    on_close = function()
        late_after_close = true
    end,
}))
assert(client ~= nil, "tcp_connect returned nil")
assert(pump_until(function() return connected and server_state.accepted ~= nil end, 10.0), "client did not connect")
selenite.runtime()
server_state.accepted:send("late-close-payload")
assert(wait_queued(5.0), "late close event was not queued")
assert(client:close() == true, "close returned false")
selenite.runtime()
assert(not late_after_close, "callback ran for a closed handle")
print("late event after close dropped ok")

server_state.accepted:close()
server_state.accepted = nil
selenite.runtime()
pump_until(function() return false end, 0.05)

local gc_connected = false
local gc_late = false
local gc_client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function()
        gc_connected = true
    end,
    on_data = function()
        gc_late = true
    end,
    on_error = function()
        gc_late = true
    end,
    on_close = function()
        gc_late = true
    end,
}))
assert(gc_client ~= nil, "second tcp_connect returned nil")
assert(pump_until(function() return gc_connected and server_state.accepted ~= nil end, 10.0), "second client did not connect")
selenite.runtime()
server_state.accepted:send("late-gc-payload")
assert(wait_queued(5.0), "late gc event was not queued")
gc_client = nil
collectgarbage("collect")
collectgarbage("collect")
selenite.runtime()
assert(not gc_late, "callback ran for a garbage-collected handle")
print("late event after userdata gc dropped ok")

if server_state.accepted ~= nil then
    server_state.accepted:close()
    server_state.accepted = nil
end
selenite.runtime()
pump_until(function() return false end, 0.05)

local timeout_connected = false
local timeout_error = nil
local timeout_closed = false
local timeout_order = {}
local timeout_client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function()
        timeout_connected = true
    end,
    on_error = function(_, err)
        timeout_error = err
        timeout_order[#timeout_order + 1] = "error"
    end,
    on_close = function()
        timeout_closed = true
        timeout_order[#timeout_order + 1] = "close"
    end,
}, {
    read_timeout_ms = 100,
}))
assert(timeout_client ~= nil, "timeout tcp_connect returned nil")
assert(pump_until(function() return timeout_connected and server_state.accepted ~= nil end, 5.0), "timeout client did not connect")
assert(pump_until(function() return timeout_closed end, 5.0), "read timeout did not close client")
assert(timeout_error ~= nil and timeout_error.code == "timeout", "read timeout code missing")
assert(timeout_error.message == "read timed out", "read timeout message missing")
assert(#timeout_order == 2 and timeout_order[1] == "error" and timeout_order[2] == "close", "timeout callback order changed")
print("raw read timeout event ok")

if server_state.accepted ~= nil then
    server_state.accepted:close()
    server_state.accepted = nil
end
listener:close()
pump_until(function() return false end, 0.05)

local orphan_accept = false
local stale_listener = assert(selenite.raw.tcp_listen("127.0.0.1", base_port + 100, {
    on_accept = function(_, conn)
        orphan_accept = true
        conn:close()
    end,
    on_error = function() end,
}, {
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
}))
assert(stale_listener ~= nil, "stale listener returned nil")
pump_until(function() return false end, 0.1)
local baseline_handles = selenite.runtime().handles
local orphan_client = assert(selenite.raw.tcp_connect("127.0.0.1", base_port + 100, {}))
selenite.util.sleep(0.1)
assert(stale_listener:close() == true, "stale parent close returned false")
orphan_client:close()
pump_until(function() return false end, 0.2)
assert(not orphan_accept, "accept callback ran for a closed listener")
assert(selenite.runtime().handles == baseline_handles - 1, "stale accept child handle leaked")
print("stale accept child cleanup ok")

local hang_server = assert(selenite.http.serve({
    port = 0,
    handler_timeout_ms = 500,
    on_request = function(req, res)
        if req.path == "/hang" or req.path == "/rpc-hang" then
            return
        end
        res:status(200)
        res:send("ok")
    end,
}))
local hang_base = "http://127.0.0.1:" .. tostring(hang_server:port())

local http_close_late = false
local http_close_request = assert(selenite.http.get(hang_base .. "/hang", function()
    http_close_late = true
end, {
    timeout_ms = 50,
    on_error = function()
        http_close_late = true
    end,
}))
assert(http_close_request ~= nil, "http close request returned nil")
selenite.util.sleep(0.15)
assert(http_close_request:close() == true, "http request close returned false")
pump_until(function() return false end, 0.2)
assert(not http_close_late, "http completion ran after request close")

local http_gc_late = false
local http_gc_request = assert(selenite.http.get(hang_base .. "/hang", function()
    http_gc_late = true
end, {
    timeout_ms = 50,
    on_error = function()
        http_gc_late = true
    end,
}))
assert(http_gc_request ~= nil, "http gc request returned nil")
selenite.util.sleep(0.15)
http_gc_request = nil
collectgarbage("collect")
collectgarbage("collect")
pump_until(function() return false end, 0.2)
assert(not http_gc_late, "http completion ran after request userdata gc")
print("late http completion dropped ok")

local ws_late_close = false
local ws_server_socket = nil
local ws_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_open = function(self)
        ws_server_socket = self
    end,
    on_message = function() end,
}))
local ws_url = "ws://127.0.0.1:" .. tostring(ws_server:port()) .. "/"
local ws_client = assert(selenite.ws.connect(ws_url, {
    on_open = function() end,
    on_message = function()
        ws_late_close = true
    end,
}))
assert(pump_until(function() return ws_server_socket ~= nil and ws_client:is_open() end, 5.0), "ws late server did not open")
pump_until(function() return false end, 0.05)
ws_server_socket:send("late-ws-close")
assert(wait_queued(5.0), "ws close message was not queued")
assert(ws_client:close() == true, "ws client close returned false")
pump_until(function() return false end, 0.2)
assert(not ws_late_close, "ws message callback ran after close")

local ws_late_gc = false
local ws_server2_socket = nil
local ws_server2 = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_open = function(self)
        ws_server2_socket = self
    end,
    on_message = function() end,
}))
local ws_url2 = "ws://127.0.0.1:" .. tostring(ws_server2:port()) .. "/"
local ws_gc_client = assert(selenite.ws.connect(ws_url2, {
    on_open = function() end,
    on_message = function()
        ws_late_gc = true
    end,
}))
assert(pump_until(function() return ws_server2_socket ~= nil and ws_gc_client:is_open() end, 5.0), "ws gc client did not open")
pump_until(function() return false end, 0.05)
ws_server2_socket:send("late-ws-gc")
assert(wait_queued(5.0), "ws gc message was not queued")
ws_gc_client = nil
collectgarbage("collect")
collectgarbage("collect")
pump_until(function() return false end, 0.2)
assert(not ws_late_gc, "ws message callback ran after userdata gc")
ws_server:close()
ws_server2:close()
pump_until(function() return false end, 0.1)
print("late websocket events dropped ok")

local rpc_close_late = false
local rpc_client = assert(selenite.rpc.client(hang_base .. "/rpc-hang", { timeout_ms = 50 }))
local rpc_call = assert(rpc_client:call("slow", {}))
rpc_call:on_response(function()
    rpc_close_late = true
end)
rpc_call:on_error(function()
    rpc_close_late = true
end)
selenite.util.sleep(0.15)
assert(rpc_call:close() == true, "rpc call close returned false")
pump_until(function() return false end, 0.2)
assert(not rpc_close_late, "rpc completion ran after call close")
rpc_client:close()
hang_server:close()
pump_until(function() return false end, 0.1)
print("late rpc completion dropped ok")
print("E2E_OK")
