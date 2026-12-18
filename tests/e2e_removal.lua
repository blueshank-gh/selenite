local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function free_port()
    local probe = assert(selenite.http.serve("127.0.0.1", 0, {}))
    local port = probe:port()
    probe:close()
    return port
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

local server = assert(selenite.http.serve("127.0.0.1", 0, {}))
local base = "http://127.0.0.1:" .. tostring(server:port())
local ws_base = "ws://127.0.0.1:" .. tostring(server:port())

server:get("/gone", function(req, res)
    res:send("gone")
end)
local response, err = http_request("GET", base .. "/gone")
assert(err == nil and response.status == 200 and response.body == "gone", "initial route failed")
assert(server:get("/gone", nil) == server, "route removal did not return server")
response, err = http_request("GET", base .. "/gone")
assert(err == nil and response.status == 404, "GET route was not removed")
print("http get route removal ok")

server:post("/gone-false", function(req, res)
    res:send("post")
end)
response, err = http_request("POST", base .. "/gone-false", "x")
assert(err == nil and response.status == 200 and response.body == "post", "initial post route failed")
assert(server:post("/gone-false", false) == server, "false route removal did not return server")
response, err = http_request("POST", base .. "/gone-false", "x")
assert(err == nil and response.status == 404, "POST route was not removed with false")
print("http false route removal ok")

local middleware_ok = pcall(function()
    server:get("/gone", function(req, res, next)
        next()
    end, nil)
end)
assert(not middleware_ok, "route removal accepted middleware")
print("route removal middleware rejection ok")

server:route("*", "/wild", function(req, res)
    res:send("any:" .. req.method)
end)
response, err = http_request("GET", base .. "/wild")
assert(err == nil and response.status == 200 and response.body == "any:GET", "wildcard route failed")
assert(server:get("/wild", nil) == server, "wildcard server get removal did not return server")
response, err = http_request("GET", base .. "/wild")
assert(err == nil and response.status == 200 and response.body == "any:GET", "method removal removed wildcard route")
assert(server:route("*", "/wild", false) == server, "wildcard route removal did not return server")
response, err = http_request("GET", base .. "/wild")
assert(err == nil and response.status == 404, "wildcard route was not removed")
print("http wildcard route removal ok")

local group
assert(server:group("/grp", function(current)
    group = current
    current:get("/x", function(req, res)
        res:send("grp-x")
    end)
end) == server, "group creation did not return server")
response, err = http_request("GET", base .. "/grp/x")
assert(err == nil and response.status == 200 and response.body == "grp-x", "group route failed")
assert(group:get("/x", nil) == group, "group route removal did not return group")
response, err = http_request("GET", base .. "/grp/x")
assert(err == nil and response.status == 404, "group route was not removed")
print("group route removal ok")

local weak = setmetatable({}, { __mode = "v" })
do
    local function route_middleware(req, res, next)
        next()
    end
    local function route_handler(req, res)
        res:send("release")
    end
    weak.middleware = route_middleware
    weak.handler = route_handler
    server:route("GET", "/release", route_middleware, route_handler)
end
collectgarbage("collect")
collectgarbage("collect")
assert(weak.middleware ~= nil and weak.handler ~= nil, "route references released before removal")
assert(server:get("/release", nil) == server, "release route removal did not return server")
collectgarbage("collect")
collectgarbage("collect")
assert(weak.middleware == nil and weak.handler == nil, "route removal leaked references")
print("route removal cleanup ok")

local foo = assert(selenite.http.router())
foo:get("/drop", function(req, res)
    res:send("routed")
end)
assert(server:get("/r", foo) == server, "router mount did not return server")
response, err = http_request("GET", base .. "/r/drop")
assert(err == nil and response.status == 200 and response.body == "routed", "router route failed")
assert(foo:get("/drop", nil) == foo, "router route removal did not return router")
response, err = http_request("GET", base .. "/r/drop")
assert(err == nil and response.status == 200 and response.body == "routed", "router removal changed existing mount")
assert(server:get("/r/drop", nil) == server, "mounted router route removal did not return server")
response, err = http_request("GET", base .. "/r/drop")
assert(err == nil and response.status == 404, "mounted router route was not removed from server")
assert(server:get("/r2", foo) == server, "second router mount did not return server")
response, err = http_request("GET", base .. "/r2/drop")
assert(err == nil and response.status == 404, "removed router route was mounted later")
print("router route removal ok")

