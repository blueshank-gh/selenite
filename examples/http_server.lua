local server = selenite.http.serve("127.0.0.1", 8080, {
    on_request = function(req, res)
        res:status(200)
        res:header("content-type", "text/plain")
        res:send(req.method .. " " .. req.path)
    end,
})
assert(server ~= nil, "selenite.http.serve failed")

server:get("/health", function(req, res)
    res:status(200)
    res:header("content-type", "application/json")
    res:send('{"ok":true}')
end)

print("listening on http://127.0.0.1:" .. tostring(server:port()))

while true do
    selenite.runtime()
    selenite.util.sleep(0.01)
end
