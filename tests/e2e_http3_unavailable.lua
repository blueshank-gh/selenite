local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local unavailable, unavailable_error = selenite.http.serve({
    port = 0,
    http3 = true,
})
assert(unavailable == nil, "http3 server started without implementation")
assert(unavailable_error == "http3_unavailable", "http3 error: " .. tostring(unavailable_error))
print("http3 unavailable option ok")

local explicit_false = assert(selenite.http.serve({
    port = 0,
    http3 = false,
    alt_svc = false,
}))
explicit_false:get("/check", function(_, res)
    res:status(200)
    res:send("ok")
end)
local result = {}
local request = selenite.http.get("http://127.0.0.1:" .. tostring(explicit_false:port()) .. "/check",
    function(response, err)
        result.response = response
        result.error = err
    end)
assert(request ~= nil, "http request returned nil")
assert(pump_until(function() return result.response ~= nil or result.error ~= nil end, 5.0),
    "http request timed out")
assert(result.error == nil, "http request error")
assert(result.response.status == 200 and result.response.body == "ok", "http response")
assert(result.response.headers["alt-svc"] == nil, "alt-svc emitted without http3")
request:close()
explicit_false:close()
pump_until(function() return false end, 0.05)
print("E2E_HTTP3_UNAVAILABLE_OK")
