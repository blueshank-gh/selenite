local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local http_late = false
local rpc_late = false
local ws_late = false

local hang = assert(selenite.http.serve({
    port = 0,
    handler_timeout_ms = 500,
    on_request = function(req, res)
        if req.path == "/hang" or req.path == "/rpc-hang" then
            return
        end
        res:status(200)
        res:send("ok")
    end,
}))
local hang_base = "http://127.0.0.1:" .. tostring(hang:port())

local ws_server_socket = nil
local ws_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_open = function(self)
        ws_server_socket = self
    end,
    on_message = function() end,
}))
local ws_url = "ws://127.0.0.1:" .. tostring(ws_server:port()) .. "/"
local ws_client = assert(selenite.ws.connect(ws_url, {
    on_open = function() end,
    on_message = function()
        ws_late = true
    end,
}))
assert(pump_until(function() return ws_server_socket ~= nil and ws_client:is_open() end, 5.0), "shutdown ws did not open")

local http_request = assert(selenite.http.get(hang_base .. "/hang", function()
    http_late = true
end, {
    timeout_ms = 30,
    on_error = function()
        http_late = true
    end,
}))

local rpc_client = assert(selenite.rpc.client(hang_base .. "/rpc-hang", { timeout_ms = 30 }))
local rpc_call = assert(rpc_client:call("slow", {}))
rpc_call:on_response(function()
    rpc_late = true
end)
rpc_call:on_error(function()
    rpc_late = true
end)

local mq_client = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(hang:port()))
local nats_client = selenite.nats.connect("nats://127.0.0.1:" .. tostring(hang:port()))
local raw_client = selenite.raw.tcp_connect("127.0.0.1", hang:port(), {})

local rtc_peer = nil
if selenite.rtc and selenite.rtc.peer then
    rtc_peer = selenite.rtc.peer({ disable_auto_negotiation = true })
end

ws_server_socket:send("pending-ws-message")
selenite.util.sleep(0.15)

assert(not http_late, "http callback ran before shutdown")
assert(not rpc_late, "rpc callback ran before shutdown")
assert(not ws_late, "ws callback ran before shutdown")
local stats = selenite.runtime.stats()
assert(stats.queued > 0 and stats.completions > 0, "no pending events before shutdown")
print("E2E_SHUTDOWN_PENDING_ARMED")
