local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local runtime_errors = {}
selenite.runtime.on_error(function(err)
    runtime_errors[#runtime_errors + 1] = err
end)

local silent_sockets = {}
local silent_port = nil
local silent_listener = nil
for offset = 0, 50 do
    local candidate = 28150 + offset
    local bind_failed = false
    local listener = assert(selenite.raw.tcp_listen("127.0.0.1", candidate, {
        on_accept = function(_, socket)
            silent_sockets[#silent_sockets + 1] = socket
        end,
        on_error = function(_, err)
            if err ~= nil and err.code == "bind_error" then
                bind_failed = true
            end
        end,
    }))
    pump_until(function() return false end, 0.05)
    if not bind_failed then
        silent_listener = listener
        silent_port = candidate
        break
    end
    listener:close()
    selenite.runtime()
end
assert(silent_listener ~= nil and silent_port ~= nil, "could not bind http async silent listener")

local function http_get(url, options)
    local result = {}
    local function start()
        local request = selenite.http.get(url, function(response, err)
            result.response = response
            result.error = err
        end, options)
        assert(request ~= nil, "http get returned nil: " .. tostring(url))
        return request
    end
    result.request = start()
    return result
end

local target = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        res:status(200)
        res:send("target:" .. req.path)
    end,
}))
local target_url = "http://127.0.0.1:" .. tostring(target:port())

local main_order = {}
local disconnect_resumed = false
local main = assert(selenite.http.serve({
    port = 0,
    handler_timeout_ms = 3000,
    on_request = function(req, res)
        if req.path == "/await" then
            local request = selenite.http.get(target_url .. "/value")
            local response, err = request:await()
            if err then
                res:status(502)
                res:send("err")
                return
            end
            res:status(200)
            res:send("got:" .. response.body)
        elseif req.path == "/slow" then
            local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 400 })
            local response, err = request:await()
            main_order[#main_order + 1] = err and "slow-error" or "slow-ok"
            res:status(200)
            res:send("slow")
        elseif req.path == "/fast" then
            main_order[#main_order + 1] = "fast"
            res:status(200)
            res:send("fast")
        elseif req.path == "/stream" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:header("x-stream", "yes")
            res:write("one-")
            res:write("two-")
            res:finish("three")
        elseif req.path == "/drain" then
            res:status(200)
            res:header("content-type", "application/octet-stream")
            local chunk = string.rep("a", 65536)
            for _ = 1, 24 do
                while true do
                    local ok, err = res:write(chunk)
                    if ok then
                        break
                    end
                    if err == "queue_full" then
                        local drained, drain_err = res:drain()
                        assert(drained, tostring(drain_err))
                    else
                        error("write failed: " .. tostring(err))
                    end
                end
            end
            res:finish()
        elseif req.path == "/reentrant" then
            local value, err = selenite.util.await(function()
                return 1
            end)
            res:status(200)
            res:send(tostring(value) .. ":" .. tostring(err))
        elseif req.path == "/err" then
            error("secret-async-handler")
        elseif req.path == "/errstream" then
            res:header("content-type", "text/plain")
            res:write("partial")
            error("after-headers-error")
        elseif req.path == "/disconnect" then
            local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 600 })
            local _ = request:await()
            disconnect_resumed = true
            res:status(200)
            res:send("late")
        else
            res:status(404)
            res:send("missing")
        end
    end,
}))
local main_url = "http://127.0.0.1:" .. tostring(main:port())

local await_call = http_get(main_url .. "/await")
assert(pump_until(function() return await_call.response ~= nil or await_call.error ~= nil end, 5.0), "await handler timed out")
assert(await_call.error == nil, "await handler error")
assert(await_call.response.status == 200 and await_call.response.body == "got:target:/value",
    "await handler response: " .. tostring(await_call.response.body))
await_call.request:close()
print("http async await handler ok")

