local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local count = 200
local received = {}
local errors = {}
local elapsed = 0.0
local opened = false

local server = assert(selenite.ws.listen("127.0.0.1", 0, {
    send_queue_capacity = 512,
    on_message = function(self, message)
        assert(self:send("ack:" .. message) == true, "server send failed")
    end,
    on_error = function(_, err)
        errors[#errors + 1] = "server: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}))
assert(server ~= nil, "selenite.ws.listen returned nil")

local url = "ws://127.0.0.1:" .. tostring(server:port()) .. "/order"
local client = assert(selenite.ws.connect(url, {
    send_queue_capacity = 512,
    on_open = function(self)
        opened = true
        local start = selenite.util.now()
        for i = 1, count do
            local ok, err = self:send("m" .. tostring(i))
            if ok ~= true then
                errors[#errors + 1] = "send " .. tostring(i) .. ": " .. tostring(err)
            end
        end
        elapsed = selenite.util.now() - start
    end,
    on_message = function(_, message)
        received[#received + 1] = message
    end,
    on_error = function(_, err)
        errors[#errors + 1] = "client: " .. tostring(err.code) .. " " .. tostring(err.message)
    end,
}))
assert(client ~= nil, "selenite.ws.connect returned nil")

assert(pump_until(function() return #received >= count or #errors > 0 end, 10.0), "websocket ordering timed out")
assert(#errors == 0, "websocket errors: " .. table.concat(errors, "; "))
assert(opened, "client did not open")
assert(elapsed < 0.5, "websocket sends blocked for " .. tostring(elapsed) .. " seconds")
assert(#received == count, "received count: " .. tostring(#received))
for i = 1, count do
    assert(received[i] == "ack:m" .. tostring(i), "order mismatch at " .. tostring(i) .. ": " .. tostring(received[i]))
end
print("websocket send ordering ok: " .. tostring(count) .. " messages in " .. tostring(elapsed) .. "s")

client:close()
server:close()
pump_until(function() return false end, 0.2)

print("E2E_WS_ORDERING_OK")