local ws_opened = false
local ws_received = nil
local ws_errors = {}
server:ws("/echo", {
    on_message = function(self, message)
        self:send("one:" .. message)
    end,
})
local ws_client = assert(selenite.ws.connect(ws_base .. "/echo", {
    on_open = function(self)
        ws_opened = true
        self:send("a")
    end,
    on_message = function(self, message)
        ws_received = message
    end,
    on_error = function(self, error)
        ws_errors[#ws_errors + 1] = error
    end,
}))
assert(pump_until(function() return ws_received ~= nil or #ws_errors > 0 end, 5.0), "ws route timed out")
assert(#ws_errors == 0 and ws_opened and ws_received == "one:a", "ws route failed")
ws_client:close()

ws_opened = false
ws_received = nil
ws_errors = {}
assert(server:ws("/echo", {
    on_message = function(self, message)
        self:send("two:" .. message)
    end,
}) == server, "ws route replacement did not return server")
ws_client = assert(selenite.ws.connect(ws_base .. "/echo", {
    on_open = function(self)
        ws_opened = true
        self:send("b")
    end,
    on_message = function(self, message)
        ws_received = message
    end,
    on_error = function(self, error)
        ws_errors[#ws_errors + 1] = error
    end,
}))
assert(pump_until(function() return ws_received ~= nil or #ws_errors > 0 end, 5.0), "replaced ws route timed out")
assert(#ws_errors == 0 and ws_opened and ws_received == "two:b", "ws route replacement failed")
ws_client:close()
pump_until(function() return false end, 0.05)

assert(server:ws("/echo", nil) == server, "ws route removal did not return server")
local removed_ws_opened = false
local removed_ws_error = nil
local removed_ws_client = assert(selenite.ws.connect(ws_base .. "/echo", {
    on_open = function()
        removed_ws_opened = true
    end,
    on_error = function(self, error)
        removed_ws_error = error
    end,
}))
assert(pump_until(function() return removed_ws_opened or removed_ws_error ~= nil end, 5.0), "removed ws route timed out")
assert(not removed_ws_opened and removed_ws_error ~= nil, "removed ws route still connected")
removed_ws_client:close()
assert(server:ws("/echo", false) == server, "idempotent ws route removal did not return server")
print("http ws route removal and replacement ok")

local clear_server_messages = 0
assert(server:ws("/clear", {
    on_message = function(self, message)
        clear_server_messages = clear_server_messages + 1
        self:send(message)
    end,
}) == server, "clear ws route registration did not return server")
local clear_messages = {}
local clear_client = assert(selenite.ws.connect(ws_base .. "/clear", {
    on_open = function(self)
        self:send("first")
    end,
    on_message = function(self, message)
        clear_messages[#clear_messages + 1] = message
        if #clear_messages == 1 then
            assert(self:on_message(nil) == self, "ws on_message clear did not return socket")
            assert(self:send("second") == true, "ws send after clear failed")
        end
    end,
}))
assert(pump_until(function() return clear_server_messages >= 2 end, 5.0), "ws clear route timed out")
pump_until(function() return false end, 0.05)
assert(#clear_messages == 1, "cleared ws on_message callback fired")
assert(clear_client:on_error(false) == clear_client, "ws on_error clear did not return socket")
assert(clear_client:on_close(nil) == clear_client, "ws on_close clear did not return socket")
clear_client:close()
print("ws callback clearing ok")

server:get("/clear-http", function(req, res)
    res:send("ok")
end)
local http_callback_hits = 0
local cleared_request = selenite.http.get(base .. "/clear-http", function()
    http_callback_hits = http_callback_hits + 1
end)
assert(cleared_request ~= nil, "clear request returned nil")
assert(cleared_request:on_response(nil) == cleared_request, "http on_response clear did not return request")
assert(cleared_request:on_error(false) == cleared_request, "http on_error clear did not return request")
response, err = selenite.util.await(function()
    return cleared_request:await()
end, 5.0)
assert(err == nil and response.status == 200 and response.body == "ok", "cleared http request await failed")
assert(http_callback_hits == 0, "cleared http callback fired")
print("http request callback clearing ok")

local raw_port = free_port()
local raw_server_messages = 0
local raw_listener = assert(selenite.raw.tcp_listen("127.0.0.1", raw_port, {
    on_accept = function(self, socket)
        socket:on_data(function(connection, chunk)
            raw_server_messages = raw_server_messages + 1
            connection:send(chunk)
        end)
    end,
}))
selenite.util.sleep(0.05)
local raw_messages = {}
local raw_client = assert(selenite.raw.tcp_connect("127.0.0.1", raw_port, {
    on_connect = function(self)
        self:send("one")
    end,
    on_data = function(self, chunk)
        raw_messages[#raw_messages + 1] = chunk
        if #raw_messages == 1 then
            assert(self:on_data(nil) == self, "raw on_data clear did not return socket")
            assert(self:send("two") == true, "raw send after clear failed")
        end
    end,
}))
assert(pump_until(function() return raw_server_messages >= 2 end, 5.0), "raw clear echo timed out")
pump_until(function() return false end, 0.05)
assert(#raw_messages == 1, "cleared raw on_data callback fired")
assert(raw_client:on_error(false) == raw_client, "raw on_error clear did not return socket")
assert(raw_client:on_close(nil) == raw_client, "raw on_close clear did not return socket")
assert(raw_listener:on_accept(false) == raw_listener, "raw listener on_accept clear did not return listener")
raw_client:close()
raw_listener:close()
print("raw callback clearing ok")

server:close()
pump_until(function() return false end, 0.05)
print("E2E_REMOVAL_OK")
