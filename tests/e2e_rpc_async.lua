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

local function clear_errors()
    runtime_errors = {}
end

local function find_error(source, fragment)
    for _, err in ipairs(runtime_errors) do
        if err.source == source and tostring(err.message):find(fragment, 1, true) then
            return true
        end
    end
    return false
end

local function await_call(call, timeout)
    return selenite.util.await(function()
        local value, err = call:await()
        return value, err
    end, timeout or 5.0)
end

local function raw_post(url, body)
    local result = {}
    local request = selenite.http.post(url, function(response)
        result.response = response
    end, {
        headers = { ["content-type"] = "application/json" },
        body = body,
        on_error = function(err)
            result.error = err
        end,
    })
    assert(request ~= nil, "raw post returned nil")
    assert(pump_until(function() return result.response ~= nil or result.error ~= nil end, 5.0), "raw post timed out")
    request:close()
    return result
end

local target = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        res:status(200)
        res:header("content-type", "text/plain")
        res:send("http:" .. req.path)
    end,
}))
local target_url = "http://127.0.0.1:" .. tostring(target:port())

local order_log = {}
local note_async_count = 0

local server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    methods = {
        ["sync.add"] = function(params)
            return params[1] + params[2]
        end,
        ["async.http"] = function(params)
            local request = selenite.http.get(target_url .. "/" .. tostring(params.path))
            local response, err = request:await()
            if err then
                return nil, { code = "rpc_server_error", message = "upstream failed", data = err }
            end
            return { status = response.status, body = response.body }
        end,
        ["async.promise"] = function(params)
            local promise = selenite.util.promise(function()
                return "promise:" .. tostring(params.value)
            end)
            local value = promise:await()
            return value
        end,
        ["async.promise_error"] = function(params)
            local promise = selenite.util.promise(function()
                return nil, "promise-rejected:" .. tostring(params.value)
            end)
            local value, err = promise:await()
            if value == nil then
                return nil, { code = "rpc_server_error", message = "promise failed", data = { cause = err } }
            end
            return value
        end,
        ["async.error"] = function(params)
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            return nil, {
                code = "rpc_invalid_params",
                message = "bad async params",
                data = { field = params.field },
            }
        end,
        ["async.string_error"] = function()
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            return nil, "async string failure"
        end,
        ["async.nonserializable"] = function()
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            return function()
            end
        end,
        ["throw.before"] = function()
            error("throw-before-await")
        end,
        ["throw.after"] = function()
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            error("throw-after-await")
        end,
        ["order.sync"] = function(params)
            order_log[#order_log + 1] = "sync:" .. tostring(params.tag)
            return "s" .. tostring(params.tag)
        end,
        ["order.async"] = function(params)
            order_log[#order_log + 1] = "start:" .. tostring(params.tag)
            local promise = selenite.util.promise(function()
                return params.tag
            end)
            local tag = promise:await()
            order_log[#order_log + 1] = "end:" .. tostring(tag)
            return "a" .. tostring(tag)
        end,
        ["order.error"] = function(params)
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            order_log[#order_log + 1] = "error:" .. tostring(params.tag)
            return nil, { code = "rpc_invalid_params", message = "batch item error" }
        end,
        ["note.async"] = function(params)
            local promise = selenite.util.promise(function()
                return params.value or 0
            end)
            local value = promise:await()
            note_async_count = note_async_count + value
            return true
        end,
    },
}))
assert(pump_until(function() return server:is_running() end, 2.0), "rpc server did not start")
local base = "http://127.0.0.1:" .. tostring(server:port()) .. "/rpc"
local client = assert(selenite.rpc.client(base, { timeout_ms = 5000 }))

local sync_value, sync_err = await_call(client:call("sync.add", { 2, 3 }))
assert(sync_err == nil and sync_value == 5, "sync method result: " .. tostring(sync_value) .. " " .. tostring(sync_err and sync_err.message))
print("rpc async sync method ok")

local http_value, http_err = await_call(client:call("async.http", { path = "orders/7" }))
assert(http_err == nil, "async http error: " .. tostring(http_err and http_err.message))
assert(type(http_value) == "table" and http_value.status == 200, "async http status")
assert(http_value.body == "http:/orders/7", "async http body: " .. tostring(http_value.body))
print("rpc async http await ok")

local promise_value, promise_err = await_call(client:call("async.promise", { value = "x" }))
assert(promise_err == nil and promise_value == "promise:x", "async promise result: " .. tostring(promise_value))
print("rpc async promise await ok")

local promise_error_value, promise_error = await_call(client:call("async.promise_error", { value = "x" }))
assert(promise_error_value == nil and type(promise_error) == "table", "async promise error missing")
assert(promise_error.code == -32000, "async promise error code: " .. tostring(promise_error.code))
assert(promise_error.message == "promise failed", "async promise error message: " .. tostring(promise_error.message))
assert(type(promise_error.data) == "table" and promise_error.data.cause == "promise-rejected:x",
    "async promise error data: " .. tostring(promise_error.data and promise_error.data.cause))
print("rpc async promise error await ok")

local error_value, error_table = await_call(client:call("async.error", { field = "name" }))
assert(error_value == nil and type(error_table) == "table", "async nil, err result missing")
assert(error_table.code == -32602, "async nil, err code: " .. tostring(error_table.code))
assert(error_table.message == "bad async params", "async nil, err message: " .. tostring(error_table.message))
assert(type(error_table.data) == "table" and error_table.data.field == "name", "async nil, err data missing")
print("rpc async nil err mapping ok")

local string_error_value, string_error = await_call(client:call("async.string_error", {}))
assert(string_error_value == nil and type(string_error) == "table", "async string error missing")
assert(string_error.code == -32603, "async string error code: " .. tostring(string_error.code))
assert(string_error.message == "async string failure", "async string error message: " .. tostring(string_error.message))
print("rpc async string error mapping ok")

local bad_value, bad_error = await_call(client:call("async.nonserializable", {}))
assert(bad_value == nil and type(bad_error) == "table", "async non-serializable result error missing")
assert(bad_error.code == -32603 and bad_error.message == "internal error", "async non-serializable mapping: " .. tostring(bad_error.message))
assert(bad_error.data == nil, "async non-serializable result leaked data")
print("rpc async non-serializable result ok")

clear_errors()
local before_value, before_error = await_call(client:call("throw.before", {}))
assert(before_value == nil and type(before_error) == "table", "throw before await error missing")
assert(before_error.code == -32603 and before_error.message == "internal error", "throw before await mapping")
assert(pump_until(function() return find_error("rpc handler", "throw-before-await") end, 1.0),
    "throw before await was not reported to runtime")
print("rpc async throw before await ok")

clear_errors()
local after_value, after_error = await_call(client:call("throw.after", {}))
assert(after_value == nil and type(after_error) == "table", "throw after await error missing")
assert(after_error.code == -32603 and after_error.message == "internal error", "throw after await mapping")
assert(pump_until(function() return find_error("rpc handler", "throw-after-await") end, 1.0),
    "throw after await was not reported to runtime")
print("rpc async throw after await ok")

local expose_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    expose_errors = true,
    methods = {
        ["throw.async"] = function()
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            error("async-expose-detail")
        end,
        ["bad.async"] = function()
            local promise = selenite.util.promise(function()
                return true
            end)
            promise:await()
            return function()
            end
        end,
    },
}))
local expose_base = "http://127.0.0.1:" .. tostring(expose_server:port()) .. "/rpc"
local expose_client = assert(selenite.rpc.client(expose_base, { timeout_ms = 5000 }))
clear_errors()
local expose_value, expose_error = await_call(expose_client:call("throw.async", {}))
assert(expose_value == nil and type(expose_error) == "table", "exposed async throw error missing")
assert(expose_error.code == -32603 and type(expose_error.data) == "string", "exposed async throw data missing")
assert(expose_error.data:find("async-expose-detail", 1, true) ~= nil, "exposed async throw detail missing")
assert(pump_until(function() return find_error("rpc handler", "async-expose-detail") end, 1.0),
    "exposed async throw was not reported to runtime")
