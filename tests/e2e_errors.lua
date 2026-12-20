local server = assert(selenite.http.serve("127.0.0.1", 0, {}))
server:get("/ok", function(req, res)
    res:send("ok")
end)
local base = "http://127.0.0.1:" .. tostring(server:port())

local boom_one_request = selenite.http.get(base .. "/ok", function(response)
    error("boom-one")
end)
assert(boom_one_request ~= nil, "first request returned nil")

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

local boom_two_request = selenite.http.get(base .. "/ok", function(response)
    error("boom-two")
end)
assert(boom_two_request ~= nil, "second request returned nil")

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

local wait_start = selenite.util.now()
assert(selenite.runtime.wait(0.05) == false, "wait returned true without work")
assert(selenite.util.now() - wait_start >= 0.03, "wait did not block for timeout")
local wait_negative, wait_negative_code = selenite.runtime.wait(-1)
assert(wait_negative == nil and wait_negative_code == "invalid_argument", "wait accepted a negative timeout")
local wait_text, wait_text_code = selenite.runtime.wait("bad")
assert(wait_text == nil and wait_text_code == "invalid_argument", "wait accepted a non-number timeout")

local task_ran = false
local wait_promise = selenite.util.promise(function()
    task_ran = true
    return "waited"
end)
assert(task_ran == false, "promise executor ran before pump")
assert(selenite.runtime.wait(0) == true, "wait did not observe a ready task")
assert(task_ran == false, "wait dispatched the task")
local wait_value, wait_error = selenite.util.await(wait_promise, 2.0)
assert(wait_value == "waited" and wait_error == nil, "waited task result mismatch")

local wait_response = nil
local wait_request = selenite.http.get(base .. "/ok", function(response)
    wait_response = response
end)
assert(wait_request ~= nil, "wait request returned nil")
assert(selenite.runtime.wait(2.0) == true, "wait did not wake for completion")
local wait_deadline = selenite.util.now() + 2.0
while wait_response == nil and selenite.util.now() < wait_deadline do
    selenite.runtime()
    if wait_response == nil then
        selenite.runtime.wait(0.05)
    end
end
assert(wait_response ~= nil and wait_response.body == "ok", "wait completion body mismatch")
wait_request:close()

assert(selenite.runtime.on_error(nil), "clearing on_error failed")
selenite.runtime()
local await_base = selenite.runtime.stats()
local late_await_promise = selenite.util.promise(function(resolve)
    resolve("late-value")
    error("await-late-error")
end)
local late_await_value, late_await_error = selenite.util.await(late_await_promise, 2.0)
assert(late_await_value == "late-value" and late_await_error == nil, "late await promise result mismatch")
local await_stats = selenite.runtime.stats()
assert(await_stats.errors_pending == await_base.errors_pending + 1, "await did not retain the callback error")
local _, await_pending = selenite.runtime()
local await_error_found = false
for _, err in ipairs(await_pending) do
    if err.message:find("await-late-error", 1, true) then
        await_error_found = true
        break
    end
end
assert(await_error_found, "await callback error was not returned")
assert(selenite.runtime.stats().errors_pending == 0, "await callback error was not cleared")

selenite.runtime()
local overflow_base = selenite.runtime.stats()
assert(selenite.runtime.configure({ max_errors = 2, max_error_bytes = 1048576 }) ~= nil, "overflow configure failed")
for i = 1, 3 do
    local storm_promise = selenite.util.promise(function(resolve)
        resolve(i)
        error("storm-" .. tostring(i))
    end)
    local storm_value, storm_error = selenite.util.await(storm_promise, 2.0)
    assert(storm_value == i and storm_error == nil, "storm promise result mismatch")
