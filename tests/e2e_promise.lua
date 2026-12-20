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

local value, err = selenite.util.await(selenite.util.promise(function()
    return "hello"
end), 2.0)
assert(value == "hello" and err == nil, "early return promise: " .. tostring(value) .. " " .. tostring(err))

value, err = selenite.util.await(function()
    return selenite.util.promise(function()
        return false
    end):await()
end, 2.0)
assert(value == false and err == nil, "false success promise: " .. tostring(value) .. " " .. tostring(err))

local nil_value, nil_err, nil_count = nil, nil, 0
local nil_promise = selenite.util.promise(function()
    return nil
end)
nil_value, nil_err = selenite.util.await(nil_promise, 2.0)
assert(nil_value == nil and nil_err == nil, "nil success promise")
assert(select("#", selenite.util.await(nil_promise, 2.0)) == 2, "await should return two values")
nil_count = nil_count + 1
assert(nil_count == 1, "nil promise count")

value, err = selenite.util.await(selenite.util.promise(function()
    return
end), 2.0)
assert(value == nil and err == nil, "no-value return promise")
print("promise early return and values ok")

local resolve_once, resolve_twice
local double_promise = selenite.util.promise(function(resolve)
    resolve_once = resolve("first")
    resolve_twice = resolve("second")
    return "ignored"
end)
value, err = selenite.util.await(double_promise, 2.0)
assert(value == "first" and err == nil, "double resolve promise: " .. tostring(value))
assert(resolve_once == true and resolve_twice == false, "resolver return values: " .. tostring(resolve_once) .. " " .. tostring(resolve_twice))

local explicit_error = { code = "boom", message = "explicit" }
local reject_promise = selenite.util.promise(function(resolve)
    resolve(false, explicit_error)
end)
value, err = selenite.util.await(reject_promise, 2.0)
assert(value == false, "explicit reject placeholder: " .. tostring(value))
assert(err == explicit_error, "explicit reject error identity")

local return_reject_promise = selenite.util.promise(function()
    return nil, "return-error"
end)
value, err = selenite.util.await(return_reject_promise, 2.0)
assert(value == nil and err == "return-error", "return rejection: " .. tostring(value) .. " " .. tostring(err))
print("promise resolve and rejection semantics ok")

local executor_ran = false
local queued_promise = selenite.util.promise(function()
    executor_ran = true
    return "queued"
end)
assert(executor_ran == false, "executor ran before promise returned")
assert(queued_promise:is_pending() and not queued_promise:is_settled(), "new promise should be pending")
value, err = selenite.util.await(queued_promise, 2.0)
assert(executor_ran and value == "queued" and err == nil, "queued executor result")
assert(queued_promise:is_settled() and not queued_promise:is_pending(), "settled promise state")
value, err = queued_promise:await()
assert(value == "queued" and err == nil, "await settled promise immediate")
print("promise queued startup and settled await ok")

local thrown_promise = selenite.util.promise(function()
    error("promise-boom")
end)
value, err = selenite.util.await(thrown_promise, 2.0)
assert(value == nil, "thrown error first value")
assert(type(err) == "table" and err.code == "lua_error", "thrown error code: " .. tostring(err and err.code))
assert(type(err.message) == "string" and err.message:find("promise-boom", 1, true) ~= nil, "thrown error message")
assert(type(err.traceback) == "string" and err.traceback:find("promise-boom", 1, true) ~= nil, "thrown error traceback")
print("promise thrown error rejection ok")

clear_errors()
local late_promise = selenite.util.promise(function(resolve)
    resolve("settled-first")
    error("late-error")
end)
value, err = selenite.util.await(late_promise, 2.0)
assert(value == "settled-first" and err == nil, "late error changed promise result")
assert(find_error("promise", "late-error"), "late executor error was not reported")
clear_errors()
print("promise late executor error reporting ok")

local child = selenite.util.promise(function()
    return selenite.util.promise(function()
        return "adopted"
    end)
end)
value, err = selenite.util.await(child, 2.0)
assert(value == "adopted" and err == nil, "returned promise adoption: " .. tostring(value) .. " " .. tostring(err))

local inner_error = { code = "inner", message = "adopted-error" }
local inner = selenite.util.promise(function()
    return nil, inner_error
end)
local adopter = selenite.util.promise(function(resolve)
    return resolve(inner)
end)
value, err = selenite.util.await(adopter, 2.0)
assert(value == nil and err == inner_error, "rejected adoption propagation")

local self_promise
self_promise = selenite.util.promise(function(resolve)
    return resolve(self_promise)
end)
value, err = selenite.util.await(self_promise, 2.0)
assert(value == nil and type(err) == "table" and err.code == "invalid_argument", "self adoption cycle: " .. tostring(err and err.code))
print("promise adoption ok")