local slow_call = http_get(main_url .. "/slow")
pump_until(function() return #main_order > 0 end, 0.1)
local fast_call = http_get(main_url .. "/fast")
assert(pump_until(function()
    return fast_call.response ~= nil and slow_call.response ~= nil
end, 5.0), "concurrent handlers timed out")
assert(fast_call.error == nil and fast_call.response.body == "fast", "fast handler failed")
assert(slow_call.error == nil and slow_call.response.body == "slow", "slow handler failed")
assert(main_order[1] == "fast", "fast handler was blocked by slow handler: " .. tostring(main_order[1]))
fast_call.request:close()
slow_call.request:close()
print("http async concurrent handlers ok")

local stream_chunks = {}
local stream_result = { done = false }
local stream_request = selenite.http.stream(main_url .. "/stream", function(chunk)
    if chunk.body ~= "" then
        stream_chunks[#stream_chunks + 1] = chunk.body
    end
    if chunk.done then
        stream_result.done = true
        stream_result.status = chunk.status
        stream_result.headers = chunk.headers
    end
end)
assert(stream_request ~= nil, "stream request returned nil")
assert(pump_until(function() return stream_result.done end, 5.0), "stream response timed out")
assert(stream_result.status == 200, "stream status: " .. tostring(stream_result.status))
assert(stream_result.headers["x-stream"] == "yes", "stream header missing")
assert(table.concat(stream_chunks) == "one-two-three", "stream body: " .. table.concat(stream_chunks))
print("http server streaming ok")

local drain_call = http_get(main_url .. "/drain")
assert(pump_until(function() return drain_call.response ~= nil or drain_call.error ~= nil end, 10.0), "drain response timed out")
assert(drain_call.error == nil, "drain handler error")
assert(drain_call.response.status == 200, "drain status: " .. tostring(drain_call.response.status))
assert(#drain_call.response.body == 24 * 65536, "drain body size: " .. tostring(#drain_call.response.body))
drain_call.request:close()
print("http server backpressure drain ok")

local reentrant_call = http_get(main_url .. "/reentrant")
assert(pump_until(function() return reentrant_call.response ~= nil or reentrant_call.error ~= nil end, 5.0), "reentrant handler timed out")
assert(reentrant_call.error == nil, "reentrant handler error")
assert(reentrant_call.response.body == "nil:reentrant", "reentrant body: " .. tostring(reentrant_call.response.body))
reentrant_call.request:close()
print("http async handler reentrant guard ok")

local err_call = http_get(main_url .. "/err")
assert(pump_until(function() return err_call.response ~= nil or err_call.error ~= nil end, 5.0), "error handler timed out")
assert(err_call.error == nil, "error handler transport error")
assert(err_call.response.status == 500, "error handler status: " .. tostring(err_call.response.status))
assert(err_call.response.body == "internal server error", "error handler body: " .. tostring(err_call.response.body))
err_call.request:close()
local found_error = false
for _, err in ipairs(runtime_errors) do
    if err.source == "http handler" and tostring(err.message):find("secret-async-handler", 1, true) then
        found_error = true
    end
end
assert(found_error, "http handler error was not reported to runtime")
print("http async handler error mapping ok")

local errstream_received = ""
local errstream_closed = false
local errstream_socket = assert(selenite.raw.tcp_connect("127.0.0.1", main:port(), {
    on_connect = function(self)
        self:send("GET /errstream HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    end,
    on_data = function(_, chunk)
        errstream_received = errstream_received .. chunk
    end,
    on_close = function()
        errstream_closed = true
    end,
}))
assert(pump_until(function() return errstream_closed end, 5.0), "error after headers did not close")
assert(errstream_received:match("^HTTP/1%.1 500") == nil, "error after headers sent 500: " .. tostring(errstream_received))
errstream_socket:close()
print("http async error after headers ok")

local disconnect_received = ""
local disconnect_socket = assert(selenite.raw.tcp_connect("127.0.0.1", main:port(), {
    on_connect = function(self)
        self:send("GET /disconnect HTTP/1.1\r\nHost: x\r\n\r\n")
    end,
    on_data = function(_, chunk)
        disconnect_received = disconnect_received .. chunk
    end,
}))
pump_until(function() return false end, 0.1)
disconnect_socket:close()
pump_until(function() return false end, 0.9)
assert(not disconnect_resumed, "disconnected handler resumed after client close")
print("http disconnect cancellation ok")

local timeout_server = assert(selenite.http.serve({
    port = 0,
    handler_timeout_ms = 300,
    on_request = function(req, res)
        local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 5000 })
        local response, _ = request:await()
        if response then
            res:status(200)
            res:send("too-late")
        end
    end,
}))
local timeout_call = http_get("http://127.0.0.1:" .. tostring(timeout_server:port()) .. "/")
local timeout_started = selenite.util.now()
assert(pump_until(function() return timeout_call.response ~= nil or timeout_call.error ~= nil end, 5.0), "handler timeout timed out")
assert(timeout_call.error == nil, "handler timeout transport error")
assert(timeout_call.response.status == 504, "handler timeout status: " .. tostring(timeout_call.response.status))
assert(selenite.util.now() - timeout_started < 2.0, "handler timeout took too long")
timeout_call.request:close()
timeout_server:close()
print("http handler timeout ok")

local closing_server = assert(selenite.http.serve({
    port = 0,
    handler_timeout_ms = 5000,
    on_request = function(req, res)
        local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 3000 })
        local response = request:await()
        if response then
            res:send("late-close")
        end
    end,
}))
local closing_call = http_get("http://127.0.0.1:" .. tostring(closing_server:port()) .. "/")
pump_until(function() return false end, 0.1)
assert(closing_server:close() == true, "closing server close returned false")
assert(pump_until(function() return closing_call.response ~= nil or closing_call.error ~= nil end, 5.0), "closing server request never settled")
if closing_call.request then
    closing_call.request:close()
end
print("http close with suspended handler ok")

for _, socket in ipairs(silent_sockets) do
    socket:close()
end
silent_listener:close()
main:close()
target:close()
pump_until(function() return false end, 0.05)
selenite.runtime.on_error(nil)
print("E2E_HTTP_ASYNC_OK")