end
local storm_stats = selenite.runtime.stats()
assert(storm_stats.errors_pending == 2, "error entry limit was not enforced")
assert(storm_stats.errors_total == overflow_base.errors_total + 3, "error total mismatch")
assert(storm_stats.errors_dropped == overflow_base.errors_dropped + 1, "error dropped count mismatch")
local _, storm_errors = selenite.runtime()
assert(#storm_errors == 2, "storm errors count mismatch")
assert(storm_errors[1].message:find("storm%-1") ~= nil, "oldest storm error was not kept")
assert(storm_errors[2].message:find("storm%-2") ~= nil, "oldest storm error ordering mismatch")
assert(selenite.runtime.configure({ max_errors = 256, max_error_bytes = 1048576 }) ~= nil, "overflow restore failed")
assert(selenite.runtime.stats().errors_pending == 0, "storm errors were not cleared")

local byte_base = selenite.runtime.stats()
assert(selenite.runtime.configure({ max_errors = 256, max_error_bytes = 64 }) ~= nil, "byte configure failed")
local big_error_promise = selenite.util.promise(function(resolve)
    resolve("big")
    error(string.rep("x", 200))
end)
local big_value, big_error = selenite.util.await(big_error_promise, 2.0)
assert(big_value == "big" and big_error == nil, "big error promise result mismatch")
local big_stats = selenite.runtime.stats()
assert(big_stats.errors_pending == 0, "oversized error was retained")
assert(big_stats.errors_total == byte_base.errors_total + 1, "big error total mismatch")
assert(big_stats.errors_dropped == byte_base.errors_dropped + 1, "big error dropped count mismatch")
assert(selenite.runtime.configure({ max_errors = 256, max_error_bytes = 1048576 }) ~= nil, "byte restore failed")
local big_invalid, big_invalid_code = selenite.runtime.configure({ max_error_bytes = 0 })
assert(big_invalid == nil and big_invalid_code == "invalid_argument", "max_error_bytes accepted zero")
local max_invalid, max_invalid_code = selenite.runtime.configure({ max_errors = 100000 })
assert(max_invalid == nil and max_invalid_code == "invalid_argument", "max_errors accepted out of range")

local handler_seen = {}
assert(selenite.runtime.on_error(function(err)
    if err.source == "on_error" then
        handler_seen[#handler_seen + 1] = err
        return
    end
    handler_seen[#handler_seen + 1] = err
    if err.message:find("handler-one", 1, true) then
        error("handler-boom")
    end
end), "installing throwing handler failed")
local handler_promise_one = selenite.util.promise(function(resolve)
    resolve("h1")
    error("handler-one")
end)
local handler_promise_two = selenite.util.promise(function(resolve)
    resolve("h2")
    error("handler-two")
end)
local handler_one_value, handler_one_error = selenite.util.await(handler_promise_one, 2.0)
assert(handler_one_value == "h1" and handler_one_error == nil, "handler promise result mismatch")
local handler_second_seen = false
for _, err in ipairs(handler_seen) do
    if err.message:find("handler-two", 1, true) then
        handler_second_seen = true
    end
end
assert(handler_second_seen, "error delivery stopped after handler failure")
local handler_deadline = selenite.util.now() + 2.0
while selenite.util.now() < handler_deadline do
    selenite.runtime()
    local handler_error_seen = false
    for _, err in ipairs(handler_seen) do
        if err.source == "on_error" and err.message:find("handler-boom", 1, true) then
            handler_error_seen = true
            break
        end
    end
    if handler_error_seen then
        break
    end
    selenite.runtime.wait(0.05)
end
local handler_failure_seen = false
for _, err in ipairs(handler_seen) do
    if err.source == "on_error" and err.message:find("handler-boom", 1, true) then
        handler_failure_seen = true
    end
end
assert(handler_failure_seen, "on_error failure was not reported")
assert(selenite.runtime.on_error(nil), "clearing throwing handler failed")
selenite.runtime()

local batch_seen = {}
local batch_cleared = false
assert(selenite.runtime.on_error(function(err)
    batch_seen[#batch_seen + 1] = err
    if not batch_cleared then
        batch_cleared = true
        selenite.runtime.on_error(nil)
    end
end), "installing batch handler failed")
local batch_promise_one = selenite.util.promise(function(resolve)
    resolve("b1")
    error("batch-one")
end)
local batch_promise_two = selenite.util.promise(function(resolve)
    resolve("b2")
    error("batch-two")
end)
local batch_value, batch_error = selenite.util.await(batch_promise_one, 2.0)
assert(batch_value == "b1" and batch_error == nil, "batch promise result mismatch")
assert(#batch_seen == 1, "handler received errors after unregistering")
local _, batch_pending = selenite.runtime()
local batch_second_found = false
for _, err in ipairs(batch_pending) do
    if err.message:find("batch-two", 1, true) then
        batch_second_found = true
    end
end
assert(batch_second_found, "remaining batch error was not requeued")
assert(selenite.runtime.stats().errors_pending == 0, "batch errors were not cleared")

local idle_task_ran = false
local idle_promise = selenite.util.promise(function()
    idle_task_ran = true
    return "idle"
end)
local empty_errors = selenite.runtime.errors()
assert(type(empty_errors) == "table" and #empty_errors == 0, "errors did not return an empty batch")
assert(idle_task_ran == false, "errors resumed ready tasks")
local idle_poll = selenite.runtime.poll()
assert(type(idle_poll) == "table", "poll did not return stats")
assert(type(idle_poll.drained) == "number" and type(idle_poll.handles) == "number", "poll stats missing pump fields")
assert(idle_task_ran == true, "poll did not resume ready task")

local poll_errors_seen = {}
local poll_promise = selenite.util.promise(function(resolve)
    resolve("polled")
    error("poll-error")
end)
local poll_stats = selenite.runtime.poll()
assert(type(poll_stats) == "table", "poll did not return stats")
assert(selenite.runtime.stats().errors_pending == 1, "poll did not retain callback error")
assert(selenite.runtime.on_error(function(err)
    poll_errors_seen[#poll_errors_seen + 1] = err
    local reentrant_poll, reentrant_poll_code = selenite.runtime.poll()
    assert(reentrant_poll == nil and reentrant_poll_code == "reentrant", "poll allowed reentrant call")
    local reentrant_errors, reentrant_errors_code = selenite.runtime.errors()
    assert(reentrant_errors == nil and reentrant_errors_code == "reentrant", "errors allowed reentrant call")
end), "installing poll handler failed")
local poll_again = selenite.runtime.poll()
assert(poll_again ~= nil, "poll did not return stats")
assert(#poll_errors_seen == 0, "poll dispatched errors")
assert(selenite.runtime.stats().errors_pending == 1, "poll drained errors")
local drained_errors = selenite.runtime.errors()
assert(#drained_errors == 1, "errors did not drain pending error")
assert(drained_errors[1].message:find("poll-error", 1, true) ~= nil, "errors returned wrong message")
assert(#poll_errors_seen == 1, "errors did not invoke on_error")
assert(selenite.runtime.stats().errors_pending == 0, "errors did not clear pending queue")
assert(selenite.runtime.on_error(nil), "clearing poll handler failed")

server:close()
print("E2E_ERRORS_OK")