local exposed_bad_value, exposed_bad_error = await_call(expose_client:call("bad.async", {}))
assert(exposed_bad_value == nil and type(exposed_bad_error) == "table", "exposed bad result error missing")
assert(exposed_bad_error.code == -32603, "exposed bad result code: " .. tostring(exposed_bad_error.code))
assert(exposed_bad_error.message == "result is not serializable", "exposed bad result message: " .. tostring(exposed_bad_error.message))
assert(type(exposed_bad_error.data) == "string", "exposed bad result detail missing")
expose_client:close()
expose_server:close()
print("rpc async expose_errors ok")

local before_note = note_async_count
local notification = raw_post(base, '{"jsonrpc":"2.0","method":"note.async","params":{"value":4}}')
assert(notification.error == nil, "async notification transport error")
assert(notification.response.status == 204, "async notification status: " .. tostring(notification.response.status))
assert(notification.response.body == "", "async notification body: " .. tostring(notification.response.body))
assert(note_async_count == before_note + 4, "async notification did not settle before response")
print("rpc async notification ok")

order_log = {}
local before_batch_note = note_async_count
local note_batch = raw_post(base,
    '[{"jsonrpc":"2.0","method":"note.async","params":{"value":6}},{"jsonrpc":"2.0","method":"order.async","params":{"tag":"bn"}}]')
