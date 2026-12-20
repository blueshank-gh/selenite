local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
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

local server = assert(selenite.http.serve({ port = 0 }))
local trace = {}
local global_hits = 0
local foo_hits = 0
local admin_hits = 0
local mount_hits = 0

assert(server:use(function(req, res, next)
    global_hits = global_hits + 1
    trace[#trace + 1] = "global"
    next()
end) == server, "server use did not return server")

local foo = assert(selenite.http.router())
assert(foo:use(function(req, res, next)
    foo_hits = foo_hits + 1
    trace[#trace + 1] = "foo"
    req.state.foo = true
    next()
end) == foo, "router use did not return router")
assert(foo:use("/admin", function(req, res, next)
    admin_hits = admin_hits + 1
    trace[#trace + 1] = "admin"
    next()
end) == foo, "router prefix use did not return router")
assert(foo:use(function(err, req, res, next)
    res:status(500)
    res:send("router-error:" .. tostring(err))
end) == foo, "router error use did not return router")

assert(foo:get("/bar", function(req, res)
    res:send("foo-bar:" .. req.path .. ":" .. tostring(req.state.foo))
end) == foo, "router get did not return router")
assert(foo:get("/admin/:id", function(req, res)
    res:send("admin:" .. tostring(req.params.id) .. ":" .. req.path)
end) == foo, "router param route did not return router")
assert(foo:get("/administrator", function(req, res)
    res:send("administrator")
end) == foo, "router administrator route did not return router")
assert(foo:get("/chain", function(req, res, next)
    trace[#trace + 1] = "route"
    next()
end, function(req, res)
    trace[#trace + 1] = "handler"
    res:send(table.concat(trace, ","))
end) == foo, "router route middleware did not return router")
assert(foo:get("/", function(req, res)
    res:send("foo-root:" .. req.path)
end) == foo, "router root route did not return router")
assert(foo:get("/boom", function(req, res)
    error("router-boom", 0)
end) == foo, "router boom route did not return router")
assert(foo:post("/submit", function(req, res)
    res:send("submit:" .. req.body)
end) == foo, "router post did not return router")
assert(foo:route("*", "/any", function(req, res)
    res:send("any:" .. req.method)
end) == foo, "router wildcard route did not return router")

assert(server:get("/foo", foo) == server, "server get router mount did not return server")
assert(server:route("*", "/api", foo) == server, "server wildcard router mount did not return server")
assert(server:get("/scoped", function(req, res, next)
    mount_hits = mount_hits + 1
    trace[#trace + 1] = "mount"
    next()
end, foo) == server, "server mount middleware did not return server")

server:get("/bar", function(req, res)
    res:send("server-bar:" .. req.path)
end)
server:get("/fooish", function(req, res)
    res:send("fooish")
end)
server:get("/foo/other", function(req, res)
    res:send("foo-other")
end)
server:get("/outside-boom", function(req, res)
    error("outside-boom", 0)
end)
server:get("/profile/:name/:tab?/?", function(req, res)
    res:send("profile:" .. tostring(req.params.name) .. ":" .. tostring(req.params.tab))
end)
server:get("/optional/:id?/tail", function(req, res)
    res:send("optional:" .. tostring(req.params.id))
end)
server:get("/slash/?", function(req, res)
    res:send("slash")
end)
server:get("/priority/:id?", function(req, res)
    res:send("param:" .. tostring(req.params.id or ""))
end)
server:get("/priority", function(req, res)
    res:send("literal")
end)
server:get("/groups{/:name}{/:tab}", function(req, res)
    res:send("groups:" .. tostring(req.params.name) .. ":" .. tostring(req.params.tab))
end)
server:get("/whole{/:name/:tab}", function(req, res)
    res:send("whole:" .. tostring(req.params.name) .. ":" .. tostring(req.params.tab))
end)
server:get("/nested{/:one{/:two}}", function(req, res)
    res:send("nested:" .. tostring(req.params.one) .. ":" .. tostring(req.params.two))
end)
server:get("/brace-slash{/}", function(req, res)
    res:send("brace-slash")
end)
server:get("/group-priority{/:id}", function(req, res)
    res:send("group:" .. tostring(req.params.id or ""))
end)
server:get("/group-priority/:id", function(req, res)
    res:send("required:" .. tostring(req.params.id))
end)
server:get("/unclosed{/tail", function(req, res)
    res:send("unclosed")
end)

local base_url = "http://127.0.0.1:" .. tostring(server:port())

local function reset_trace()
    trace = {}
end

local function expect_trace(expected, label)
    assert(table.concat(trace, ",") == expected, label .. ": " .. table.concat(trace, ","))
end

reset_trace()
local foo_before = foo_hits
local response, err = http_request("GET", base_url .. "/foo/bar")
assert(err == nil and response.status == 200 and response.body == "foo-bar:/foo/bar:true", "mounted route failed: " .. tostring(response and response.body))
assert(foo_hits == foo_before + 1, "mounted router middleware count wrong")
expect_trace("global,foo", "mounted route trace")
print("mounted router route ok")

reset_trace()
foo_before = foo_hits
response, err = http_request("GET", base_url .. "/bar")
assert(err == nil and response.status == 200 and response.body == "server-bar:/bar", "sibling route failed: " .. tostring(response and response.body))
assert(foo_hits == foo_before, "router middleware ran outside router")
expect_trace("global", "sibling route trace")
print("router middleware scope ok")

reset_trace()
foo_before = foo_hits
response, err = http_request("GET", base_url .. "/fooish")
assert(err == nil and response.status == 200 and response.body == "fooish", "prefix boundary route failed")
assert(foo_hits == foo_before, "router middleware matched /fooish")
expect_trace("global", "prefix boundary trace")

reset_trace()
foo_before = foo_hits
response, err = http_request("GET", base_url .. "/foo/other")
assert(err == nil and response.status == 200 and response.body == "foo-other", "direct route under mount prefix failed")
assert(foo_hits == foo_before, "router middleware ran for direct route under mount prefix")
print("router mount prefix boundary ok")

reset_trace()
foo_before = foo_hits
response, err = http_request("GET", base_url .. "/foo")
assert(err == nil and response.status == 200 and response.body == "foo-root:/foo", "router root route failed: " .. tostring(response and response.body))
assert(foo_hits == foo_before + 1, "router root middleware count wrong")
print("router root route ok")

reset_trace()
local admin_before = admin_hits
foo_before = foo_hits
response, err = http_request("GET", base_url .. "/foo/admin/42")
assert(err == nil and response.status == 200 and response.body == "admin:42:/foo/admin/42", "router param route failed: " .. tostring(response and response.body))
assert(foo_hits == foo_before + 1 and admin_hits == admin_before + 1, "router prefix middleware count wrong")
expect_trace("global,foo,admin", "router prefix trace")

reset_trace()
admin_before = admin_hits
response, err = http_request("GET", base_url .. "/foo/administrator")
assert(err == nil and response.status == 200 and response.body == "administrator", "router administrator route failed")
assert(admin_hits == admin_before, "router prefix middleware matched /administrator")
print("router prefix middleware ok")

reset_trace()
response, err = http_request("GET", base_url .. "/foo/chain")
assert(err == nil and response.status == 200 and response.body == "global,foo,route,handler", "router middleware order failed: " .. tostring(response and response.body))
print("router middleware order ok")

reset_trace()
local mount_before = mount_hits
foo_before = foo_hits
response, err = http_request("GET", base_url .. "/scoped/bar")
assert(err == nil and response.status == 200 and response.body == "foo-bar:/scoped/bar:true", "mount middleware route failed")
assert(mount_hits == mount_before + 1 and foo_hits == foo_before + 1, "mount middleware count wrong")
expect_trace("global,mount,foo", "mount middleware trace")
print("mount route middleware ok")

foo_before = foo_hits
response, err = http_request("GET", base_url .. "/api/bar")
assert(err == nil and response.status == 200 and response.body == "foo-bar:/api/bar:true", "reused router mount failed")
assert(foo_hits == foo_before + 1, "reused router middleware count wrong")
response, err = http_request("POST", base_url .. "/api/submit", "hello")
assert(err == nil and response.status == 200 and response.body == "submit:hello", "wildcard mount post failed")
response, err = http_request("POST", base_url .. "/api/any", "x")
assert(err == nil and response.status == 200 and response.body == "any:POST", "wildcard mount wildcard route failed")
response, err = http_request("GET", base_url .. "/api/any")
assert(err == nil and response.status == 200 and response.body == "any:GET", "wildcard mount get failed")
print("reused router and wildcard mount ok")

foo_before = foo_hits
response, err = http_request("POST", base_url .. "/foo/submit", "hello")
assert(err == nil and response.status == 404, "get mount served post route")
assert(foo_hits == foo_before, "router middleware ran for filtered post route")
print("router mount method filter ok")

response, err = http_request("GET", base_url .. "/foo/boom")
assert(err == nil and response.status == 500 and response.body == "router-error:router-boom", "router error middleware failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/outside-boom")
assert(err == nil and response.status == 500 and response.body == "internal server error", "router error middleware leaked outside router: " .. tostring(response and response.body))
print("router error middleware scope ok")

foo:get("/late", function(req, res)
    res:send("late")
end)
response, err = http_request("GET", base_url .. "/foo/late")
assert(err == nil and response.status == 404, "router mount changed after mount")
print("router mount snapshot ok")

response, err = http_request("GET", base_url .. "/profile/alice")
assert(err == nil and response.status == 200 and response.body == "profile:alice:nil", "optional param omitted failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/profile/alice/")
assert(err == nil and response.status == 200 and response.body == "profile:alice:nil", "optional trailing slash failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/profile/alice/with_replies")
assert(err == nil and response.status == 200 and response.body == "profile:alice:with_replies", "optional param present failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/profile/alice/with_replies/")
assert(err == nil and response.status == 200 and response.body == "profile:alice:with_replies", "optional param trailing slash failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/profile/alice/with_replies/extra")
assert(err == nil and response.status == 404, "optional route accepted extra segment")
response, err = http_request("GET", base_url .. "/optional/tail")
assert(err == nil and response.status == 200 and response.body == "optional:nil", "optional middle param omitted failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/optional/42/tail")
assert(err == nil and response.status == 200 and response.body == "optional:42", "optional middle param present failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/slash")
assert(err == nil and response.status == 200 and response.body == "slash", "optional slash route without slash failed")
response, err = http_request("GET", base_url .. "/slash/")
assert(err == nil and response.status == 200 and response.body == "slash", "optional slash route with slash failed")
response, err = http_request("GET", base_url .. "/priority")
assert(err == nil and response.status == 200 and response.body == "literal", "literal route did not beat optional param route")
response, err = http_request("GET", base_url .. "/priority/7")
assert(err == nil and response.status == 200 and response.body == "param:7", "optional param route failed")
print("optional route params and slash ok")

response, err = http_request("GET", base_url .. "/groups")
assert(err == nil and response.status == 200 and response.body == "groups:nil:nil", "optional group omitted failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/groups/alice")
assert(err == nil and response.status == 200 and response.body == "groups:alice:nil", "first optional group failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/groups/alice/with_replies")
assert(err == nil and response.status == 200 and response.body == "groups:alice:with_replies", "both optional groups failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/whole")
assert(err == nil and response.status == 200 and response.body == "whole:nil:nil", "whole optional group omitted failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/whole/alice/with_replies")
assert(err == nil and response.status == 200 and response.body == "whole:alice:with_replies", "whole optional group included failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/whole/alice")
assert(err == nil and response.status == 404, "whole optional group accepted partial contents")
response, err = http_request("GET", base_url .. "/nested")
assert(err == nil and response.status == 200 and response.body == "nested:nil:nil", "nested group root failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/nested/one")
assert(err == nil and response.status == 200 and response.body == "nested:one:nil", "nested group inner failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/nested/one/two")
assert(err == nil and response.status == 200 and response.body == "nested:one:two", "nested group full failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/nested/one/two/three")
assert(err == nil and response.status == 404, "nested group accepted extra segment")
response, err = http_request("GET", base_url .. "/brace-slash")
assert(err == nil and response.status == 200 and response.body == "brace-slash", "brace slash group without slash failed")
response, err = http_request("GET", base_url .. "/brace-slash/")
assert(err == nil and response.status == 200 and response.body == "brace-slash", "brace slash group with slash failed")
response, err = http_request("GET", base_url .. "/group-priority")
assert(err == nil and response.status == 200 and response.body == "group:", "optional group route fallback failed: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/group-priority/7")
assert(err == nil and response.status == 200 and response.body == "required:7", "required route did not beat optional group route: " .. tostring(response and response.body))
response, err = http_request("GET", base_url .. "/unclosed%7B/tail")
assert(err == nil and response.status == 200 and response.body == "unclosed", "unclosed brace literal fallback failed: " .. tostring(response and response.body))
print("optional route groups ok")

local weak = setmetatable({}, { __mode = "v" })
do
    local temp = assert(selenite.http.router())
    local function temp_middleware(req, res, next)
        next()
    end
    local function temp_error_middleware(err, req, res, next)
        next(err)
    end
    local function temp_route_middleware(req, res, next)
        next()
    end
    local function temp_handler(req, res)
        res:send("temp")
    end
    temp:use(temp_middleware)
    temp:use(temp_error_middleware)
    temp:get("/gc", temp_route_middleware, temp_handler)
    weak.middleware = temp_middleware
    weak.error_middleware = temp_error_middleware
    weak.route_middleware = temp_route_middleware
    weak.handler = temp_handler
end
collectgarbage("collect")
collectgarbage("collect")
selenite.runtime()
collectgarbage("collect")
assert(weak.middleware == nil and weak.error_middleware == nil and weak.route_middleware == nil and weak.handler == nil,
    "router references leaked after collection")
print("router registry cleanup ok")

local mounted_weak = setmetatable({}, { __mode = "v" })
do
    local mounted = assert(selenite.http.router())
    local function mounted_middleware(req, res, next)
        req.state.mounted = "yes"
        next()
    end
    local function mounted_handler(req, res)
        res:send("mounted-gc:" .. tostring(req.state.mounted))
    end
    mounted:use(mounted_middleware)
    mounted:get("/gc", mounted_handler)
    assert(server:get("/gc", mounted) == server, "mounted gc router did not return server")
    mounted_weak.router = mounted
    mounted_weak.middleware = mounted_middleware
    mounted_weak.handler = mounted_handler
end
collectgarbage("collect")
collectgarbage("collect")
assert(mounted_weak.router == nil, "mounted router was not collected")
assert(mounted_weak.middleware ~= nil and mounted_weak.handler ~= nil, "server did not retain mounted callbacks")
response, err = http_request("GET", base_url .. "/gc/gc")
assert(err == nil and response.status == 200 and response.body == "mounted-gc:yes", "mounted router failed after collection")
print("mounted router gc survival ok")

server:close()
pump_until(function() return false end, 0.05)
collectgarbage("collect")
collectgarbage("collect")
selenite.runtime()
collectgarbage("collect")
assert(mounted_weak.middleware == nil and mounted_weak.handler == nil, "server leaked mounted router callbacks after close")
print("mounted router close cleanup ok")
print("E2E_HTTP_ROUTER_OK")
