local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function fetch(method, url, options, timeout)
    local opts = {}
    if options then
        for key, value in pairs(options) do
            opts[key] = value
        end
    end
    opts.verify_tls = false
    if opts.http_version == nil then
        opts.http_version = "2"
    end
    local result = {}
    local function callback(response, err)
        result.response = response
        result.error = err
    end
    local request
    if method == "POST" then
        request = selenite.http.post(url, callback, opts)
    elseif method == "HEAD" then
        request = selenite.http.head(url, callback, opts)
    else
        request = selenite.http.get(url, callback, opts)
    end
    assert(request ~= nil, method .. " request returned nil")
    assert(pump_until(function() return result.response ~= nil or result.error ~= nil end, timeout or 5.0),
        method .. " request timed out")
    request:close()
    return result.response, result.error
end

local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
end

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
if not cert_path or cert_path == "" or not key_path or key_path == "" then
    print("http2 skipped: no fixture path")
    print("E2E_HTTP2_OK")
    return
end
local cert = read_pem(cert_path)
local key = read_pem(key_path)

local function create_server()
    local instance, instance_error = selenite.http.serve("127.0.0.1", 0, {
        tls = true,
        cert_pem = cert,
        key_pem = key,
        on_request = function(req, res)
            if req.path == "/echo" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:header("x-echo", req.http_version)
                res:send(table.concat({
                    req.http_version,
                    req.method,
                    req.path,
                    req.query.value or "",
                    req.headers["x-custom"] or "",
                    req.cookies.session or "",
                    req.headers.host or "",
                }, "|"))
            elseif req.path == "/post" then
                res:status(200)
                res:send("post:" .. req.body .. ":v=" .. req.http_version)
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
                local chunk = string.rep("h", 65536)
                for _ = 1, 24 do
                    while true do
                        local ok, write_err = res:write(chunk)
                        if ok then
                            break
                        end
                        if write_err == "queue_full" then
                            local drained, drain_err = res:drain()
                            assert(drained, tostring(drain_err))
                        else
                            error("h2 write failed: " .. tostring(write_err))
                        end
                    end
                end
                res:finish()
            elseif req.path == "/head" then
                res:status(200)
                res:header("x-head", "1")
                res:send("hello")
            elseif req.path == "/no-content" then
                res:status(204)
                res:send("ignored")
            elseif req.path == "/not-modified" then
                res:status(304)
                res:send("ignored")
            elseif req.path == "/json" then
                res:json({ ok = true, version = req.http_version })
            elseif req.path == "/error" then
                error("secret-h2-handler-detail")
            else
                res:status(404)
                res:send("not found")
            end
        end,
    })
    if instance ~= nil then
        instance:get("/users/:id", function(req, res)
            res:json({
                id = req.params.id,
                q = req.query.a or "",
                header = req.headers["x-custom"] or "",
                cookie = req.cookies.session or "",
                version = req.http_version,
            })
        end)
    end
    return instance, instance_error
end

local server, server_error = create_server()
if server == nil then
    assert(server_error == "tls_unavailable", "http2 tls serve error: " .. tostring(server_error))
    print("http2 skipped: tls unavailable")
    print("E2E_HTTP2_OK")
    return
end
local h1_server = assert(create_server())

local base = "https://127.0.0.1:" .. tostring(server:port())
local h1_base = "https://127.0.0.1:" .. tostring(h1_server:port())