assert(note_batch.error == nil, "notification batch transport error")
assert(note_batch.response.status == 204, "notification batch status: " .. tostring(note_batch.response.status))
assert(note_batch.response.body == "", "notification batch body: " .. tostring(note_batch.response.body))
assert(note_async_count == before_batch_note + 6, "notification batch did not settle before 204")
assert(#order_log == 2 and order_log[1] == "start:bn" and order_log[2] == "end:bn",
    "notification batch ordering: " .. table.concat(order_log, ","))
print("rpc async notification-only batch ok")

order_log = {}
local mixed_batch = raw_post(base, "[" .. table.concat({
    '{"jsonrpc":"2.0","id":"b1","method":"order.sync","params":{"tag":"1"}}',
    '{"jsonrpc":"2.0","id":"b2","method":"order.async","params":{"tag":"2"}}',
    '{"jsonrpc":"2.0","method":"order.async","params":{"tag":"note"}}',
    '{"jsonrpc":"2.0","id":"b3","method":"order.error","params":{"tag":"3"}}',
    '{"jsonrpc":"2.0","id":"b4","method":"order.sync","params":{"tag":"4"}}',
    '{"jsonrpc":"2.0","id":"b5","method":"missing.method","params":{}}',
    '{"jsonrpc":"2.0","id":"b6"}',
    '42',
}, ",") .. "]")
assert(mixed_batch.error == nil, "mixed batch transport error")
assert(mixed_batch.response.status == 200, "mixed batch status: " .. tostring(mixed_batch.response.status))
local mixed_items = selenite.codecs.json.decode(mixed_batch.response.body)
assert(type(mixed_items) == "table" and #mixed_items == 7, "mixed batch response count: " .. tostring(mixed_items and #mixed_items))
assert(mixed_items[1].id == "b1" and mixed_items[1].result == "s1", "mixed batch item 1")
assert(mixed_items[2].id == "b2" and mixed_items[2].result == "a2", "mixed batch item 2")
assert(mixed_items[3].id == "b3" and mixed_items[3].error.code == -32602, "mixed batch item 3")
assert(mixed_items[3].error.message == "batch item error", "mixed batch item 3 message")
assert(mixed_items[4].id == "b4" and mixed_items[4].result == "s4", "mixed batch item 4")
assert(mixed_items[5].id == "b5" and mixed_items[5].error.code == -32601, "mixed batch item 5")
assert(mixed_items[6].id == "b6" and mixed_items[6].error.code == -32600, "mixed batch item 6")
assert(mixed_items[7].id == nil and mixed_items[7].error.code == -32600, "mixed batch item 7")
local expected_order = { "sync:1", "start:2", "end:2", "start:note", "end:note", "error:3", "sync:4" }
assert(#order_log == #expected_order, "mixed batch order count: " .. tostring(#order_log))
for i = 1, #expected_order do
    assert(order_log[i] == expected_order[i], "mixed batch order " .. tostring(i) .. ": " .. tostring(order_log[i]))
end
print("rpc async mixed batch ok")

local silent_sockets = {}
local silent_port = nil
local silent_listener = nil
for offset = 0, 50 do
    local candidate = 28250 + offset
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
assert(silent_listener ~= nil and silent_port ~= nil, "could not bind rpc async silent listener")
local silent_url = "http://127.0.0.1:" .. tostring(silent_port) .. "/"

local timeout_started = false
local timeout_after = false
local timeout_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    handler_timeout_ms = 300,
    methods = {
        ["slow.timeout"] = function()
            timeout_started = true
            local request = selenite.http.get(silent_url, { timeout_ms = 600 })
            local response = request:await()
            timeout_after = true
            if response then
                return "too-late"
            end
        end,
    },
}))
local timeout_base = "http://127.0.0.1:" .. tostring(timeout_server:port()) .. "/rpc"
local timeout_client = assert(selenite.rpc.client(timeout_base, { timeout_ms = 5000 }))
local timeout_call_started = selenite.util.now()
local timeout_value, timeout_error = await_call(timeout_client:call("slow.timeout", {}), 5.0)
assert(timeout_started, "timeout handler did not start")
assert(timeout_value == nil and type(timeout_error) == "table", "timeout handler error missing")
assert(timeout_error.code == "rpc_error", "timeout error code: " .. tostring(timeout_error.code))
assert(timeout_error.cause == "http_error", "timeout error cause: " .. tostring(timeout_error.cause))
assert(timeout_error.message == "http status 504", "timeout error message: " .. tostring(timeout_error.message))
assert(selenite.util.now() - timeout_call_started < 2.0, "rpc handler timeout took too long")
pump_until(function() return false end, 0.9)
assert(not timeout_after, "timed out rpc handler resumed after await")
timeout_client:close()
timeout_server:close()
print("rpc handler timeout during await ok")