local silent_sockets = {}
local silent_port = nil
local silent_listener = nil
for offset = 0, 50 do
    local candidate = 28100 + offset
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
    selenite.util.sleep(0.05)
    selenite.runtime()
    if not bind_failed then
        silent_listener = listener
        silent_port = candidate
        break
    end
    listener:close()
    selenite.runtime()
end
assert(silent_listener ~= nil and silent_port ~= nil, "could not bind promise silent listener")

local timeout_promise = selenite.util.promise(function()
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 5000 })
    return request:await()
end, { timeout = 0.05 })
value, err = selenite.util.await(timeout_promise, 2.0)
assert(value == nil and type(err) == "table" and err.code == "timeout", "promise timeout: " .. tostring(err and err.code))

local pending_promise = selenite.util.promise(function()
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 5000 })
    return request:await()
end)
local await_value, await_err = selenite.util.await(pending_promise, 0.05)
assert(await_value == nil and type(await_err) == "table" and await_err.code == "timeout", "await promise timeout: " .. tostring(await_err and await_err.code))
assert(pending_promise:is_pending(), "await timeout should not settle promise")

local cancel_promise = selenite.util.promise(function()
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 5000 })
    return request:await()
end)
assert(cancel_promise:cancel() == true, "promise cancel returned false")
assert(cancel_promise:cancel() == false, "second cancel returned true")
value, err = selenite.util.await(cancel_promise, 2.0)
assert(value == nil and type(err) == "table" and err.code == "cancelled", "promise cancel error: " .. tostring(err and err.code))

local slow_source = selenite.util.promise(function()
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 150 })
    return request:await()
end)
local adopting_cancel = selenite.util.promise(function()
    return slow_source
end)
pump_until(function()
    return adopting_cancel:is_pending()
end, 0.1)
selenite.runtime()
assert(adopting_cancel:cancel() == true, "adopting promise cancel failed")
value, err = selenite.util.await(adopting_cancel, 2.0)
assert(err ~= nil and err.code == "cancelled", "adopting cancel error")
value, err = selenite.util.await(slow_source, 2.0)
assert(slow_source:is_settled(), "canceling adopter settled adopted promise")
print("promise timeout and cancellation ok")

clear_errors()
local cancel_error_promise = selenite.util.promise(function()
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 100 })
    local response = request:await()
    error("after-cancel-error")
end)
selenite.runtime()
assert(cancel_error_promise:cancel() == true, "cancel error promise failed")
pump_until(function()
    return cancel_error_promise:is_settled()
end, 0.05)
pump_until(function()
    return find_error("promise", "after-cancel-error")
end, 1.0)
assert(find_error("promise", "after-cancel-error"), "error after cancel not reported")
clear_errors()
print("promise error after cancel reporting ok")

