local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local http_finished = false
local stream_finished = false
local rpc_finished = false
local ws_message = nil

local http_server = assert(selenite.http.serve("127.0.0.1", 0, {}))
local http_base = "http://127.0.0.1:" .. tostring(http_server:port())
http_server:get("/hang", function(req, res)
    res:send("late")
end)

local ws_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    on_message = function(self, message, binary)
        if not binary then
            self:send("echo:" .. message)
        end
    end,
}))
local ws_url = "ws://127.0.0.1:" .. tostring(ws_server:port()) .. "/"

local rpc_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    methods = {
        ["slow"] = function()
            return true
        end,
    },
}))
assert(pump_until(function() return rpc_server:is_running() end, 3.0), "rpc server did not start")
local rpc_client = assert(selenite.rpc.client("http://127.0.0.1:" .. tostring(rpc_server:port()) .. "/rpc", { timeout_ms = 30000 }))

local http_request = selenite.http.get(http_base .. "/hang", function(res, err)
    http_finished = true
end)
assert(http_request ~= nil, "http request returned nil")

local stream_request = selenite.http.stream(http_base .. "/hang", function(chunk)
    stream_finished = true
end)
assert(stream_request ~= nil, "stream request returned nil")

local rpc_call = rpc_client:call("slow", {}, function(result, err)
    rpc_finished = true
end)
assert(rpc_call ~= nil, "rpc call returned nil")

local ws_client = selenite.ws.connect(ws_url, {
    on_message = function(self, message, binary)
        if not binary then
            ws_message = message
        end
    end,
})
assert(ws_client ~= nil, "ws client returned nil")

local raw_listener = selenite.raw.tcp_listen("127.0.0.1", 0, {})
assert(raw_listener ~= nil, "raw listener returned nil")
local raw_socket = selenite.raw.tcp_connect("127.0.0.1", http_server:port(), {})
assert(raw_socket ~= nil, "raw socket returned nil")

local mq_client = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(http_server:port()))
local nats_client = selenite.nats.connect("nats://127.0.0.1:" .. tostring(http_server:port()))

local rtc_peer = nil
if selenite.rtc and selenite.rtc.peer then
    rtc_peer = selenite.rtc.peer({ disable_auto_negotiation = true })
end

local self_cycle_socket = selenite.raw.tcp_connect("127.0.0.1", http_server:port(), {
    on_data = function()
        return self_cycle_socket
    end,
    on_close = function()
        return self_cycle_socket
    end,
})
assert(self_cycle_socket ~= nil, "self-cycling raw socket returned nil")

assert(not http_finished, "http request finished before shutdown")
assert(not stream_finished, "stream finished before shutdown")
assert(not rpc_finished, "rpc call finished before shutdown")
assert(ws_message == nil, "ws message arrived before shutdown")

print("E2E_SHUTDOWN_ARMED")
