if SELENITE_MODULE_PATH then
    package.preload["selenite"] = function(name)
        local loader, err = package.loadlib(SELENITE_MODULE_PATH, "luaopen_selenite")
        assert(loader, err)
        return loader(name)
    end
    local required = require("selenite")
    assert(type(required) == "table", "require(\"selenite\") did not return a table")
    assert(required == selenite, "require(\"selenite\") did not return the selenite table")
    assert(type(selenite.raw) == "table", "selenite.raw is missing")
end

local function pump_for(seconds)
    local deadline = selenite.util.now() + seconds
    while selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
end

local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local function socket_path(tag)
    local directory = os.getenv("TEMP") or os.getenv("TMP")
    if directory == nil or directory == "" then
        directory = "/tmp"
    end
    local separator = string.find(directory, "\\", 1, true) ~= nil and "\\" or "/"
    local id = selenite.util.uuid()
    assert(type(id) == "string", "uuid unavailable")
    return directory .. separator .. "sl_" .. tag .. "_" .. id
end

assert(type(selenite.raw.unix_connect) == "function", "selenite.raw.unix_connect missing")
assert(type(selenite.raw.unix_listen) == "function", "selenite.raw.unix_listen missing")

local configured = selenite.runtime.configure({ io_threads = 4 })
assert(configured ~= nil and configured.io_workers == 4, "unix test runtime configure failed")

local can_remove = type(os.remove) == "function"
local errors = {}
local accepted = {}
local connect_calls = 0
local client_closes = 0
local allow_peer_reset = false
local echo_received = nil
local payload = "hello unix selenite"
local server_path = socket_path("echo")
if can_remove then
    assert(os.remove(server_path) == nil, "temporary unix socket path already exists")
end

