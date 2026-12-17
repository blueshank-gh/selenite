local HOST = "127.0.0.1"
local PORT = 9000
local PAYLOAD = "hello selenite"

local server = selenite.raw.tcp_listen(HOST, PORT, {
    on_accept = function(self, socket)
        socket:on_data(function(conn, chunk)
            conn:send(chunk)
        end)
        socket:on_error(function(conn, err)
            print("server socket error:", err.code, err.message)
        end)
    end,
    on_error = function(self, err)
        print("server error:", err.code, err.message)
    end,
})
assert(server ~= nil, "tcp_listen returned nil")

-- Give the listener a moment to bind before the client connects.
selenite.util.sleep(0.05)

local echoed = nil
local client = selenite.raw.tcp_connect(HOST, PORT, {
    on_connect = function(self)
        self:send(PAYLOAD)
    end,
    on_data = function(self, chunk)
        echoed = chunk
    end,
    on_error = function(self, err)
        print("client error:", err.code, err.message)
    end,
})
assert(client ~= nil, "tcp_connect returned nil")

local deadline = selenite.util.now() + 5.0
while echoed == nil and selenite.util.now() < deadline do
    selenite.runtime()
    selenite.util.sleep(0.005)
end

assert(echoed == PAYLOAD, "echo mismatch: " .. tostring(echoed))
print("echo ok: " .. echoed)

client:close()
server:close()
for _ = 1, 20 do
    selenite.runtime()
    selenite.util.sleep(0.001)
end
