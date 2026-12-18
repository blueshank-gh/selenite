local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
end

local cert_path = assert(os.getenv("SELENITE_TEST_TLS_CERT"), "missing SELENITE_TEST_TLS_CERT")
local key_path = assert(os.getenv("SELENITE_TEST_TLS_KEY"), "missing SELENITE_TEST_TLS_KEY")
local cert = read_pem(cert_path)
local key = read_pem(key_path)
local port = tonumber(os.getenv("SELENITE_TEST_TLS_PORT") or "47923")

local missing, missing_err = selenite.raw.tcp_listen("127.0.0.1", port, {}, { tls = true })
assert(missing == nil, "tls listen without cert must return nil")
assert(missing_err == "tls_config", "expected tls_config, got " .. tostring(missing_err))

local plain_bad, plain_err = selenite.raw.tcp_connect("127.0.0.1", port, {}, { ca_pem = cert })
assert(plain_bad == nil and plain_err == "tls_config", "plaintext ca_pem should return tls_config")
local key_bad, key_err = selenite.raw.tcp_connect("127.0.0.1", port, {}, { tls = true, cert_pem = cert })
assert(key_bad == nil and key_err == "tls_config", "cert_pem without key_pem should return tls_config")

local server_error = nil
local client_error = nil
local received = nil

local listener = assert(selenite.raw.tcp_listen("127.0.0.1", port, {
    on_accept = function(_, socket)
        socket:on_data(function(conn, chunk)
            conn:send("echo:" .. chunk)
        end)
        socket:on_error(function(_, err)
            server_error = err
        end)
    end,
    on_error = function(_, err)
        server_error = err
    end,
}, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
}))

local client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("hello")
    end,
    on_data = function(self, chunk)
        received = chunk
        self:close()
    end,
    on_error = function(_, err)
        client_error = err
    end,
}, {
    tls = true,
    verify_tls = false,
}))

local deadline = selenite.util.now() + 5.0
while received == nil and client_error == nil and selenite.util.now() < deadline do
    selenite.runtime()
end

client:close()

local verified_error = nil
local verified_client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("verified")
    end,
    on_error = function(_, err)
        verified_error = err
    end,
}, {
    tls = true,
    verify_tls = true,
    ca_pem = cert,
    server_name = "wrong.localhost",
}))
deadline = selenite.util.now() + 5.0
while verified_error == nil and selenite.util.now() < deadline do
    selenite.runtime()
end
assert(verified_error ~= nil and verified_error.code == "tls_error", "wrong hostname should fail tls verification")
verified_client:close()

local verified_received = nil
local verified_ok_error = nil
local verified_ok_client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
    on_connect = function(self)
        self:send("verified")
    end,
    on_data = function(self, chunk)
        verified_received = chunk
        self:close()
    end,
    on_error = function(_, err)
        verified_ok_error = err
    end,
}, {
    tls = true,
    verify_tls = true,
    ca_pem = cert,
    server_name = "localhost",
}))
deadline = selenite.util.now() + 5.0
while verified_received == nil and verified_ok_error == nil and selenite.util.now() < deadline do
    selenite.runtime()
end
assert(verified_ok_error == nil, "verified client error: " .. tostring(verified_ok_error and verified_ok_error.message))
assert(verified_received == "echo:verified", "verified payload mismatch: " .. tostring(verified_received))
verified_ok_client:close()

listener:close()
while selenite.runtime().handles > 0 and selenite.util.now() < deadline + 1.0 do
    selenite.runtime()
end

if server_error ~= nil and server_error.code ~= "socket_error" then
    error("server error: " .. tostring(server_error.code) .. " " .. tostring(server_error.message))
end
if client_error ~= nil then
    error("client error: " .. tostring(client_error.code) .. " " .. tostring(client_error.message))
end
assert(received == "echo:hello", "unexpected payload: " .. tostring(received))

print("E2E_TLS_ECHO_PASS")