local server = assert(selenite.raw.unix_listen(server_path, {
    on_accept = function(_, socket)
        accepted[#accepted + 1] = socket
        assert(socket:id() > 0, "accepted unix socket id missing")
        assert(socket:status() == "connected", "accepted unix socket is not connected")
        socket:on_data(function(conn, chunk)
            conn:send(chunk)
        end)
        socket:on_error(function(_, err)
            if err.code ~= "socket_error" then
                errors[#errors + 1] = "unix server socket: " .. tostring(err.code) .. " " .. tostring(err.message)
            end
        end)
    end,
    on_error = function(_, err)
        errors[#errors + 1] = "unix listener: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}, {
    recv_buffer = 65536,
    send_buffer = 65536,
    backlog = 16,
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
}))
assert(server ~= nil, "unix_listen returned nil")
assert(server:id() > 0, "unix listener id missing")
assert(server:status() == "listening", "unix listener status mismatch")

local duplicate = assert(selenite.raw.unix_listen(server_path, { on_accept = function() end }))
assert(duplicate == server, "duplicate unix listener did not return the same userdata")
assert(duplicate:id() == server:id(), "duplicate unix listener id mismatch")

pump_for(0.05)
assert(#errors == 0, "unix listener errors: " .. table.concat(errors, "; "))

local client = assert(selenite.raw.unix_connect(server_path, {
    on_connect = function(self)
        connect_calls = connect_calls + 1
        assert(self:send(payload) == true, "unix client send failed")
    end,
    on_data = function(_, chunk)
        echo_received = chunk
    end,
    on_close = function()
        client_closes = client_closes + 1
    end,
    on_error = function(_, err)
        if err.code == "socket_error" and allow_peer_reset then
            return
        end
        errors[#errors + 1] = "unix client: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}, {
    recv_buffer = 65536,
    send_buffer = 65536,
    connect_timeout_ms = 5000,
    read_timeout_ms = 5000,
    write_timeout_ms = 5000,
}))
assert(client ~= nil, "unix_connect returned nil")
assert(client:id() > 0, "unix client id missing")

assert(pump_until(function()
    return echo_received ~= nil and #accepted >= 1
end, 5.0), "unix echo timed out")
assert(#errors == 0, "unix transport errors: " .. table.concat(errors, "; "))
assert(echo_received == payload, "unix echo mismatch: " .. tostring(echo_received))
assert(client:status() == "connected", "unix client status mismatch: " .. tostring(client:status()))

local not_listener, not_listener_err = client:connections()
assert(not_listener == nil and not_listener_err == "not_listener", "unix client connections() did not fail")
local active = server:connections()
assert(type(active) == "table" and #active == 1, "unix listener connections count mismatch")
assert(active[1] == accepted[1], "unix listener connection identity mismatch")
assert(active[1]:id() == accepted[1]:id(), "unix listener connection id mismatch")
print("unix echo ok")

allow_peer_reset = true
assert(accepted[1]:close() == true, "unix server connection close failed")
assert(pump_until(function()
    return client_closes == 1 and client:status() == "disconnected"
end, 5.0), "unix peer close did not leave the client reusable")
allow_peer_reset = false
echo_received = nil
assert(client:connect() == true, "unix connect after peer close failed")
assert(client:connect() == false, "second unix connect after peer close should be false")
assert(pump_until(function()
    return connect_calls == 2 and echo_received == payload and #accepted >= 2
end, 5.0), "unix client did not reconnect after peer close")
print("unix peer close reconnect ok")

assert(client:disconnect() == true, "unix disconnect failed")
assert(client:disconnect() == false, "second unix disconnect should be false")
assert(client:status() == "disconnected", "unix disconnect status mismatch")
local disconnected_send, disconnected_send_err = client:send("x")
assert(disconnected_send == nil and disconnected_send_err == "not_connected", "unix send while disconnected")

echo_received = nil
assert(client:connect() == true, "unix connect failed")
assert(client:connect() == false, "second unix connect should be false")
assert(pump_until(function()
    return connect_calls == 3 and echo_received == payload and #accepted >= 3
end, 5.0), "unix client did not reconnect")
assert(#errors == 0, "unix reconnect errors: " .. table.concat(errors, "; "))
print("unix reconnect ok")

assert(client:close() == true, "unix client close failed")
assert(client:close() == false, "second unix client close should be false")
assert(client:status() == "closed", "unix client close status mismatch")
local closed_connect, closed_connect_err = client:connect()
assert(closed_connect == nil and closed_connect_err == "closed", "unix connect after close")
assert(pump_until(function()
    return #server:connections() == 0
end, 5.0), "unix listener connections did not drain")
for _, socket in ipairs(accepted) do
    socket:close()
end

assert(server:close() == true, "unix listener close failed")
assert(server:close() == false, "second unix listener close should be false")
assert(server:status() == "closed", "unix listener close status mismatch")
pump_for(0.05)
if can_remove then
    assert(os.remove(server_path) == nil, "unix listener did not remove its socket path")
end

local reopen_error = nil
local reopened = assert(selenite.raw.unix_listen(server_path, {
    on_error = function(_, err)
        reopen_error = err
    end,
}))
assert(reopened ~= server, "closed unix listener endpoint was reused")
pump_for(0.1)
assert(reopen_error == nil, "reopened unix listener bind failed: " .. tostring(reopen_error and reopen_error.code))
assert(reopened:close() == true, "reopened unix listener close failed")
pump_for(0.03)
if can_remove then
    assert(os.remove(server_path) == nil, "reopened unix listener did not remove its socket path")
end
print("unix listener cleanup ok")

if can_remove then
    local blocked_path = socket_path("blocked")
    local blocked_file = assert(io.open(blocked_path, "wb"))
    blocked_file:write("keep")
    blocked_file:close()
    local bind_error = nil
    local blocked = assert(selenite.raw.unix_listen(blocked_path, {
        on_error = function(_, err)
            bind_error = err
        end,
    }))
    assert(pump_until(function() return bind_error ~= nil end, 5.0), "unix bind failure did not report an error")
    assert(bind_error.code == "bind_error", "unix bind failure code: " .. tostring(bind_error.code))
    blocked:close()
    pump_for(0.03)
    local blocked_check = assert(io.open(blocked_path, "rb"), "failed unix bind removed existing path")
    local blocked_content = blocked_check:read("*a")
    blocked_check:close()
    assert(blocked_content == "keep", "failed unix bind changed existing path")
    assert(os.remove(blocked_path) ~= nil, "failed to remove blocked test path")
    print("unix existing path protection ok")
end

local missing_path = socket_path("missing")
local connect_error = nil
local missing = assert(selenite.raw.unix_connect(missing_path, {
    on_error = function(_, err)
        connect_error = err
    end,
}))
assert(pump_until(function() return connect_error ~= nil end, 5.0), "missing unix socket did not report an error")
assert(connect_error.code == "connect_error", "missing unix socket code: " .. tostring(connect_error.code))
assert(missing:close() == true, "missing unix client close failed")
print("unix connect failure ok")

local timeout_path = socket_path("timeout")
local timeout_accepted = nil
local timeout_listener = assert(selenite.raw.unix_listen(timeout_path, {
    on_accept = function(_, socket)
        timeout_accepted = socket
        socket:on_data(function() end)
    end,
    on_error = function(_, err)
        errors[#errors + 1] = "unix timeout listener: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}))
pump_for(0.05)
local timeout_error = nil
local timeout_closed = false
local timeout_order = {}
local timeout_client = assert(selenite.raw.unix_connect(timeout_path, {
    on_connect = function() end,
    on_error = function(_, err)
        timeout_error = err
        timeout_order[#timeout_order + 1] = "error"
    end,
    on_close = function()
        timeout_closed = true
        timeout_order[#timeout_order + 1] = "close"
    end,
}, {
    read_timeout_ms = 80,
    write_timeout_ms = 5000,
}))
assert(pump_until(function()
    return timeout_error ~= nil and timeout_closed
end, 5.0), "unix read timeout did not fire")
assert(timeout_error.code == "timeout", "unix timeout code: " .. tostring(timeout_error.code))
assert(timeout_error.message == "read timed out", "unix timeout message mismatch")
assert(#timeout_order == 2 and timeout_order[1] == "error" and timeout_order[2] == "close",
    "unix timeout callback order changed")
timeout_client:close()
if timeout_accepted ~= nil then
    timeout_accepted:close()
end
timeout_listener:close()
pump_for(0.05)
if can_remove then
    assert(os.remove(timeout_path) == nil, "unix timeout listener did not remove its socket path")
end
assert(#errors == 0, "unix timeout errors: " .. table.concat(errors, "; "))
print("unix read timeout ok")

local empty_connect, empty_connect_err = selenite.raw.unix_connect("")
assert(empty_connect == nil and empty_connect_err == "invalid_argument", "empty unix connect path accepted")
local empty_listen, empty_listen_err = selenite.raw.unix_listen("")
assert(empty_listen == nil and empty_listen_err == "invalid_argument", "empty unix listen path accepted")
local long_path = string.rep("a", 200)
local long_connect, long_connect_err = selenite.raw.unix_connect(long_path)
assert(long_connect == nil and long_connect_err == "invalid_argument", "long unix connect path accepted")
local long_listen, long_listen_err = selenite.raw.unix_listen(long_path)
assert(long_listen == nil and long_listen_err == "invalid_argument", "long unix listen path accepted")
local tls_connect, tls_connect_err = selenite.raw.unix_connect(server_path, {}, { tls = true })
assert(tls_connect == nil and tls_connect_err == "unsupported", "unix TLS connect accepted")
local tls_listen, tls_listen_err = selenite.raw.unix_listen(server_path, {}, { tls = true })
assert(tls_listen == nil and tls_listen_err == "unsupported", "unix TLS listen accepted")
local bad_buffer, bad_buffer_err = selenite.raw.unix_listen(server_path, {}, { recv_buffer = -1 })
assert(bad_buffer == nil and bad_buffer_err == "invalid_argument", "invalid unix recv_buffer accepted")
local bad_backlog, bad_backlog_err = selenite.raw.unix_listen(server_path, {}, { backlog = 0 })
assert(bad_backlog == nil and bad_backlog_err == "invalid_argument", "invalid unix backlog accepted")
local bad_timeout, bad_timeout_err = selenite.raw.unix_connect(server_path, {}, { connect_timeout_ms = -1 })
assert(bad_timeout == nil and bad_timeout_err == "invalid_argument", "invalid unix connect_timeout_ms accepted")
print("unix option validation ok")

print("E2E_UNIX_OK")
