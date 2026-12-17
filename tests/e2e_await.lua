local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local server = selenite.http.serve("127.0.0.1", 0, {
    on_request = function(req, res)
        if req.path == "/await" then
            res:status(200)
            res:header("x-await", "yes")
            res:send("await-ok")
        elseif req.path == "/reentrant" then
            local first, second = selenite.util.await(function()
                return true
            end, 1.0)
            res:status(200)
            res:send(tostring(first) .. ":" .. tostring(second))
        else
            res:status(404)
            res:send("not found")
        end
    end,
})
assert(server ~= nil, "selenite.http.serve returned nil")

local base = "http://127.0.0.1:" .. tostring(server:port())

local first, second = selenite.util.await(function()
    local request_one = selenite.http.get(base .. "/await")
    local response_one = request_one:await()
    request_one:close()

    local request_two = selenite.http.get(base .. "/await")
    local response_two = request_two:await()
    request_two:close()

    return response_one, response_two
end, 5.0)

assert(first ~= nil, "first await returned nil")
assert(first.status == 200, "first await status: " .. tostring(first.status))
assert(first.body == "await-ok", "first await body: " .. tostring(first.body))
assert(first.headers["x-await"] == "yes", "first await header: " .. tostring(first.headers["x-await"]))
assert(second ~= nil and second.body == "await-ok", "second await body")
print("await coroutine ok: " .. first.body)

local notified = nil
local retained_request = selenite.http.get(base .. "/await", function(response)
    notified = response
end)
assert(retained_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return notified ~= nil end, 5.0), "retained completion timed out")

local retained = selenite.util.await(function()
    return retained_request:await()
end, 5.0)
assert(retained ~= nil, "await after completion returned nil")
assert(retained.body == "await-ok", "await after completion body: " .. tostring(retained.body))
retained_request:close()
print("await retained result ok: " .. retained.body)

local error_first, error_message, error_traceback = selenite.util.await(function()
    error("boom")
end, 2.0)
assert(error_first == nil, "coroutine error should return nil")
assert(type(error_message) == "string" and error_message:find("boom") ~= nil, "coroutine error message")
assert(type(error_traceback) == "string", "coroutine error traceback")
print("await error propagation ok")

local reentrant = nil
local reentrant_request = selenite.http.get(base .. "/reentrant", function(response)
    reentrant = response
end)
assert(reentrant_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return reentrant ~= nil end, 5.0), "reentrant request timed out")
assert(reentrant.body == "nil:reentrant", "reentrant body: " .. tostring(reentrant.body))
reentrant_request:close()
print("await reentrant guard ok: " .. reentrant.body)

server:close()
pump_until(function() return false end, 0.1)

print("E2E_AWAIT_OK")
