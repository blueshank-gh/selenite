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
