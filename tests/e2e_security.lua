local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function await_call(call, timeout)
    return selenite.util.await(function()
        local value, err = call:await()
        call:cancel()
        return value, err
    end, timeout)
end

local http = assert(selenite.http.serve({ port = 0 }))
assert(http:host() == "127.0.0.1", "http default host: " .. tostring(http:host()))
http:close()

local ws = assert(selenite.ws.listen({ port = 0 }))
assert(ws:host() == "127.0.0.1", "ws default host: " .. tostring(ws:host()))
ws:close()

local rpc = assert(selenite.rpc.serve({ port = 0, methods = {} }))
assert(rpc:host() == "127.0.0.1", "rpc default host: " .. tostring(rpc:host()))
rpc:close()

local remote = assert(selenite.http.serve({ port = 0, host = "0.0.0.0" }))
assert(remote:host() == "0.0.0.0", "explicit wildcard host: " .. tostring(remote:host()))
remote:close()
print("security loopback defaults ok")

local cap_server = assert(selenite.http.serve({
    port = 0,
    max_body_bytes = 64,
    on_request = function(_, res)
        res:status(200)
        res:send("ok")
    end,
}))
local cap_base = "http://127.0.0.1:" .. tostring(cap_server:port())
local cap_response = nil
local cap_error = nil
local cap_request = selenite.http.post(cap_base .. "/", function(response)
    cap_response = response
end, {
    body = string.rep("x", 1024),
    on_error = function(err)
        cap_error = err
    end,
})
assert(cap_request ~= nil, "body cap request returned nil")
assert(pump_until(function() return cap_response ~= nil or cap_error ~= nil end, 5.0), "body cap request timed out")
assert(cap_error == nil, "body cap transport error: " .. tostring(cap_error and cap_error.code))
assert(cap_response.status == 413, "body cap status: " .. tostring(cap_response.status))
cap_server:close()
print("http body cap ok")

local error_server = assert(selenite.http.serve({
    port = 0,
    on_request = function()
        error("secret-http-detail")
    end,
}))
local error_base = "http://127.0.0.1:" .. tostring(error_server:port())
local generic_response = nil
local generic_request = selenite.http.get(error_base .. "/", function(response)
    generic_response = response
end, {})
assert(generic_request ~= nil, "generic error request returned nil")
assert(pump_until(function() return generic_response ~= nil end, 5.0), "generic error request timed out")
assert(generic_response.status == 500, "generic error status: " .. tostring(generic_response.status))
assert(generic_response.body == "internal server error", "generic error body: " .. tostring(generic_response.body))
assert(not generic_response.body:find("secret-http-detail", 1, true), "generic error leaked detail")
error_server:close()

local dev_server = assert(selenite.http.serve({
    port = 0,
    expose_errors = true,
    on_request = function()
        error("dev-http-detail")
    end,
}))
local dev_base = "http://127.0.0.1:" .. tostring(dev_server:port())
local dev_response = nil
local dev_request = selenite.http.get(dev_base .. "/", function(response)
    dev_response = response
end, {})
assert(dev_request ~= nil, "dev error request returned nil")
assert(pump_until(function() return dev_response ~= nil end, 5.0), "dev error request timed out")
assert(dev_response.body:find("dev-http-detail", 1, true) ~= nil, "expose_errors did not include detail")
dev_server:close()
print("http error exposure ok")

local large_server = assert(selenite.http.serve({
    port = 0,
    on_request = function(_, res)
        res:status(200)
        res:send(string.rep("y", 4096))
    end,
}))
local large_base = "http://127.0.0.1:" .. tostring(large_server:port())
local large_error = nil
local large_request = selenite.http.get(large_base .. "/", function()
end, {
    max_response_bytes = 64,
    on_error = function(err)
        large_error = err
    end,
})
assert(large_request ~= nil, "response cap request returned nil")
assert(pump_until(function() return large_error ~= nil end, 5.0), "response cap request timed out")
assert(large_error.code == "response_too_large", "response cap code: " .. tostring(large_error.code))
large_server:close()
print("http response cap ok")

local silent_connections = {}
local silent_port = 47951
local silent_listener = assert(selenite.raw.tcp_listen("127.0.0.1", silent_port, {
    on_accept = function(_, socket)
        silent_connections[#silent_connections + 1] = socket
    end,
    on_error = function() end,
}))
selenite.util.sleep(0.05)
local timeout_error = nil
local timeout_started = selenite.util.now()
local timeout_request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", function()
end, {
    timeout_ms = 250,
    on_error = function(err)
        timeout_error = err
    end,
})
assert(timeout_request ~= nil, "timeout request returned nil")
assert(pump_until(function() return timeout_error ~= nil end, 3.0), "silent server did not time out")
assert(timeout_error.code == "timeout", "idle timeout code: " .. tostring(timeout_error.code))
assert(selenite.util.now() - timeout_started < 2.0, "idle timeout took too long")
for _, socket in ipairs(silent_connections) do
    socket:close()
