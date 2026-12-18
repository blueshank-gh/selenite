local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

assert(selenite.rpc ~= nil, "selenite.rpc missing")
assert(type(selenite.rpc.serve) == "function", "selenite.rpc.serve missing")
assert(type(selenite.rpc.client) == "function", "selenite.rpc.client missing")

local note_count = 0
local server, serve_err = selenite.rpc.serve("127.0.0.1", 0, {
    path = "/rpc",
    methods = {
        ["math.add"] = function(params)
            return params[1] + params[2]
        end,
        ["math.subtract"] = function(params)
            return params[1] - params[2]
        end,
        ["math.divide"] = function(params)
            if params[2] == 0 then
                return nil, { code = "invalid_argument", message = "division by zero" }
            end
            return params[1] / params[2]
        end,
        ["note.ping"] = function(params)
            note_count = note_count + (params.value or 0)
            return true
        end,
        ["auth.echo"] = function(params, ctx)
            return {
                key = ctx.headers["x-api-key"],
                method = ctx.method,
                has_peer = type(ctx.peer) == "table",
            }
        end,
    },
})
assert(server ~= nil, "selenite.rpc.serve returned nil: " .. tostring(serve_err))
assert(pump_until(function() return server:is_running() end, 2.0), "rpc server did not start")

local base = "http://127.0.0.1:" .. tostring(server:port()) .. "/rpc"
local client = selenite.rpc.client(base, { timeout_ms = 5000 })
assert(client ~= nil, "selenite.rpc.client returned nil")
assert(client:is_open(), "rpc client is not open")

