local function pump_for(seconds)
    local deadline = selenite.util.now() + seconds
    while selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
end

local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local http_a = assert(selenite.http.serve(48310, { on_request = function(_, res) res:send("ok") end }))
local http_b = assert(selenite.http.serve("127.0.0.1", 48310, { on_request = function(_, res) res:send("ok") end }))
assert(http_a == http_b, "duplicate HTTP server did not return the same userdata")
assert(tostring(http_a) == tostring(http_b), "duplicate HTTP server userdata differs")
http_a:get("/replaced", function(_, res) res:send("stale") end)
http_b:get("/replaced", function(_, res) res:send("fresh") end)
local route_response = nil
assert(selenite.http.get("http://127.0.0.1:48310/replaced", function(response) route_response = response end) ~= nil,
    "HTTP route replacement request returned nil")
assert(pump_until(function() return route_response ~= nil end, 5.0), "HTTP route replacement timed out")
assert(route_response.status == 200 and route_response.body == "fresh",
    "HTTP duplicate route did not replace handler: " .. tostring(route_response.body))
http_a:close()
local http_c = assert(selenite.http.serve("127.0.0.1", 48310, {}))
assert(http_c ~= http_a, "closed HTTP endpoint was reused")
http_c:close()

do
    local kept = assert(selenite.http.serve("127.0.0.1", 48316, {}))
    kept:get("/persist", function(_, res) res:send("persist") end)
end
collectgarbage("collect")
collectgarbage("collect")
selenite.runtime()
local recovered = assert(selenite.http.serve("127.0.0.1", 48316, {}))
local persist_response = nil
assert(selenite.http.get("http://127.0.0.1:48316/persist", function(response) persist_response = response end) ~= nil,
    "persistent endpoint request returned nil")
assert(pump_until(function() return persist_response ~= nil end, 5.0), "persistent endpoint request timed out")
assert(persist_response.status == 200 and persist_response.body == "persist",
    "persistent endpoint did not survive GC: " .. tostring(persist_response.body))
recovered:close()

local http_ephemeral_a = assert(selenite.http.serve({ port = 0 }))
local http_ephemeral_b = assert(selenite.http.serve({ port = 0 }))
assert(http_ephemeral_a ~= http_ephemeral_b, "ephemeral HTTP port was deduplicated")
assert(http_ephemeral_a:port() ~= http_ephemeral_b:port(), "ephemeral HTTP servers share a port")
http_ephemeral_a:close()
http_ephemeral_b:close()

local ws_a = assert(selenite.ws.listen("127.0.0.1", 48311, {}))
local ws_b = assert(selenite.ws.listen("127.0.0.1", 48311, {}))
assert(ws_a == ws_b, "duplicate WS server did not return the same userdata")
ws_a:close()
local ws_c = assert(selenite.ws.listen("127.0.0.1", 48311, {}))
assert(ws_c ~= ws_a, "closed WS endpoint was reused")
ws_c:close()

local rpc_a = assert(selenite.rpc.serve("127.0.0.1", 48312, { methods = {} }))
local rpc_b = assert(selenite.rpc.serve("127.0.0.1", 48312, { methods = {} }))
assert(rpc_a == rpc_b, "duplicate RPC server did not return the same userdata")
rpc_a:close()
local rpc_c = assert(selenite.rpc.serve("127.0.0.1", 48312, { methods = {} }))
assert(rpc_c ~= rpc_a, "closed RPC endpoint was reused")
rpc_c:close()

local tcp_a = assert(selenite.raw.tcp_listen("127.0.0.1", 48313, { on_accept = function() end }))
local tcp_b = assert(selenite.raw.tcp_listen("127.0.0.1", 48313, { on_accept = function() end }))
assert(tcp_a == tcp_b, "duplicate raw TCP listener did not return the same userdata")
pump_for(0.05)
tcp_a:close()
local tcp_c = assert(selenite.raw.tcp_listen("127.0.0.1", 48313, { on_accept = function() end }))
assert(tcp_c ~= tcp_a, "closed raw TCP endpoint was reused")
pump_for(0.05)
tcp_c:close()

local udp_a = assert(selenite.raw.udp_bind("127.0.0.1", 48314, { on_data = function() end }))
local udp_b = assert(selenite.raw.udp_bind("127.0.0.1", 48314, { on_data = function() end }))
assert(udp_a == udp_b, "duplicate raw UDP socket did not return the same userdata")
pump_for(0.05)
udp_a:close()
local udp_c = assert(selenite.raw.udp_bind("127.0.0.1", 48314, { on_data = function() end }))
assert(udp_c ~= udp_a, "closed raw UDP endpoint was reused")
pump_for(0.05)
udp_c:close()

local bind_error = nil
local failed_listener = assert(selenite.raw.tcp_listen("203.0.113.1", 48315, {
    on_accept = function() end,
    on_error = function(_, err) bind_error = err end,
}))
assert(pump_until(function() return bind_error ~= nil end, 5.0), "raw TCP bind failure did not report an error")
assert(bind_error.code == "bind_error", "raw TCP bind code: " .. tostring(bind_error.code))
failed_listener:close()

local retry_error = nil
local retried_listener = assert(selenite.raw.tcp_listen("203.0.113.1", 48315, {
    on_accept = function() end,
    on_error = function(_, err) retry_error = err end,
}))
assert(retried_listener ~= failed_listener, "failed raw TCP listener endpoint was not released")
assert(pump_until(function() return retry_error ~= nil end, 5.0), "retried raw TCP bind failure did not report an error")
assert(retry_error.code == "bind_error", "retried raw TCP bind code: " .. tostring(retry_error.code))
retried_listener:close()

print("endpoint cache ok")