local h2_echo, h2_echo_error = fetch("GET", base .. "/echo?value=abc", {
    headers = {
        ["x-custom"] = "yes",
        cookie = "session=abc",
    },
})
assert(h2_echo_error == nil, "h2 echo error: " .. tostring(h2_echo_error and h2_echo_error.code))
assert(h2_echo.status == 200, "h2 echo status: " .. tostring(h2_echo.status))
assert(h2_echo.http_version == "2", "h2 echo client version: " .. tostring(h2_echo.http_version))
assert(h2_echo.headers["x-echo"] == "2", "h2 echo response header")
local expected_prefix = "2|GET|/echo|abc|yes|abc|127.0.0.1:"
assert(h2_echo.body:sub(1, #expected_prefix) == expected_prefix,
    "h2 echo body: " .. tostring(h2_echo.body))
print("http2 alpn h2 negotiation and request fields ok")

local auto_echo, auto_echo_error = fetch("GET", base .. "/echo", { http_version = "auto" })
assert(auto_echo_error == nil, "auto echo error: " .. tostring(auto_echo_error and auto_echo_error.code))
assert(auto_echo.http_version == "2", "auto TLS version: " .. tostring(auto_echo.http_version))
assert(auto_echo.body:sub(1, 5) == "2|GET", "auto TLS request version: " .. tostring(auto_echo.body))
print("http2 default TLS negotiation ok")

local h1_echo, h1_echo_error = fetch("GET", h1_base .. "/echo?value=v11", {
    http_version = "1.1",
    headers = { ["x-custom"] = "h1" },
})
assert(h1_echo_error == nil, "h1 echo error: " .. tostring(h1_echo_error and h1_echo_error.code))
assert(h1_echo.http_version == "1.1", "h1 client version: " .. tostring(h1_echo.http_version))
assert(h1_echo.body:sub(1, 13) == "1.1|GET|/echo", "h1 echo body: " .. tostring(h1_echo.body))
print("http1.1 fallback over TLS ok")

local users, users_error = fetch("GET", base .. "/users/42?a=7", {
    headers = {
        ["x-custom"] = "route",
        cookie = "session=route-cookie",
    },
})
assert(users_error == nil, "users error: " .. tostring(users_error and users_error.code))
assert(users.status == 200, "users status: " .. tostring(users.status))
local decoded_users, decode_error = selenite.codecs.json.decode(users.body)
assert(decode_error == nil, "users json error")
assert(decoded_users.id == "42" and decoded_users.q == "7", "users params/query")
assert(decoded_users.header == "route" and decoded_users.cookie == "route-cookie", "users headers/cookies")
assert(decoded_users.version == "2", "users version: " .. tostring(decoded_users.version))
print("http2 route params query headers cookies json ok")

local users_h1, users_h1_error = fetch("GET", h1_base .. "/users/42?a=7", {
    http_version = "1.1",
    headers = {
        ["x-custom"] = "route",
        cookie = "session=route-cookie",
    },
})
assert(users_h1_error == nil, "users h1 error")
local decoded_users_h1 = assert(selenite.codecs.json.decode(users_h1.body))
assert(decoded_users_h1.id == "42" and decoded_users_h1.q == "7"
    and decoded_users_h1.header == "route" and decoded_users_h1.cookie == "route-cookie"
    and decoded_users_h1.version == "1.1", "users h1 parity")

local post_h2, post_h2_error = fetch("POST", base .. "/post", { body = "hello-body" })
assert(post_h2_error == nil, "post h2 error: " .. tostring(post_h2_error and post_h2_error.code))
assert(post_h2.status == 200 and post_h2.body == "post:hello-body:v=2",
    "post h2 body: " .. tostring(post_h2.body))
local post_h1, post_h1_error = fetch("POST", h1_base .. "/post", {
    http_version = "1.1",
    body = "hello-body",
})
assert(post_h1_error == nil, "post h1 error")
assert(post_h1.body == "post:hello-body:v=1.1", "post h1 body: " .. tostring(post_h1.body))
print("http2 POST body ok")

local stream_h2, stream_h2_error = fetch("GET", base .. "/stream")
assert(stream_h2_error == nil, "stream h2 error: " .. tostring(stream_h2_error and stream_h2_error.code))
assert(stream_h2.status == 200, "stream h2 status: " .. tostring(stream_h2.status))
assert(stream_h2.headers["x-stream"] == "yes", "stream h2 header")
assert(stream_h2.body == "one-two-three", "stream h2 body: " .. tostring(stream_h2.body))
assert(stream_h2.http_version == "2", "stream h2 version")
print("http2 streaming ok")

local drain_h2, drain_h2_error = fetch("GET", base .. "/drain", nil, 10.0)
assert(drain_h2_error == nil, "drain h2 error: " .. tostring(drain_h2_error and drain_h2_error.code))
assert(drain_h2.status == 200, "drain h2 status")
assert(#drain_h2.body == 24 * 65536, "drain h2 body size: " .. tostring(#drain_h2.body))
assert(drain_h2.body:sub(1, 4) == "hhhh", "drain h2 body prefix")
print("http2 backpressure drain ok")

local json_h2, json_h2_error = fetch("GET", base .. "/json")
assert(json_h2_error == nil, "json h2 error")
local decoded_json = assert(selenite.codecs.json.decode(json_h2.body))
assert(json_h2.headers["content-type"] == "application/json", "json content type")
assert(decoded_json.ok == true and decoded_json.version == "2", "json h2 body")

local head_h2, head_h2_error = fetch("HEAD", base .. "/head")
assert(head_h2_error == nil, "head h2 error")
assert(head_h2.status == 200, "head h2 status: " .. tostring(head_h2.status))
assert(head_h2.headers["x-head"] == "1", "head h2 header")
assert(head_h2.body == "", "head h2 body: " .. tostring(head_h2.body))

local status204, status204_error = fetch("GET", base .. "/no-content")
assert(status204_error == nil, "204 h2 error")
assert(status204.status == 204 and status204.body == "", "204 h2 response")

local status304, status304_error = fetch("GET", base .. "/not-modified")
assert(status304_error == nil, "304 h2 error")
assert(status304.status == 304 and status304.body == "", "304 h2 response")
print("http2 no-body rules ok")

local missing, missing_error = fetch("GET", base .. "/missing")
assert(missing_error == nil, "missing h2 error")
assert(missing.status == 404 and missing.body == "not found", "missing h2 response")

local handler_error, handler_error_result = fetch("GET", base .. "/error")
assert(handler_error_result == nil, "error h2 transport error: " .. tostring(handler_error_result and handler_error_result.code))
assert(handler_error.status == 500, "error h2 status: " .. tostring(handler_error.status))
assert(handler_error.body == "internal server error", "error h2 body: " .. tostring(handler_error.body))
print("http2 error mapping ok")

local rpc_server, rpc_server_error = selenite.rpc.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    methods = {
        ["math.add"] = function(params)
            return params[1] + params[2]
        end,
        ["math.add_async"] = function(params)
            local promise = selenite.util.promise(function()
                return params[1] * params[2]
            end)
            return promise:await()
        end,
    },
})
assert(rpc_server ~= nil, "rpc h2 server error: " .. tostring(rpc_server_error))
local rpc_url = "https://127.0.0.1:" .. tostring(rpc_server:port()) .. "/"
local rpc_client_h2 = assert(selenite.rpc.client(rpc_url, {
    verify_tls = false,
    http_version = "2",
}))
local add_result, add_error = selenite.util.await(function()
    local call = rpc_client_h2:call("math.add", { 2, 3 })
    local result, err = call:await()
    call:close()
    return result, err
end, 5.0)
assert(add_error == nil, "rpc h2 call error: " .. tostring(add_error and add_error.code))
assert(add_result == 5, "rpc h2 result: " .. tostring(add_result))
rpc_client_h2:close()