local disconnect_started = false
local disconnect_after = false
local disconnect_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    handler_timeout_ms = 5000,
    methods = {
        ["slow.disconnect"] = function()
            disconnect_started = true
            local request = selenite.http.get(silent_url, { timeout_ms = 600 })
            local response = request:await()
            disconnect_after = true
            if response then
                return "late"
            end
        end,
    },
}))
local disconnect_body = '{"jsonrpc":"2.0","id":1,"method":"slow.disconnect","params":{}}'
local disconnect_socket = assert(selenite.raw.tcp_connect("127.0.0.1", disconnect_server:port(), {
    on_connect = function(self)
        self:send("POST /rpc HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: "
            .. tostring(#disconnect_body) .. "\r\nConnection: close\r\n\r\n" .. disconnect_body)
    end,
}))
assert(pump_until(function() return disconnect_started end, 5.0), "disconnect handler did not start")
disconnect_socket:close()
pump_until(function() return false end, 0.9)
assert(not disconnect_after, "disconnected rpc handler resumed after await")
disconnect_server:close()
print("rpc client disconnect during await ok")

local shutdown_started = false
local shutdown_after = false
local shutdown_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    handler_timeout_ms = 5000,
    methods = {
        ["slow.shutdown"] = function()
            shutdown_started = true
            local request = selenite.http.get(silent_url, { timeout_ms = 600 })
            local response = request:await()
            shutdown_after = true
            if response then
                return "late"
            end
        end,
    },
}))
local shutdown_base = "http://127.0.0.1:" .. tostring(shutdown_server:port()) .. "/rpc"
local shutdown_client = assert(selenite.rpc.client(shutdown_base, { timeout_ms = 5000 }))
local shutdown_result = nil
local shutdown_error = nil
local shutdown_settled = false
local shutdown_call = assert(shutdown_client:call("slow.shutdown", {}))
shutdown_call:on_response(function(value)
    shutdown_result = value
    shutdown_settled = true
end)
shutdown_call:on_error(function(err)
    shutdown_error = err
    shutdown_settled = true
end)
assert(pump_until(function() return shutdown_started end, 5.0), "shutdown handler did not start")
assert(shutdown_server:close() == true, "shutdown server close returned false")
assert(pump_until(function() return shutdown_settled end, 5.0), "shutdown rpc call did not settle")
assert(shutdown_result == nil and type(shutdown_error) == "table", "shutdown rpc call did not fail")
pump_until(function() return false end, 0.9)
assert(not shutdown_after, "rpc handler resumed after server shutdown")
shutdown_client:close()
print("rpc server shutdown during await ok")

for _, socket in ipairs(silent_sockets) do
    socket:close()
end
silent_listener:close()
client:close()
server:close()
target:close()
pump_until(function() return false end, 0.05)
selenite.runtime.on_error(nil)
print("E2E_RPC_ASYNC_OK")