end
silent_listener:close()
print("http idle timeout ok")

local rpc_cap = assert(selenite.rpc.serve({
    port = 0,
    path = "/rpc",
    max_body_bytes = 64,
    methods = {},
}))
local rpc_cap_base = "http://127.0.0.1:" .. tostring(rpc_cap:port()) .. "/rpc"
local rpc_cap_response = nil
local rpc_cap_request = selenite.http.post(rpc_cap_base, function(response)
    rpc_cap_response = response
end, { body = string.rep("z", 1024), headers = { ["content-type"] = "application/json" } })
assert(rpc_cap_request ~= nil, "rpc body cap request returned nil")
assert(pump_until(function() return rpc_cap_response ~= nil end, 5.0), "rpc body cap request timed out")
assert(rpc_cap_response.status == 413, "rpc body cap status: " .. tostring(rpc_cap_response.status))
rpc_cap:close()
print("rpc body cap ok")

local rpc_error_server = assert(selenite.rpc.serve({
    port = 0,
    path = "/rpc",
    methods = {
        boom = function()
            error("secret-rpc-detail")
        end,
        big = function()
            return string.rep("q", 4096)
        end,
    },
}))
local rpc_error_base = "http://127.0.0.1:" .. tostring(rpc_error_server:port()) .. "/rpc"
local rpc_error_client = assert(selenite.rpc.client(rpc_error_base, { timeout_ms = 5000 }))
local rpc_value, rpc_err = await_call(rpc_error_client:call("boom", {}), 5.0)
assert(rpc_value == nil, "rpc error returned a value")
assert(type(rpc_err) == "table" and rpc_err.code == -32603, "rpc generic error code: " .. tostring(rpc_err and rpc_err.code))
assert(rpc_err.message == "internal error", "rpc generic message: " .. tostring(rpc_err.message))
assert(rpc_err.data == nil, "rpc generic error leaked data")
assert(not rpc_err.message:find("secret-rpc-detail", 1, true), "rpc generic error leaked detail")

local rpc_dev_client = assert(selenite.rpc.client(rpc_error_base, { timeout_ms = 5000 }))
local dev_rpc_value, dev_rpc_err = await_call(rpc_dev_client:call("boom", {}), 5.0)
assert(dev_rpc_value == nil and type(dev_rpc_err) == "table", "rpc expose call failed")
rpc_dev_client:close()

local rpc_expose_server = assert(selenite.rpc.serve({
    port = 0,
    path = "/rpc",
    expose_errors = true,
    methods = {
        boom = function()
            error("dev-rpc-detail")
        end,
    },
}))
local rpc_expose_base = "http://127.0.0.1:" .. tostring(rpc_expose_server:port()) .. "/rpc"
local rpc_expose_client = assert(selenite.rpc.client(rpc_expose_base, { timeout_ms = 5000 }))
local expose_value, expose_err = await_call(rpc_expose_client:call("boom", {}), 5.0)
assert(expose_value == nil and type(expose_err) == "table", "rpc expose error missing")
assert(type(expose_err.data) == "string" and expose_err.data:find("dev-rpc-detail", 1, true) ~= nil, "rpc expose detail missing")
rpc_expose_client:close()
rpc_expose_server:close()

local rpc_big_client = assert(selenite.rpc.client(rpc_error_base, { timeout_ms = 5000, max_response_bytes = 64 }))
local rpc_big_value, rpc_big_err = await_call(rpc_big_client:call("big", {}), 5.0)
assert(rpc_big_value == nil and type(rpc_big_err) == "table", "rpc response cap missing error")
assert(rpc_big_err.cause == "response_too_large", "rpc response cap cause: " .. tostring(rpc_big_err.cause))
rpc_big_client:close()
rpc_error_server:close()
print("rpc error exposure and response cap ok")

