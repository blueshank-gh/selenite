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
    runtime_errors[#runtime_errors + 1] = { source = err.source, message = tostring(err.message) }
end)

local function count_errors(source, fragment)
    local count = 0
    for _, entry in ipairs(runtime_errors) do
        if entry.source == source and entry.message:find(fragment, 1, true) then
            count = count + 1
        end
    end
    return count
end

local function wait_for_error(source, fragment, timeout)
    local deadline = selenite.util.now() + (timeout or 2.0)
    while selenite.util.now() < deadline do
        selenite.runtime()
        if count_errors(source, fragment) > 0 then
            return true
        end
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return count_errors(source, fragment) > 0
end

local function http_request(method, url, body)
    local result = {}
    local options = { method = method }
    if body ~= nil then
        options.body = body
    end
    local request = selenite.http(url, function(response, err)
        result.response = response
        result.error = err
    end, options)
    assert(request ~= nil, "request returned nil: " .. method .. " " .. url)
    assert(pump_until(function()
        return result.response ~= nil or result.error ~= nil
    end, 5.0), "request timed out: " .. method .. " " .. url)
    request:close()
    return result.response, result.error
end

local function raw_stream_request(port, path)
    local received = ""
    local closed = false
    local socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send("GET " .. path .. " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        end,
        on_data = function(_, chunk)
            received = received .. chunk
        end,
        on_close = function()
            closed = true
        end,
    }))
    assert(pump_until(function() return closed end, 5.0), "raw stream request did not close: " .. path)
    socket:close()
    return received
end

local target = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        if req.path == "/ping" then
            res:send("pong")
        else
            res:status(404)
            res:send("missing")
        end
    end,
}))
local target_url = "http://127.0.0.1:" .. tostring(target:port())

local pipeline_order = {}
local pipeline_server = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        res:status(404)
        res:send("fallback:" .. req.path)
    end,
}))