local rpc_client_auto = assert(selenite.rpc.client(rpc_url, { verify_tls = false }))
local mul_result, mul_error = selenite.util.await(function()
    local call = rpc_client_auto:call("math.add_async", { 4, 6 })
    local result, err = call:await()
    call:close()
    return result, err
end, 5.0)
assert(mul_error == nil, "rpc auto call error: " .. tostring(mul_error and mul_error.code))
assert(mul_result == 24, "rpc auto result: " .. tostring(mul_result))
rpc_client_auto:close()
rpc_server:close()
print("http2 rpc server ok")

local silent_sockets = {}
local silent_listener = nil
local silent_port = nil
for offset = 0, 50 do
    local candidate = 28700 + offset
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
assert(silent_listener ~= nil and silent_port ~= nil, "could not bind http2 silent listener")
local timeout_server = assert(selenite.http.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    handler_timeout_ms = 300,
    on_request = function(req, res)
        if req.path == "/timeout" then
            local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", {
                timeout_ms = 5000,
            })
            request:await()
            res:status(200)
            res:send("too-late")
        else
            res:status(200)
            res:send("alive:" .. req.http_version)
        end
    end,
}))
local timeout_base = "https://127.0.0.1:" .. tostring(timeout_server:port())
local timeout_started = selenite.util.now()
local timeout_response, timeout_error = fetch("GET", timeout_base .. "/timeout", nil, 5.0)
assert(timeout_response == nil, "h2 handler timeout unexpectedly completed")
assert(timeout_error ~= nil, "h2 handler timeout missing error")
assert(selenite.util.now() - timeout_started < 2.0, "h2 handler timeout took too long")
local alive_response, alive_error = fetch("GET", timeout_base .. "/alive")
assert(alive_error == nil, "h2 alive error: " .. tostring(alive_error and alive_error.code))
assert(alive_response ~= nil and alive_response.body == "alive:2",
    "h2 timeout did not isolate stream: " .. tostring(alive_response and alive_response.body))