local nats_port = 47940
local nats_errors = {}
local nats_listener = assert(selenite.raw.tcp_listen("127.0.0.1", nats_port, {
    on_accept = function(_, socket)
        socket:send('INFO {"max_payload":16}\r\n')
        socket:send("MSG test 1 1024\r\n")
    end,
    on_error = function() end,
}))
selenite.util.sleep(0.05)
local nats_client = assert(selenite.nats.connect("nats://127.0.0.1:" .. tostring(nats_port), {
    on_error = function(_, err)
        nats_errors[#nats_errors + 1] = err
    end,
}))
assert(pump_until(function() return #nats_errors > 0 end, 5.0), "nats oversized frame was not rejected")
assert(nats_errors[1].code == "protocol_error", "nats oversized code: " .. tostring(nats_errors[1].code))
nats_client:close()
nats_listener:close()
print("nats oversized frame ok")

local nats_header_port = 47942
local header_buffer = ""
local header_listener = assert(selenite.raw.tcp_listen("127.0.0.1", nats_header_port, {
    on_accept = function(_, socket)
        socket:send('INFO {"max_payload":1048576}\r\n')
        socket:on_data(function(_, chunk)
            header_buffer = header_buffer .. chunk
            if header_buffer:find("CONNECT ", 1, true) then
                header_buffer = ""
                socket:send("PONG\r\n")
            elseif header_buffer:find("PING\r\n", 1, true) then
                header_buffer = ""
                socket:send("PONG\r\n")
            end
        end)
    end,
    on_error = function() end,
}))
selenite.util.sleep(0.05)
local header_connected = false
local header_client = assert(selenite.nats.connect("nats://127.0.0.1:" .. tostring(nats_header_port), {
    on_connect = function()
        header_connected = true
    end,
    on_error = function() end,
}))
assert(pump_until(function() return header_connected end, 5.0), "nats header client did not connect")
local header_bad, header_bad_err = header_client:publish("test.headers", "payload", {
    headers = { bad = "value\r\nInjected: 1" },
})
assert(header_bad == nil and header_bad_err == "invalid_argument", "nats header CRLF was accepted")
local name_bad, name_bad_err = header_client:publish("test.headers", "payload", {
    headers = { ["bad:name"] = "value" },
})
assert(name_bad == nil and name_bad_err == "invalid_argument", "nats header name was accepted")
assert(header_client:publish("test.headers", "payload", { headers = { good = "value" } }) == true, "nats valid header rejected")
header_client:close()
header_listener:close()
print("nats header validation ok")

local mq_port = 47943
local mq_listener = assert(selenite.raw.tcp_listen("127.0.0.1", mq_port, {
    on_accept = function(_, socket)
        socket:send("\32\2\0\0")
    end,
    on_error = function() end,
}))
selenite.util.sleep(0.05)
local mq_connected = false
local mq_errors = {}
local mq_client = assert(selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(mq_port), {
    on_connect = function()
        mq_connected = true
    end,
    on_error = function(_, err)
        mq_errors[#mq_errors + 1] = err
    end,
}))
assert(pump_until(function() return mq_connected end, 5.0), "mq client did not connect")
local bad_filter, bad_filter_err = mq_client:subscribe("a/#/b", {})
assert(bad_filter == nil and bad_filter_err == "invalid_argument", "mqtt malformed filter accepted")
local bad_topic, bad_topic_err = mq_client:publish("a/#", "x")
assert(bad_topic == nil and bad_topic_err == "invalid_argument", "mqtt wildcard publish accepted")
local valid_sub = mq_client:subscribe("a/+/b", {})
assert(valid_sub ~= nil, "mqtt valid filter rejected")
assert(#mq_errors == 0, "mqtt validation errors: " .. tostring(mq_errors[1] and mq_errors[1].code))
mq_client:close()
mq_listener:close()
print("mqtt topic validation ok")

local mq_big_port = 47944
local mq_big_connected = false
local mq_big_accepted = nil
local mq_big_errors = {}
local mq_big_listener = assert(selenite.raw.tcp_listen("127.0.0.1", mq_big_port, {
    on_accept = function(_, socket)
        mq_big_accepted = socket
        socket:send("\32\2\0\0")
    end,
    on_error = function() end,
}))
selenite.util.sleep(0.05)
local mq_big_client = assert(selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(mq_big_port), {
    max_packet_bytes = 64,
    on_connect = function()
        mq_big_connected = true
    end,
    on_error = function(_, err)
        mq_big_errors[#mq_big_errors + 1] = err
    end,
}))
assert(pump_until(function() return mq_big_connected and mq_big_accepted ~= nil end, 5.0), "mqtt oversized client did not connect")
assert(mq_big_accepted:send("\48\128\1") == true, "mqtt oversized payload send failed")
assert(pump_until(function() return #mq_big_errors > 0 end, 5.0), "mqtt oversized packet was not rejected")
assert(mq_big_errors[1].code == "protocol_error", "mqtt oversized code: " .. tostring(mq_big_errors[1].code))
mq_big_client:close()
mq_big_accepted:close()
mq_big_listener:close()
print("mqtt oversized packet ok")

print("E2E_SECURITY_OK")
