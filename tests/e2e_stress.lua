local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local runtime_errors = {}
selenite.runtime.on_error(function(err)
    if err ~= nil and type(err.message) == "string" and string.find(err.message, "handler returned without sending a response", 1, true) then
        return
    end
    runtime_errors[#runtime_errors + 1] = err
end)

local http = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        if req.path == "/hang" then
            return
        end
        res:status(200)
        res:send("pong")
    end,
}))
local http_base = "http://127.0.0.1:" .. tostring(http:port())

local ws = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
}))
local ws_url = "ws://127.0.0.1:" .. tostring(ws:port()) .. "/"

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

local http_done = 0
for i = 1, 40 do
    local seen = nil
    local request = assert(selenite.http.get(http_base .. "/", function(response, err)
        seen = response or err
    end))
    assert(pump_until(function() return seen ~= nil end, 5.0), "http stress timeout " .. i)
    assert(seen.body == "pong", "http stress body " .. i)
    request:close()
    request = nil
    http_done = http_done + 1
    if i % 5 == 0 then
        collectgarbage("collect")
    end
    selenite.runtime()
end

local pending_dropped = 0
for i = 1, 12 do
    local late = false
    local request = assert(selenite.http.get(http_base .. "/hang", function()
        late = true
    end, { timeout_ms = 15 }))
    selenite.util.sleep(0.03)
    request:close()
    request = nil
    collectgarbage("collect")
    pump_until(function() return false end, 0.02)
    assert(not late, "http pending callback ran " .. i)
    pending_dropped = pending_dropped + 1
end

local ws_done = 0
for i = 1, 24 do
    local seen = nil
    local client = assert(selenite.ws.connect(ws_url, {
        on_open = function(self)
            self:send("msg-" .. tostring(i))
        end,
        on_message = function(_, message, binary)
            if not binary then
                seen = message
            end
        end,
    }))
    assert(pump_until(function() return seen ~= nil end, 5.0), "ws stress timeout " .. i)
    assert(seen == "echo:msg-" .. tostring(i), "ws stress body " .. i)
    client:close()
    client = nil
    ws_done = ws_done + 1
    if i % 4 == 0 then
        collectgarbage("collect")
    end
    selenite.runtime()
end

local rpc_done = 0
for i = 1, 16 do
    local value, err = selenite.util.await(function()
        local call = rpc_client:call("ping", {})
        return call:await()
    end, 5.0)
    assert(value == true, "rpc stress await " .. i .. ": " .. tostring(err and err.code))
    rpc_done = rpc_done + 1
end
for i = 1, 8 do
    local done = false
    local ok = false
    local call = assert(rpc_client:call("ping", {}))
    call:on_response(function(value)
        ok = value == true
        done = true
    end)
    call:on_error(function()
        done = true
    end)
    assert(pump_until(function() return done end, 5.0), "rpc stress callback timeout " .. i)
    assert(ok, "rpc stress callback result " .. i)
    call:close()
    call = nil
    rpc_done = rpc_done + 1
    if i % 4 == 0 then
        collectgarbage("collect")
    end
    selenite.runtime()
end

http:close()
ws:close()
rpc_client:close()
rpc:close()
collectgarbage("collect")
collectgarbage("collect")
assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0), "stress handles leaked: " .. tostring(selenite.runtime().handles))
assert(#runtime_errors == 0, "stress runtime errors: " .. tostring(#runtime_errors))
print("stress ok: http=" .. tostring(http_done) .. " ws=" .. tostring(ws_done) .. " rpc=" .. tostring(rpc_done) .. " dropped=" .. tostring(pending_dropped))
print("E2E_STRESS_OK")