local callback_log = {}
local callback_promise = selenite.util.promise(function()
    return "callback-value"
end, {
    on_result = function(result)
        callback_log[#callback_log + 1] = "result:" .. tostring(result)
    end,
    on_error = function() end,
    on_settle = function(result, settle_err)
        callback_log[#callback_log + 1] = "settle:" .. tostring(result) .. ":" .. tostring(settle_err)
    end,
})
value, err = selenite.util.await(callback_promise, 2.0)
assert(value == "callback-value" and err == nil, "callback promise await")
assert(pump_until(function()
    return #callback_log == 2
end, 1.0), "promise option callbacks did not run")
assert(callback_log[1] == "result:callback-value", "on_result callback: " .. tostring(callback_log[1]))
assert(callback_log[2] == "settle:callback-value:nil", "on_settle callback: " .. tostring(callback_log[2]))

local error_callback_seen = {}
local error_callback_promise = selenite.util.promise(function()
    return nil, "cb-error"
end)
value, err = selenite.util.await(error_callback_promise, 2.0)
assert(value == nil and err == "cb-error", "error callback promise await")
local error_callback_ran = false
error_callback_promise:on_error(function(received)
    error_callback_ran = true
    error_callback_seen.value = received
end)
assert(not error_callback_ran, "post-settlement callback fired synchronously")
assert(pump_until(function()
    return error_callback_ran
end, 1.0), "post-settlement on_error did not fire")
assert(error_callback_seen.value == "cb-error", "post-settlement on_error value")

clear_errors()
local throwing_callback = selenite.util.promise(function()
    return "callback-throw-value"
end)
value, err = selenite.util.await(throwing_callback, 2.0)
assert(value == "callback-throw-value", "throwing callback promise result")
local callback_threw = false
throwing_callback:on_result(function()
    callback_threw = true
    error("callback-boom")
end)
assert(pump_until(function()
    return callback_threw and find_error("promise", "callback-boom")
end, 1.0), "callback throw not reported")
clear_errors()
print("promise callbacks ok")

local unhandled_promise = selenite.util.promise(function()
    return nil, "unhandled-error"
end, { timeout = 2.0 })
selenite.runtime()
assert(pump_until(function()
    return find_error("promise", "unhandled-error")
end, 1.0), "unhandled rejection was not reported")
local unhandled_count = 0
for _, entry in ipairs(runtime_errors) do
    if entry.source == "promise" and tostring(entry.message):find("unhandled-error", 1, true) then
        unhandled_count = unhandled_count + 1
    end
end
assert(unhandled_count == 1, "unhandled rejection reported more than once: " .. tostring(unhandled_count))
clear_errors()

local handled_promise = selenite.util.promise(function()
    return nil, "handled-error"
end)
handled_promise:on_error(function() end)
value, err = selenite.util.await(handled_promise, 2.0)
assert(err == "handled-error", "handled error lost")
pump_until(function() return false end, 0.05)
assert(not find_error("promise", "handled-error"), "handled rejection reported as unhandled")
clear_errors()
print("promise unhandled rejection policy ok")

local target = assert(selenite.http.serve({
    port = 0,
    on_request = function(_, res)
        res:status(200)
        res:send("target-ok")
    end,
}))
local target_url = "http://127.0.0.1:" .. tostring(target:port()) .. "/"
local source = selenite.util.promise(function()
    local request = selenite.http.get(target_url)
    local response, request_err = request:await()
    if request_err then
        return nil, request_err
    end
    return response.body
end)
local multi_a = 0
local multi_b = 0
local p_a = selenite.util.promise(function()
    local a, a_err = source:await()
    assert(a_err == nil, "multi awaiter a error")
    multi_a = 1
    return a
end)
local p_b = selenite.util.promise(function()
    local b, b_err = source:await()
    assert(b_err == nil, "multi awaiter b error")
    multi_b = 1
    return b
end)
pump_until(function()
    return multi_a == 1 and multi_b == 1
end, 2.0)
assert(multi_a == 1 and multi_b == 1, "multiple awaiters did not resume")
local a_value, a_error = selenite.util.await(p_a, 2.0)
assert(a_error == nil and a_value == "target-ok", "awaiter a result: " .. tostring(a_value))
local b_value, b_error = selenite.util.await(p_b, 2.0)
assert(b_error == nil and b_value == "target-ok", "awaiter b result: " .. tostring(b_value))
print("promise multiple awaiters ok")

local adopted_handle = selenite.util.promise(function()
    return selenite.http.get(target_url)
end)
local handle_response, handle_error = selenite.util.await(adopted_handle, 2.0)
assert(handle_error == nil and handle_response ~= nil, "awaitable handle adoption failed")
assert(handle_response.status == 200 and handle_response.body == "target-ok", "awaitable handle adoption body: " .. tostring(handle_response.body))
handle_response = nil
print("promise awaitable handle adoption ok")

local main = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        local p = selenite.util.promise(function()
            local request = selenite.http.get(target_url)
            local response, request_err = request:await()
            if request_err then
                return nil, request_err
            end
            return response.body
        end)
        local body, body_err = p:await()
        if body_err then
            res:status(502)
            res:send("promise-handler-error")
            return
        end
        res:status(200)
        res:send("handler:" .. body)
    end,
}))
local handler_value, handler_err = selenite.util.await(function()
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(main:port()) .. "/")
    local response, request_err = request:await()
    request:close()
    return response, request_err
end, 5.0)
assert(handler_err == nil and handler_value ~= nil, "promise handler request failed")
assert(handler_value.status == 200 and handler_value.body == "handler:target-ok", "promise handler body: " .. tostring(handler_value.body))
main:close()
target:close()
print("promise in HTTP handler ok")

local invalid, invalid_err = selenite.util.promise("not-a-function")
assert(invalid == nil and invalid_err == "invalid_argument", "promise invalid executor")
invalid, invalid_err = selenite.util.promise(function() end, { timeout = "bad" })
assert(invalid == nil and invalid_err == "invalid_argument", "promise invalid timeout")
invalid, invalid_err = selenite.util.promise(function() end, -1)
assert(invalid == nil and invalid_err == "invalid_argument", "promise negative timeout")
invalid, invalid_err = selenite.util.await(selenite.util.promise(function() end), -1)
assert(invalid == nil and invalid_err == "invalid_argument", "await invalid timeout")
print("promise argument validation ok")

for _, socket in ipairs(silent_sockets) do
    socket:close()
end
silent_listener:close()
pump_until(function() return false end, 0.05)
selenite.runtime.on_error(nil)
print("E2E_PROMISE_OK")
