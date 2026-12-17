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

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
if not cert_path or cert_path == "" or not key_path or key_path == "" then
    print("ws tls skipped: no fixture path")
    print("E2E_WS_TLS_OK")
    return
end
local cert = read_pem(cert_path)
local key = read_pem(key_path)

local server, server_error = selenite.ws.listen("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    on_message = function(self, message)
        self:send("echo:" .. message)
    end,
})
if server == nil then
    assert(server_error == "tls_unavailable", "tls listen error: " .. tostring(server_error))
    local client, client_error = selenite.ws.connect("wss://127.0.0.1:1/", {})
    assert(client == nil, "wss connect accepted without tls")
    assert(client_error == "tls_unavailable", "wss connect error: " .. tostring(client_error))
    print("ws tls unavailable ok")
    print("E2E_WS_TLS_OK")
    return
end

local ws_url = "wss://127.0.0.1:" .. tostring(server:port()) .. "/"
local ok_state = { opened = false, message = nil, error = nil }
local ok_client = selenite.ws.connect(ws_url, {
    verify_tls = false,
    on_open = function(self)
        ok_state.opened = true
        self:send("secure")
    end,
    on_message = function(_, message)
        ok_state.message = message
    end,
    on_error = function(_, err)
        ok_state.error = err
    end,
})
assert(ok_client ~= nil, "wss client returned nil")
assert(pump_until(function() return ok_state.message ~= nil or ok_state.error ~= nil end, 5.0), "wss echo timed out")
assert(ok_state.error == nil, "wss client error: " .. tostring(ok_state.error and ok_state.error.code))
assert(ok_state.message == "echo:secure", "wss echo mismatch: " .. tostring(ok_state.message))
ok_client:close()

local fail_state = { opened = false, error = nil }
local fail_client = selenite.ws.connect(ws_url, {
    verify_tls = true,
    on_open = function()
        fail_state.opened = true
    end,
    on_error = function(_, err)
        fail_state.error = err
    end,
})
assert(fail_client ~= nil, "wss verify client returned nil")
assert(pump_until(function() return fail_state.error ~= nil or fail_state.opened end, 5.0), "wss verify test timed out")
assert(not fail_state.opened, "self-signed wss verified unexpectedly")
assert(fail_state.error ~= nil and fail_state.error.code == "tls_error",
    "wss verify error: " .. tostring(fail_state.error and fail_state.error.code))
fail_client:close()
server:close()
print("ws tls server echo and verification ok")

local http_server = assert(selenite.http.serve({
    port = 0,
    tls = true,
    cert_pem = cert,
    key_pem = key,
}))
http_server:ws("/secure", {
    on_message = function(self, message)
        self:send("upgrade:" .. message)
    end,
})
local upgrade_state = { opened = false, message = nil, error = nil }
local upgrade_client = selenite.ws.connect("wss://127.0.0.1:" .. tostring(http_server:port()) .. "/secure", {
    verify_tls = false,
    on_open = function(self)
        upgrade_state.opened = true
        self:send("hello")
    end,
    on_message = function(_, message)
        upgrade_state.message = message
    end,
    on_error = function(_, err)
        upgrade_state.error = err
    end,
})
assert(upgrade_client ~= nil, "upgrade wss client returned nil")
assert(pump_until(function() return upgrade_state.message ~= nil or upgrade_state.error ~= nil end, 5.0), "upgrade wss timed out")
assert(upgrade_state.error == nil, "upgrade wss error: " .. tostring(upgrade_state.error and upgrade_state.error.code))
assert(upgrade_state.message == "upgrade:hello", "upgrade wss echo mismatch: " .. tostring(upgrade_state.message))
upgrade_client:close()
http_server:close()

pump_until(function() return false end, 0.05)
print("E2E_WS_TLS_OK")
