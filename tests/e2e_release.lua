local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local http = assert(selenite.http.serve("127.0.0.1", 0, {}))
http:get("/ok", function(req, res)
    res:send("ok")
end)
local base = "http://127.0.0.1:" .. tostring(http:port())

local rpc = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    methods = {
        ["ping"] = function()
            return true
        end,
    },
}))
assert(pump_until(function() return rpc:is_running() end, 3.0), "rpc server did not start")
local rpc_client = assert(selenite.rpc.client("http://127.0.0.1:" .. tostring(rpc:port()) .. "/rpc", { timeout_ms = 5000 }))

local baseline = selenite.runtime().handles

for i = 1, 8 do
    local response, err = selenite.util.await(function()
        local request = selenite.http.get(base .. "/ok")
        return request:await()
    end, 5.0)
    assert(response ~= nil and response.body == "ok", "http await " .. i .. ": " .. tostring(err and err.code))
end
assert(selenite.runtime().handles == baseline, "http await leaked handles: " .. selenite.runtime().handles .. " baseline " .. baseline)

local completed = 0
local callback_requests = {}
for i = 1, 8 do
    callback_requests[i] = selenite.http.get(base .. "/ok", function(response, err)
        if response ~= nil and response.body == "ok" then
            completed = completed + 1
        end
    end)
end
assert(pump_until(function() return completed == 8 end, 5.0), "http callbacks did not complete")
callback_requests = nil
assert(selenite.runtime().handles == baseline, "http callback leaked handles: " .. selenite.runtime().handles .. " baseline " .. baseline)

local streams_done = 0
local stream_requests = {}
for i = 1, 4 do
    stream_requests[i] = selenite.http.stream(base .. "/ok", function(update)
        if update.done then
            streams_done = streams_done + 1
        end
    end)
end
assert(pump_until(function() return streams_done == 4 end, 5.0), "http streams did not finish")
stream_requests = nil
assert(selenite.runtime().handles == baseline, "http stream leaked handles: " .. selenite.runtime().handles .. " baseline " .. baseline)

for i = 1, 8 do
    local value, err = selenite.util.await(function()
        local call = rpc_client:call("ping", {})
        return call:await()
    end, 5.0)
    assert(value == true, "rpc await " .. i .. ": " .. tostring(err and err.code))
end
assert(selenite.runtime().handles == baseline, "rpc await leaked handles: " .. selenite.runtime().handles .. " baseline " .. baseline)

http:close()
rpc_client:close()
rpc:close()
assert(pump_until(function() return selenite.runtime().handles == 0 end, 3.0), "handles after close: " .. selenite.runtime().handles)

print("E2E_RELEASE_OK")