local awaited, awaited_err = selenite.util.await(function()
    local call = client:call("math.add", { 2, 3 })
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(awaited == 5, "await add result: " .. tostring(awaited))
assert(awaited_err == nil, "await add error: " .. tostring(awaited_err))
print("rpc await add ok: " .. tostring(awaited))

server:method("math.multiply", function(params)
    return params[1] * params[2]
end)
local product, product_err = selenite.util.await(function()
    local call = client:call("math.multiply", { 3, 4 })
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(product == 12, "server:method result: " .. tostring(product))
assert(product_err == nil, "server:method error: " .. tostring(product_err))
print("rpc server:method ok: " .. tostring(product))

assert(server:method("math.multiply", nil) == server, "rpc nil method removal did not return server")
local removed_value, removed_err = selenite.util.await(function()
    local call = client:call("math.multiply", { 3, 4 })
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(removed_value == nil, "removed method should return nil")
assert(type(removed_err) == "table" and removed_err.code == -32601, "removed method code: " .. tostring(removed_err and removed_err.code))
assert(server:method("math.temp", function()
    return true
end) == server, "rpc temp method registration did not return server")
assert(server:method("math.temp", false) == server, "rpc false method removal did not return server")
server:method("math.multiply", function(params)
    return params[1] * params[2]
end)
print("rpc server:method removal ok")

local observed = nil
local observe_err = nil
local observe_call = client:call("math.subtract", { 9, 4 })
assert(observe_call ~= nil, "client:call returned nil")
observe_call:on_response(function(value)
    observed = value
end)
observe_call:on_error(function(err)
    observe_err = err
end)
assert(pump_until(function() return observed ~= nil or observe_err ~= nil end, 5.0), "rpc response callback timed out")
assert(observe_err == nil, "rpc response callback error: " .. tostring(observe_err and observe_err.code))
assert(observed == 5, "rpc response callback value: " .. tostring(observed))
local retained, retained_err = observe_call:await()
assert(retained == 5, "rpc await after callback result: " .. tostring(retained))
assert(retained_err == nil, "rpc await after callback error")
observe_call:cancel()
print("rpc callback and retained await ok: " .. tostring(observed))

local cleared_callback_hits = 0
local cleared_call = client:call("math.add", { 7, 8 })
assert(cleared_call ~= nil, "rpc cleared call returned nil")
assert(cleared_call:on_response(function()
    cleared_callback_hits = cleared_callback_hits + 1
end) == cleared_call, "rpc on_response set did not return call")
assert(cleared_call:on_response(nil) == cleared_call, "rpc on_response clear did not return call")
assert(cleared_call:on_error(false) == cleared_call, "rpc on_error clear did not return call")
local cleared_value, cleared_err = selenite.util.await(function()
    return cleared_call:await()
end, 5.0)
cleared_call:cancel()
assert(cleared_err == nil and cleared_value == 15, "rpc cleared call await failed")
assert(cleared_callback_hits == 0, "cleared rpc callback fired")
print("rpc callback clearing ok")

local unknown_value, unknown_err = selenite.util.await(function()
    local call = client:call("math.missing", {})
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(unknown_value == nil, "unknown method should return nil")
assert(type(unknown_err) == "table", "unknown method should return an error table")
assert(unknown_err.code == -32601, "unknown method code: " .. tostring(unknown_err.code))
assert(unknown_err.module == "rpc", "unknown method module: " .. tostring(unknown_err.module))
print("rpc unknown method ok: " .. tostring(unknown_err.code))

local error_value, rpc_error = selenite.util.await(function()
    local call = client:call("math.divide", { 1, 0 })
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(error_value == nil, "error method should return nil")
assert(type(rpc_error) == "table", "error method should return an error table")
assert(rpc_error.code == -32602, "error method code: " .. tostring(rpc_error.code))
assert(rpc_error.message == "division by zero", "error method message: " .. tostring(rpc_error.message))
print("rpc handler error mapping ok: " .. tostring(rpc_error.code))

local callback_error = nil
local error_observer = client:call("math.divide", { 1, 0 })
assert(error_observer ~= nil, "client:call returned nil")
error_observer:on_response(function()
end)
error_observer:on_error(function(err)
    callback_error = err
end)
assert(pump_until(function() return callback_error ~= nil end, 5.0), "rpc error callback timed out")
assert(callback_error.code == -32602, "rpc error callback code: " .. tostring(callback_error.code))
error_observer:cancel()
print("rpc on_error callback ok: " .. tostring(callback_error.code))

local notification = nil
local notification_request = selenite.http.post(base, function(response)
    notification = response
end, {
    headers = { ["content-type"] = "application/json" },
    body = '{"jsonrpc":"2.0","method":"note.ping","params":{"value":2}}',
    on_error = function(err)
        notification = err
    end,
})
assert(notification_request ~= nil, "notification request returned nil")
assert(pump_until(function() return notification ~= nil end, 5.0), "notification request timed out")
assert(notification.status == 204, "notification status: " .. tostring(notification.status))
assert(notification.body == "", "notification body: " .. tostring(notification.body))
assert(note_count == 2, "notification handler count: " .. tostring(note_count))
notification_request:close()
print("rpc notification ok: " .. tostring(notification.status))

local batch_call = client:batch({
    { method = "math.add", params = { 10, 5 } },
    { method = "math.multiply", params = { 6, 7 } },
    { method = "math.missing", params = {} },
})
assert(batch_call ~= nil, "client:batch returned nil")
local batch_responses, batch_error = selenite.util.await(function()
    local responses, err = batch_call:await()
    return responses, err
end, 5.0)
batch_call:cancel()
assert(batch_error == nil, "batch error: " .. tostring(batch_error and batch_error.message))
assert(type(batch_responses) == "table" and #batch_responses == 3, "batch response count: " .. tostring(batch_responses and #batch_responses))
assert(batch_responses[1].result == 15, "batch add result: " .. tostring(batch_responses[1].result))
assert(batch_responses[2].result == 42, "batch multiply result: " .. tostring(batch_responses[2].result))
assert(type(batch_responses[3].error) == "table", "batch missing method error missing")
assert(batch_responses[3].error.code == -32601, "batch missing method code: " .. tostring(batch_responses[3].error.code))
print("rpc batch ok: " .. tostring(batch_responses[1].result) .. "," .. tostring(batch_responses[2].result))

local before_notify = note_count
local notify_ok, notify_err = client:notify("note.ping", { value = 5 })
assert(notify_ok == true, "client:notify returned " .. tostring(notify_ok) .. ": " .. tostring(notify_err))
assert(notify_err == nil, "client:notify error")
assert(pump_until(function() return note_count == before_notify + 5 end, 5.0), "notify handler did not run")
print("rpc notify ok: " .. tostring(note_count - before_notify))

local auth_client = selenite.rpc.client(base, {
    timeout_ms = 5000,
    headers = { ["x-api-key"] = "client-key" },
})
assert(auth_client ~= nil, "auth client returned nil")
local auth_value, auth_err = selenite.util.await(function()
    local call = auth_client:call("auth.echo", {})
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(auth_err == nil, "auth call error: " .. tostring(auth_err and auth_err.message))
assert(type(auth_value) == "table", "auth value should be a table")
assert(auth_value.key == "client-key", "client header not visible to server: " .. tostring(auth_value.key))
assert(auth_value.method == "auth.echo", "request method missing")
assert(auth_value.has_peer == true, "request peer missing")

local override_value, override_err = selenite.util.await(function()
    local call = auth_client:call("auth.echo", {}, { headers = { ["x-api-key"] = "call-key" } })
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(override_err == nil, "header override call error: " .. tostring(override_err and override_err.message))
assert(override_value.key == "call-key", "per-call header did not override: " .. tostring(override_value.key))
auth_client:close()
print("rpc headers ok: " .. tostring(auth_value.key) .. " -> " .. tostring(override_value.key))

local before_batch = note_count
local raw_batch = nil
local raw_batch_request = selenite.http.post(base, function(response)
    raw_batch = response
end, {
    headers = { ["content-type"] = "application/json" },
    body = '[{"jsonrpc":"2.0","method":"note.ping","params":{"value":3}},{"jsonrpc":"2.0","id":"batch-1","method":"math.add","params":[4,5]}]',
    on_error = function(err)
        raw_batch = err
    end,
})
assert(raw_batch_request ~= nil, "raw batch request returned nil")
assert(pump_until(function() return raw_batch ~= nil end, 5.0), "raw batch request timed out")
assert(raw_batch.status == 200, "raw batch status: " .. tostring(raw_batch.status))
local raw_items = selenite.codecs.json.decode(raw_batch.body)
assert(type(raw_items) == "table" and #raw_items == 1, "raw batch response count: " .. tostring(raw_items and #raw_items))
assert(raw_items[1].result == 9, "raw batch result: " .. tostring(raw_items[1].result))
assert(note_count == before_batch + 3, "batch notification count: " .. tostring(note_count - before_batch))
raw_batch_request:close()
print("rpc batch notification ok: " .. tostring(raw_items[1].result))

local malformed = nil
local malformed_request = selenite.http.post(base, function(response)
    malformed = response
end, {
    headers = { ["content-type"] = "application/json" },
    body = "not-json",
    on_error = function(err)
        malformed = err
    end,
})
assert(malformed_request ~= nil, "malformed request returned nil")
assert(pump_until(function() return malformed ~= nil end, 5.0), "malformed request timed out")
assert(malformed.status == 200, "malformed status: " .. tostring(malformed.status))
assert(malformed.body:find('"code":-32700', 1, true) ~= nil, "malformed body: " .. tostring(malformed.body))
malformed_request:close()
print("rpc malformed request ok: " .. tostring(malformed.status))

local utf8_response = nil
local utf8_request = selenite.http.post(base, function(response)
    utf8_response = response
end, {
    headers = { ["content-type"] = "application/json" },
    body = '{"jsonrpc":"2.0","id":"' .. string.char(255) .. '","method":"math.add","params":[1,2]}',
    on_error = function(err)
        utf8_response = err
    end,
})
assert(utf8_request ~= nil, "invalid utf8 request returned nil")
assert(pump_until(function() return utf8_response ~= nil end, 5.0), "invalid utf8 request timed out")
assert(utf8_response.status == 200, "invalid utf8 status: " .. tostring(utf8_response.status))
assert(utf8_response.body:find('"code":-32700', 1, true) ~= nil, "invalid utf8 body: " .. tostring(utf8_response.body))
utf8_request:close()
print("rpc invalid utf8 request rejected ok")

local nested_body = '{"jsonrpc":"2.0","id":7,"method":"math.add","params":' .. string.rep("[", 96) .. "1" .. string.rep("]", 96) .. "}"
local nested_response = nil
local nested_request = selenite.http.post(base, function(response)
    nested_response = response
end, {
    headers = { ["content-type"] = "application/json" },
    body = nested_body,
    on_error = function(err)
        nested_response = err
    end,
})
assert(nested_request ~= nil, "nested rpc request returned nil")
assert(pump_until(function() return nested_response ~= nil end, 5.0), "nested rpc request timed out")
assert(nested_response.status == 200, "nested rpc status: " .. tostring(nested_response.status))
nested_request:close()
print("rpc deep params ok")

local oversized_batch = {}
for i = 1, 1025 do
    oversized_batch[i] = { method = "math.add", params = { i, 1 } }
end
local batch_bad, batch_bad_err = client:batch(oversized_batch)
assert(batch_bad == nil and batch_bad_err == "invalid_argument", "oversized rpc batch accepted")
print("rpc client batch cap ok")

local transport_client = selenite.rpc.client("http://127.0.0.1:1/rpc", { timeout_ms = 1000 })
assert(transport_client ~= nil, "transport client returned nil")
local transport_value, transport_err = selenite.util.await(function()
    local call = transport_client:call("math.add", { 1, 2 })
    local value, err = call:await()
    call:cancel()
    return value, err
end, 5.0)
assert(transport_value == nil, "transport error should return nil")
assert(type(transport_err) == "table", "transport error should be a table")
assert(transport_err.code == "rpc_error", "transport error code: " .. tostring(transport_err.code))
assert(type(transport_err.cause) == "string", "transport error cause missing")
transport_client:close()
print("rpc transport error mapping ok: " .. tostring(transport_err.cause))

local encoding_call, encoding_call_err = client:call("math.echo", { "\255" })
assert(encoding_call == nil and encoding_call_err == "invalid_argument", "invalid utf8 params should be rejected: " .. tostring(encoding_call_err))
print("rpc invalid utf8 encoding ok")

client:close()
server:close()
pump_until(function() return false end, 0.1)

print("E2E_RPC_OK")
