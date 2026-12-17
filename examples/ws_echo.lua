local done = false

local server = selenite.ws.listen("127.0.0.1", 8090, {
    on_message = function(self, message, binary)
        self:send(message, { binary = binary })
    end,
    on_error = function(self, err)
        print("server error: " .. tostring(err.code) .. " " .. tostring(err.message))
    end,
})
assert(server ~= nil, "selenite.ws.listen failed")

local url = "ws://127.0.0.1:" .. tostring(server:port()) .. "/echo"
local client = selenite.ws.connect(url, {
    on_open = function(self)
        self:send("hello")
    end,
    on_message = function(self, message)
        print("echo: " .. message)
        done = true
    end,
    on_error = function(self, err)
        print("client error: " .. tostring(err.code) .. " " .. tostring(err.message))
        done = true
    end,
})
assert(client ~= nil, "selenite.ws.connect failed")

while not done do
    selenite.runtime()
    selenite.util.sleep(0.01)
end

client:close()
server:close()
for _ = 1, 20 do
    selenite.runtime()
    selenite.util.sleep(0.002)
end
