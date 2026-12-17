local server = assert(selenite.http.serve("127.0.0.1", 0, {}))
server:get("/ok", function(req, res)
    res:send("ok")
end)
local base = "http://127.0.0.1:" .. tostring(server:port())

selenite.http.get(base .. "/ok", function(response)
    error("boom-one")
end)

local captured = nil
local deadline = selenite.util.now() + 5.0
while captured == nil and selenite.util.now() < deadline do
    local _, errors = selenite.runtime()
    for _, err in ipairs(errors) do
        if err.message:find("boom%-one") ~= nil then
            captured = err
        end
    end
    selenite.util.sleep(0.005)
end
assert(captured ~= nil, "callback error was not returned")
assert(captured.source == "callback", "unexpected source: " .. tostring(captured.source))
assert(captured.message:find("boom%-one") ~= nil, "unexpected message: " .. tostring(captured.message))

selenite.http.get(base .. "/ok", function(response)
    error("boom-two")
end)

local handled = nil
assert(selenite.runtime.on_error(function(err)
    if err.message:find("boom%-two") ~= nil then
        handled = err
    end
end))

deadline = selenite.util.now() + 5.0
while handled == nil and selenite.util.now() < deadline do
    selenite.runtime()
    selenite.util.sleep(0.005)
end
assert(handled ~= nil, "on_error did not receive the callback error")
assert(selenite.runtime.on_error(nil), "clearing on_error failed")

local _, remaining = selenite.runtime()
assert(#remaining == 0, "errors were not cleared after delivery")

server:close()
print("E2E_ERRORS_OK")