timeout_server:close()
print("http2 handler timeout ok")

local h1_only, h1_only_error = selenite.http.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    http2 = false,
    on_request = function(req, res)
        res:status(200)
        res:send("h1-only:" .. req.http_version)
    end,
})
assert(h1_only ~= nil, "http2=false server error: " .. tostring(h1_only_error))
local h1_only_base = "https://127.0.0.1:" .. tostring(h1_only:port())
local h1_only_response, h1_only_fetch_error = fetch("GET", h1_only_base .. "/", { http_version = "auto" })
assert(h1_only_fetch_error == nil, "http2=false fetch error: " .. tostring(h1_only_fetch_error and h1_only_fetch_error.code))
assert(h1_only_response.http_version == "1.1", "http2=false negotiated: " .. tostring(h1_only_response.http_version))
assert(h1_only_response.body == "h1-only:1.1", "http2=false body: " .. tostring(h1_only_response.body))
h1_only:close()
print("http2 false option ok")

local pressure_server, pressure_server_error = selenite.http.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    max_concurrent_streams = 8,
    max_header_list_size = 16384,
    stream_buffer_bytes = 65536,
    write_high_water = 131072,
    shutdown_timeout_ms = 500,
    on_request = function(req, res)
        res:status(200)
        res:header("content-type", "application/octet-stream")
        local chunk = string.rep("p", 65536)
        for _ = 1, 32 do
            while true do
                local ok, write_err = res:write(chunk)
                if ok then
                    break
                end
                if write_err == "queue_full" then
                    local drained, drain_err = res:drain()
                    assert(drained, tostring(drain_err))
                else
                    error("pressure write failed: " .. tostring(write_err))
                end
            end
        end
        res:finish()
    end,
})
assert(pressure_server ~= nil, "pressure server error: " .. tostring(pressure_server_error))
local pressure_base = "https://127.0.0.1:" .. tostring(pressure_server:port())
local pressure_response, pressure_fetch_error = fetch("GET", pressure_base .. "/", nil, 10.0)
assert(pressure_fetch_error == nil, "pressure fetch error: " .. tostring(pressure_fetch_error and pressure_fetch_error.code))
assert(pressure_response.http_version == "2", "pressure fetch version: " .. tostring(pressure_response.http_version))
assert(#pressure_response.body == 32 * 65536, "pressure body size: " .. tostring(#pressure_response.body))
pressure_server:close()
print("http2 pressure options and drain ok")

local closing_started = false
local closing_server, closing_server_error = selenite.http.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    shutdown_timeout_ms = 500,
    handler_timeout_ms = 5000,
    on_request = function(req, res)
        closing_started = true
        local request = selenite.http.get("http://127.0.0.1:" .. tostring(silent_port) .. "/", {
            timeout_ms = 5000,
        })
        request:await()
        res:status(200)
        res:send("too-late")
    end,
})
assert(closing_server ~= nil, "closing h2 server error: " .. tostring(closing_server_error))
local closing_base = "https://127.0.0.1:" .. tostring(closing_server:port())
local closing_result = {}
local closing_request = assert(selenite.http.get(closing_base .. "/pending", function(response, err)
    closing_result.response = response
    closing_result.error = err
end, { verify_tls = false, http_version = "2" }))
assert(pump_until(function() return closing_started end, 3.0), "closing h2 handler started")
local close_started = selenite.util.now()
closing_server:close()
assert(selenite.util.now() - close_started < 1.5, "h2 server close blocked too long")
assert(pump_until(function() return closing_result.response ~= nil or closing_result.error ~= nil end, 5.0),
    "h2 server close did not settle pending request")
assert(closing_result.error ~= nil, "h2 server close should cancel pending handler")
closing_request:close()
print("http2 close pending request settles ok")

for _, socket in ipairs(silent_sockets) do
    socket:close()
end
silent_listener:close()

h1_server:close()
server:close()
pump_until(function() return false end, 0.05)
print("E2E_HTTP2_OK")