local function order_middleware(name)
    return function(req, res, next)
        pipeline_order[#pipeline_order + 1] = name
        next()
    end
end

assert(pipeline_server:use("/", order_middleware("slash")) == pipeline_server)
assert(pipeline_server:use(order_middleware("global1")) == pipeline_server)
assert(pipeline_server:use("/api", order_middleware("api")) == pipeline_server)
assert(pipeline_server:use(order_middleware("global2")) == pipeline_server)
assert(pipeline_server:use("/api/items", order_middleware("api-items")) == pipeline_server)

pipeline_server:route("GET", "/api/items/:id", function(req, res, next)
    pipeline_order[#pipeline_order + 1] = "rmw1:" .. tostring(req.params.id)
    next()
end, function(req, res, next)
    pipeline_order[#pipeline_order + 1] = "rmw2"
    next()
end, function(req, res)
    pipeline_order[#pipeline_order + 1] = "handler"
    res:send("items:" .. tostring(req.params.id))
end)
pipeline_server:get("/api", function(req, res)
    pipeline_order[#pipeline_order + 1] = "api-handler"
    res:send("api-root")
end)
pipeline_server:get("/apix", function(req, res)
    pipeline_order[#pipeline_order + 1] = "apix-handler"
    res:send("apix")
end)
pipeline_server:route("*", "/any", function(req, res)
    res:send("any:" .. req.method)
end)
pipeline_server:get("/first", function(req, res)
    res:send("first")
end)
pipeline_server:get("/first", function(req, res)
    res:send("second")
end)
pipeline_server:post("/mw-helper", function(req, res, next)
    req.state.helper = "yes"
    next()
end, function(req, res)
    res:send("helper:" .. req.state.helper)
end)
pipeline_server:get("/state", function(req, res, next)
    req.state = { trail = "g" }
    next()
end, function(req, res, next)
    assert(req.state.trail == "g", "state lost before reassignment")
    req.state.trail = req.state.trail .. "r"
    local old = req.state
    req.state = { trail = old.trail .. "n", extra = "x" }
    next()
end, function(req, res)
    assert(req.state.trail == "grn" and req.state.extra == "x", "state reassignment not shared")
    res:send(req.state.trail)
end)
pipeline_server:use("/async", function(req, res, next)
    local request = selenite.http.get(target_url .. "/ping")
    local response, err = request:await()
    if err then
        req.state.async_result = "err:" .. tostring(err.code)
    else
        req.state.async_result = response.body
    end
    next()
end)
pipeline_server:get("/async/route", function(req, res)
    res:send("async:" .. tostring(req.state.async_result))
end)
pipeline_server:get("/next-order", function(req, res, next)
    req.state.trace = { "before" }
    local ok = next()
    req.state.trace[#req.state.trace + 1] = "after:" .. tostring(ok)
end, function(req, res)
    req.state.trace[#req.state.trace + 1] = "handler"
    res:send(table.concat(req.state.trace, ","))
end)
local double_next_count = 0
pipeline_server:get("/double-next", function(req, res, next)
    req.state.first = next()
    req.state.second = next()
end, function(req, res)
    double_next_count = double_next_count + 1
    res:send("double:" .. tostring(double_next_count) .. ":" .. tostring(req.state.first) .. ":" .. tostring(req.state.second))
end)
local late_next_saved = nil
pipeline_server:use("/late-next", function(req, res, next)
    late_next_saved = next
    next()
end)
pipeline_server:get("/late-next", function(req, res)
    local ok = late_next_saved()
    res:send("late:" .. tostring(ok))
end)
local short_handler_ran = false
local short_trailing_ran = false
pipeline_server:use("/short/global", function(req, res, next)
    res:status(403)
    res:send("blocked-global")
end)
pipeline_server:use("/short/global", function(req, res, next)
    short_trailing_ran = true
    next()
end)
pipeline_server:get("/short/global", function(req, res)
    short_handler_ran = true
    res:send("handler")
end)
local short_route_handler_ran = false
pipeline_server:get("/short/route", function(req, res, next)
    res:status(401)
    res:send("auth")
end, function(req, res)
    short_route_handler_ran = true
    res:send("handler")
end)
local after_next_handler_ran = false
pipeline_server:get("/short/after-next", function(req, res, next)
    next()
    res:send("after-next-send")
end, function(req, res)
    after_next_handler_ran = true
    res:send("handler")
end)
local no_response_handler_ran = false
pipeline_server:get("/no-response", function(req, res, next)
    req.state.ignored = true
end, function(req, res)
    no_response_handler_ran = true
    res:send("handler")
end)
local group_order = {}
local group_prefix_seen = 0
assert(pipeline_server:group("/grp/", function(group)
    assert(group:use(function(req, res, next)
        group_prefix_seen = group_prefix_seen + 1
        group_order[#group_order + 1] = "group-use"
        next()
    end) == group, "group use not chainable")
    assert(group:route("GET", "/items/:id", function(req, res, next)
        group_order[#group_order + 1] = "route-mw:" .. tostring(req.params.id)
        next()
    end, function(req, res)
        group_order[#group_order + 1] = "route-handler"
        res:send("group-item:" .. tostring(req.params.id))
    end) == group, "group route not chainable")
    assert(group:get("/one", function(req, res)
        res:send("group-one")
    end) == group, "group method helper not chainable")
    assert(group:group("/nested/", function(inner)
        assert(inner:get("/two/", function(req, res)
            res:send("group-nested")
        end) == inner, "nested group not chainable")
    end) == group, "nested group call not chainable")
end) == pipeline_server, "server group did not return server")
pipeline_server:get("/grp2/one", function(req, res)
    res:send("grp2")
end)
pipeline_server:get("/stream-return", function(req, res)
    res:status(200)
    res:header("content-type", "text/plain")
    res:write("streamed-return")
end)
pipeline_server:ws("/ws", {
    on_message = function(socket, message, binary)
        if not binary then
            socket:send("ws:" .. message)
        end
    end,
})
local pipeline_url = "http://127.0.0.1:" .. tostring(pipeline_server:port())

local function expect_order(expected, label)
    assert(#pipeline_order == #expected, label .. " order length: " .. tostring(#pipeline_order) .. " expected " .. tostring(#expected))
    for i = 1, #expected do
        assert(pipeline_order[i] == expected[i], label .. " order " .. i .. ": " .. tostring(pipeline_order[i]) .. " expected " .. tostring(expected[i]))
    end
end

pipeline_order = {}
local response, err = http_request("GET", pipeline_url .. "/api/items/7")
assert(err == nil and response.status == 200 and response.body == "items:7", "route chain response failed")
expect_order({ "slash", "global1", "api", "global2", "api-items", "rmw1:7", "rmw2", "handler" }, "route chain")
print("middleware order ok")

pipeline_order = {}
response, err = http_request("GET", pipeline_url .. "/api")
assert(err == nil and response.status == 200 and response.body == "api-root", "api prefix exact path failed")
expect_order({ "slash", "global1", "api", "global2", "api-handler" }, "api exact")
pipeline_order = {}
response, err = http_request("GET", pipeline_url .. "/apix")
assert(err == nil and response.status == 200 and response.body == "apix", "apix response failed")
expect_order({ "slash", "global1", "global2", "apix-handler" }, "prefix boundary")
print("prefix matching ok")

group_order = {}
local group_before = group_prefix_seen
response, err = http_request("GET", pipeline_url .. "/grp/items/9")
assert(err == nil and response.status == 200 and response.body == "group-item:9", "group route failed")
assert(group_prefix_seen == group_before + 1, "group prefix middleware count wrong")
assert(#group_order == 3 and group_order[1] == "group-use" and group_order[2] == "route-mw:9" and group_order[3] == "route-handler",
    "group order mismatch")
response, err = http_request("GET", pipeline_url .. "/grp/one")
assert(err == nil and response.body == "group-one", "group method helper failed")
response, err = http_request("GET", pipeline_url .. "/grp/nested/two")
assert(err == nil and response.body == "group-nested", "nested group route failed")
group_before = group_prefix_seen
response, err = http_request("GET", pipeline_url .. "/grp2/one")
assert(err == nil and response.body == "grp2", "grp2 response failed")
assert(group_prefix_seen == group_before, "group prefix matched /grp2")
print("route groups ok")

response, err = http_request("GET", pipeline_url .. "/state")
assert(err == nil and response.body == "grn", "req.state sharing failed: " .. tostring(response and response.body))
print("req.state ok")

response, err = http_request("GET", pipeline_url .. "/async/route")
assert(err == nil and response.status == 200 and response.body == "async:pong", "async middleware failed: " .. tostring(response and response.body))
print("async middleware ok")

response, err = http_request("GET", pipeline_url .. "/next-order")
assert(err == nil and response.body == "before,after:true,handler", "nonblocking next failed: " .. tostring(response and response.body))
print("next nonblocking ok")

response, err = http_request("GET", pipeline_url .. "/double-next")
assert(err == nil and response.body == "double:1:true:false", "repeated next failed: " .. tostring(response and response.body))
print("repeated next ok")

response, err = http_request("GET", pipeline_url .. "/late-next")
assert(err == nil and response.body == "late:false", "late next failed: " .. tostring(response and response.body))
print("late next ok")

response, err = http_request("GET", pipeline_url .. "/short/global")
assert(err == nil and response.status == 403 and response.body == "blocked-global", "global short-circuit failed")
assert(not short_handler_ran and not short_trailing_ran, "chain ran after global short-circuit")
response, err = http_request("GET", pipeline_url .. "/short/route")
assert(err == nil and response.status == 401 and response.body == "auth", "route short-circuit failed")
assert(not short_route_handler_ran, "handler ran after route short-circuit")
response, err = http_request("GET", pipeline_url .. "/short/after-next")
assert(err == nil and response.body == "after-next-send", "send after next failed: " .. tostring(response and response.body))
assert(not after_next_handler_ran, "downstream ran after send following next")
print("short-circuit ok")

local no_response_before = count_errors("http middleware", "handler returned without sending a response")
response, err = http_request("GET", pipeline_url .. "/no-response")
assert(err == nil and response.status == 500 and response.body == "internal server error", "no-response fallback failed")
assert(not no_response_handler_ran, "handler ran after no-response middleware")
assert(wait_for_error("http middleware", "handler returned without sending a response"), "no-response middleware error not reported")
assert(count_errors("http middleware", "handler returned without sending a response") > no_response_before, "no-response error count did not grow")
print("no-response fallback ok")

response, err = http_request("POST", pipeline_url .. "/any", "body")
assert(err == nil and response.body == "any:POST", "wildcard POST route failed")
response, err = http_request("GET", pipeline_url .. "/any")
assert(err == nil and response.body == "any:GET", "wildcard GET route failed")
response, err = http_request("POST", pipeline_url .. "/mw-helper", "x")
assert(err == nil and response.body == "helper:yes", "method helper route middleware failed")
response, err = http_request("GET", pipeline_url .. "/first")
assert(err == nil and response.body == "second", "duplicate route replacement changed")
response, err = http_request("GET", pipeline_url .. "/on-request")
assert(err == nil and response.status == 404 and response.body == "fallback:/on-request", "on_request fallback changed")
response, err = http_request("GET", pipeline_url .. "/stream-return")
assert(err == nil and response.status == 200 and response.body == "streamed-return", "handler stream return changed")
print("route and on_request compatibility ok")

local ws_opened = false
local ws_received = nil
local ws_error = nil
local ws_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(pipeline_server:port()) .. "/ws", {
    on_open = function(socket)
        ws_opened = true
        socket:send("hello")
    end,
    on_message = function(socket, message, binary)
        if not binary then
            ws_received = message
        end
    end,
    on_error = function(socket, err)
        ws_error = err
    end,
}))
assert(pump_until(function() return ws_received ~= nil or ws_error ~= nil end, 5.0), "ws timeout")
assert(ws_error == nil, "ws error: " .. tostring(ws_error and ws_error.message))
assert(ws_opened and ws_received == "ws:hello", "ws echo changed: " .. tostring(ws_received))
ws_client:close()
print("ws compatibility ok")

local error_log = {}
local error_server = assert(selenite.http.serve({ port = 0 }))
error_server:use("/err/next", function(req, res, next)
    next({ code = "E1", message = "nope" })
end)
error_server:use("/err/mw-throw", function(req, res, next)
    error("mw-throw-msg", 0)
end)
error_server:use("/err/replace", function(req, res, next)
    next("original-err")
end)
error_server:use("/err/propagate", function(req, res, next)
    next("keep-me")
end)
error_server:use("/err/unhandled", function(req, res, next)
    error("unhandled-mw-msg", 0)
end)
error_server:use("/err/err-mw-throw", function(req, res, next)
    next("seed-err")
end)
error_server:use(function(err, req, res, next)
    if type(err) == "table" then
        error_log[#error_log + 1] = "A:" .. req.path .. ":table:" .. tostring(err.code)
    else
        error_log[#error_log + 1] = "A:" .. req.path .. ":" .. type(err) .. ":" .. tostring(err)
    end
    if req.path == "/err/next" then
        res:status(400)
        res:send("next-handled:" .. tostring(err.code) .. ":" .. tostring(err.message))
        return
    end
    if req.path == "/err/mw-throw" or req.path == "/err/handler-throw" then
        res:status(500)
        res:send("thrown-handled:" .. tostring(err))
        return
    end
    if req.path == "/err/err-mw-throw" then
        error("err-mw-throw-msg", 0)
    end
    if req.path == "/err/replace" then
        next("replaced")
        return
    end
    next()
end)
error_server:use(function(err, req, res, next)
    error_log[#error_log + 1] = "B:" .. req.path .. ":" .. tostring(err)
    if req.path == "/err/propagate" then
        res:status(418)
        res:send("propagated:" .. tostring(err))
        return
    end
    if req.path == "/err/replace" then
        res:status(409)
        res:send("replaced:" .. tostring(err))
        return
    end
    if req.path == "/err/err-mw-throw" then
        res:status(500)
        res:send("err-mw-handled:" .. tostring(err))
        return
    end
    next()
end)
local err_handler_ran = false
error_server:get("/err/next", function(req, res)
    err_handler_ran = true
    res:send("no")
end)
error_server:get("/err/mw-throw", function(req, res)
    err_handler_ran = true
    res:send("no")
end)
error_server:get("/err/handler-throw", function(req, res)
    error("handler-throw-msg", 0)
end)
error_server:get("/err/replace", function(req, res)
    err_handler_ran = true
    res:send("no")
end)
error_server:get("/err/propagate", function(req, res)
    err_handler_ran = true
    res:send("no")
end)
error_server:get("/err/unhandled", function(req, res)
    err_handler_ran = true
    res:send("no")
end)
error_server:get("/err/err-mw-throw", function(req, res)
    err_handler_ran = true
    res:send("no")
end)
error_server:use("/stream/mw-error", function(req, res, next)
    res:status(200)
    res:header("content-type", "text/plain")
    res:write("partial-mw")
    error("stream-mw-error", 0)
end)
error_server:get("/stream/mw-error", function(req, res)
    res:send("no")
end)
error_server:get("/stream/handler-error", function(req, res)
    res:status(200)
    res:header("content-type", "text/plain")
    res:write("partial-handler")
    error("stream-handler-error", 0)
end)
error_server:use("/stream/mw-next-error", function(req, res, next)
    res:status(200)
    res:header("content-type", "text/plain")
    res:write("partial-next")
    next("late-stream-error")
end)
error_server:get("/stream/mw-next-error", function(req, res)
    res:send("no")
end)
local error_url = "http://127.0.0.1:" .. tostring(error_server:port())

error_log = {}
response, err = http_request("GET", error_url .. "/err/next")
assert(err == nil and response.status == 400 and response.body == "next-handled:E1:nope", "next(err) handling failed: " .. tostring(response and response.body))
assert(not err_handler_ran, "handler ran after next(err)")
assert(#error_log == 1 and error_log[1] == "A:/err/next:table:E1", "error middleware value not passed as-is")
print("error next(err) ok")

error_log = {}
response, err = http_request("GET", error_url .. "/err/mw-throw")
assert(err == nil and response.status == 500 and response.body == "thrown-handled:mw-throw-msg", "middleware throw handling failed")
assert(wait_for_error("http middleware", "mw-throw-msg"), "middleware throw source wrong")
assert(#error_log == 1 and error_log[1]:find("^A:/err/mw%-throw:string:mw%-throw%-msg$"), "middleware error order changed")
print("error middleware throw ok")

error_log = {}
response, err = http_request("GET", error_url .. "/err/handler-throw")
assert(err == nil and response.status == 500 and response.body == "thrown-handled:handler-throw-msg", "handler throw handling failed")
assert(wait_for_error("http handler", "handler-throw-msg"), "handler throw source wrong")
assert(#error_log == 1 and error_log[1]:find("^A:/err/handler%-throw:string:handler%-throw%-msg$"), "handler error order changed")
print("error handler throw ok")

error_log = {}
response, err = http_request("GET", error_url .. "/err/propagate")
assert(err == nil and response.status == 418 and response.body == "propagated:keep-me", "error propagation failed")
assert(#error_log == 2 and error_log[1] == "A:/err/propagate:string:keep-me" and error_log[2] == "B:/err/propagate:keep-me",
    "error propagation order wrong")
print("error propagation ok")

error_log = {}
response, err = http_request("GET", error_url .. "/err/replace")
assert(err == nil and response.status == 409 and response.body == "replaced:replaced", "error replacement failed")
assert(#error_log == 2 and error_log[1] == "A:/err/replace:string:original-err" and error_log[2] == "B:/err/replace:replaced",
    "error replacement order wrong")
print("error replacement ok")

error_log = {}
response, err = http_request("GET", error_url .. "/err/err-mw-throw")
assert(err == nil and response.status == 500 and response.body == "err-mw-handled:err-mw-throw-msg", "error middleware throw failed")
assert(wait_for_error("http middleware", "err-mw-throw-msg"), "error middleware throw source wrong")
assert(#error_log == 2 and error_log[1] == "A:/err/err-mw-throw:string:seed-err"
    and error_log[2] == "B:/err/err-mw-throw:err-mw-throw-msg", "error middleware throw order wrong")
print("error middleware error ok")

error_log = {}
response, err = http_request("GET", error_url .. "/err/unhandled")
assert(err == nil and response.status == 500 and response.body == "internal server error", "unhandled fallback failed: " .. tostring(response and response.body))
assert(wait_for_error("http middleware", "unhandled-mw-msg"), "unhandled middleware error not reported")
assert(#error_log == 2 and error_log[1] == "A:/err/unhandled:string:unhandled-mw-msg"
    and error_log[2] == "B:/err/unhandled:unhandled-mw-msg", "unhandled error chain order wrong")
print("unhandled fallback ok")

local expose_server = assert(selenite.http.serve({ port = 0, expose_errors = true }))
expose_server:use(function(err, req, res, next)
    next()
end)
expose_server:use("/boom", function(req, res, next)
    error("secret-mw-expose", 0)
end)
expose_server:get("/boom", function(req, res)
    res:send("no")
end)
expose_server:get("/boom-handler", function(req, res)
    error("secret-handler-expose", 0)
end)
local expose_url = "http://127.0.0.1:" .. tostring(expose_server:port())
response, err = http_request("GET", expose_url .. "/boom")
assert(err == nil and response.status == 500 and response.body == "secret-mw-expose", "expose middleware error body wrong: " .. tostring(response and response.body))
assert(wait_for_error("http middleware", "secret-mw-expose"), "expose middleware error not reported")
response, err = http_request("GET", expose_url .. "/boom-handler")
assert(err == nil and response.status == 500 and response.body == "secret-handler-expose", "expose handler error body wrong: " .. tostring(response and response.body))
assert(wait_for_error("http handler", "secret-handler-expose"), "expose handler error not reported")
print("expose_errors behavior ok")

error_log = {}
local stream_received = raw_stream_request(error_server:port(), "/stream/handler-error")
assert(stream_received:find("HTTP/1%.1 500") == nil, "stream handler error wrote 500")
assert(stream_received:find("internal server error", 1, true) == nil, "stream handler error wrote error body")
assert(#error_log == 0, "error middleware ran after stream handler error")
assert(wait_for_error("http handler", "stream-handler-error"), "stream handler error not reported")
error_log = {}
stream_received = raw_stream_request(error_server:port(), "/stream/mw-error")
assert(stream_received:find("HTTP/1%.1 500") == nil, "stream middleware error wrote 500")
assert(stream_received:find("internal server error", 1, true) == nil, "stream middleware error wrote error body")
assert(#error_log == 0, "error middleware ran after stream middleware error")
assert(wait_for_error("http middleware", "stream-mw-error"), "stream middleware error not reported")
error_log = {}
stream_received = raw_stream_request(error_server:port(), "/stream/mw-next-error")
assert(stream_received:find("HTTP/1%.1 500") == nil, "stream next error wrote 500")
assert(stream_received:find("internal server error", 1, true) == nil, "stream next error wrote error body")
assert(#error_log == 0, "error middleware ran after stream next error")
assert(wait_for_error("http middleware", "late-stream-error"), "stream next error not reported")
print("stream error abort ok")

local silent_sockets = {}
local silent_port = nil
local silent_listener = nil
for offset = 0, 50 do
    local candidate = 28200 + offset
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
assert(silent_listener ~= nil and silent_port ~= nil, "could not bind http middleware silent listener")
local close_middleware_started = false
local close_after_await = false
local close_handler_ran = false
local close_server = assert(selenite.http.serve({ port = 0, handler_timeout_ms = 5000 }))
close_server:use("/wait", function(req, res, next)
    close_middleware_started = true
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", { timeout_ms = 300 })
    local response, err = request:await()
    close_after_await = true
    next()
end)
close_server:get("/wait", function(req, res)
    close_handler_ran = true
    res:send("late")
end)
local close_url = "http://127.0.0.1:" .. tostring(close_server:port())
local close_result = {}
local close_request = selenite.http.get(close_url .. "/wait", function(response, err)
    close_result.response = response
    close_result.error = err
end)
assert(close_request ~= nil, "close test request returned nil")
assert(pump_until(function() return close_middleware_started end, 2.0), "close test middleware did not start")
assert(close_server:close() == true, "close server close returned false")
assert(pump_until(function() return close_result.response ~= nil or close_result.error ~= nil end, 5.0), "close test client did not settle")
close_request:close()
pump_until(function() return false end, 0.6)
assert(not close_after_await, "suspended middleware resumed after server close")
assert(not close_handler_ran, "later stage ran after server close")
print("server close cancellation ok")

local gc_server = assert(selenite.http.serve({ port = 0 }))
local function make_group_weak(server)
    local weak = setmetatable({}, { __mode = "v" })
    server:group("/gc-group", function(group)
        weak[1] = group
        group:get("/x", function(req, res)
            res:send("gx")
        end)
    end)
    return weak
end
local weak_group = make_group_weak(gc_server)
collectgarbage("collect")
collectgarbage("collect")
assert(weak_group[1] == nil, "group userdata was retained")
local function attach_gc_refs(server)
    local weak = setmetatable({}, { __mode = "v" })
    local mw = function(req, res, next)
        next()
    end
    local rmw = function(req, res, next)
        next()
    end
    local handler = function(req, res)
        res:send("gc")
    end
    local emw = function(err, req, res, next)
        next()
    end
    weak.mw = mw
    weak.rmw = rmw
    weak.handler = handler
    weak.emw = emw
    server:use("/gc", mw)
    server:use(emw)
    server:route("GET", "/gc", rmw, handler)
    return weak
end
local gc_weak = attach_gc_refs(gc_server)
collectgarbage("collect")
collectgarbage("collect")
assert(gc_weak.mw ~= nil and gc_weak.rmw ~= nil and gc_weak.handler ~= nil and gc_weak.emw ~= nil,
    "registered functions were released early")
assert(gc_server:close() == true, "gc server close returned false")
collectgarbage("collect")
collectgarbage("collect")
assert(gc_weak.mw == nil, "middleware reference leaked after close")
assert(gc_weak.rmw == nil, "route middleware reference leaked after close")
assert(gc_weak.handler == nil, "route handler reference leaked after close")
assert(gc_weak.emw == nil, "error middleware reference leaked after close")
print("registry cleanup ok")

for _, socket in ipairs(silent_sockets) do
    socket:close()
end
silent_listener:close()
pipeline_server:close()
target:close()
error_server:close()
expose_server:close()
pump_until(function() return false end, 0.05)
selenite.runtime.on_error(nil)
print("E2E_HTTP_MIDDLEWARE_OK")
