local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local errors = {}
local function record(name)
    return function(err)
        errors[#errors + 1] = name .. ": " .. tostring(err.code) .. " " .. tostring(err.message)
    end
end

local server = selenite.http.serve("127.0.0.1", 0, {
    on_request = function(req, res)
        if req.method == "GET" and req.path == "/echo" then
            res:status(200)
            res:header("x-echo", req.query.value or "")
            res:send("echo:" .. (req.query.value or ""))
        elseif req.method == "POST" and req.path == "/echo" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send("post:" .. req.body)
        else
            res:status(404)
            res:send("not found")
        end
    end,
})
assert(server ~= nil, "selenite.http.serve returned nil")

server:get("/route", function(req, res)
    res:status(200)
    res:send("route:" .. req.path)
end)

server:get("/merge", function(req, res)
    res:status(200)
    res:send((req.query.a or "") .. "|" .. (req.query.b or ""))
end)

server:get("/users/:id", function(req, res)
    res:status(200)
    res:send("user:" .. (req.params.id or ""))
end)

server:get("/files/*", function(req, res)
    res:status(200)
    res:send("file:" .. (req.params.rest or ""))
end)

server:get("/example/*", function(req, res)
    res:status(200)
    res:send("wildcard:" .. req.path)
end)

server:get("/example/test", function(req, res)
    res:status(200)
    res:send("exact:" .. req.path)
end)

server:get("/json", function(req, res)
    res:status(200)
    res:json({ ok = true, name = "lua", items = { 1, 2, 3 } })
end)

server:get("/json-bad", function(req, res)
    res:json(function() end)
end)

server:get("/headers", function(req, res)
    res:headers({ ["x-a"] = "1", ["x-b"] = "2" })
    res:status(200)
    res:send("headers")
end)

server:get("/redirect-get", function(req, res)
    res:redirect("/route")
end)

server:post("/redirect-post", function(req, res)
    res:redirect("/route")
end)

server:get("/redirect-explicit", function(req, res)
    res:redirect("/route", 307)
end)

server:get("/cookie/set", function(req, res)
    res:cookie("session", "abc", {
        path = "/",
        max_age = 60,
        http_only = true,
        same_site = "Lax",
    })
    res:status(200)
    res:send("set")
end)

server:get("/cookie/echo", function(req, res)
    res:status(200)
    res:send("cookie:" .. (req.cookies.session or ""))
end)

local base = "http://127.0.0.1:" .. tostring(server:port())

local got = nil
local get_request = selenite.http.get(base .. "/echo", function(response)
    got = response
end, {
    parameters = { value = "abc" },
    on_error = record("get"),
})
assert(get_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return got ~= nil or #errors > 0 end, 5.0), "http GET timed out")
assert(#errors == 0, "http GET errors: " .. table.concat(errors, "; "))
assert(got.status == 200, "http GET status: " .. tostring(got.status))
assert(got.body == "echo:abc", "http GET body: " .. tostring(got.body))
assert(got.headers["x-echo"] == "abc", "http GET header: " .. tostring(got.headers["x-echo"]))
assert(got.http_version == "1.1", "http GET version: " .. tostring(got.http_version))
print("http GET ok: " .. got.status .. " " .. got.body)

local bad_http_version, bad_http_version_error = selenite.http.get(base .. "/echo", { http_version = "9" })
assert(bad_http_version == nil and bad_http_version_error == "invalid_argument", "invalid http_version accepted")
print("http version validation ok")

local bad_header_request, bad_header_error = selenite.http.get(base .. "/echo", {
    headers = { ["x-test"] = "ok\r\nX-Injected: 1" },
})
assert(bad_header_request == nil and bad_header_error == "invalid_argument", "http header CRLF accepted")
local bad_method_request, bad_method_error = selenite.http(base .. "/echo", {
    method = "GET\r\nX-Injected: 1",
})
assert(bad_method_request == nil and bad_method_error == "invalid_argument", "http method CRLF accepted")
local bad_url_userinfo, bad_url_userinfo_error = selenite.http.get("http://127.0.0.1:" .. tostring(server:port()) .. "@example.com/")
assert(bad_url_userinfo == nil and bad_url_userinfo_error == "invalid_argument", "http userinfo url accepted")
local bad_url_port, bad_url_port_error = selenite.http.get("http://127.0.0.1:abc/")
assert(bad_url_port == nil and bad_url_port_error == "invalid_argument", "http non-numeric port accepted")
print("http client input validation ok")

local numeric_header_response = nil
local numeric_header_request = selenite.http.get(base .. "/echo", function(response)
    numeric_header_response = response
end, {
    headers = { [1] = "ignored" },
    on_error = record("numeric_header"),
})
assert(numeric_header_request ~= nil, "numeric header table returned nil")
assert(pump_until(function() return numeric_header_response ~= nil or #errors > 0 end, 5.0), "numeric header request timed out")
assert(#errors == 0, "numeric header errors: " .. table.concat(errors, "; "))
assert(numeric_header_response.status == 200, "numeric header status: " .. tostring(numeric_header_response.status))
numeric_header_request:close()
print("http header table key validation ok")

local v11_response = nil
local v11_request = selenite.http.get(base .. "/echo", function(response)
    v11_response = response
end, {
    http_version = "1.1",
    on_error = record("v11"),
})
assert(v11_request ~= nil, "http v11 request returned nil")
assert(pump_until(function() return v11_response ~= nil or #errors > 0 end, 5.0), "http v11 timed out")
assert(#errors == 0, "http v11 errors: " .. table.concat(errors, "; "))
assert(v11_response.http_version == "1.1", "http v11 version: " .. tostring(v11_response.http_version))
print("http version option ok: " .. tostring(v11_response.http_version))

local appended = nil
local append_request = selenite.http.get(base .. "/merge?a=true", function(response)
    appended = response
end, {
    parameters = { b = "true" },
    on_error = record("append"),
})
assert(append_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return appended ~= nil or #errors > 0 end, 5.0), "http append timed out")
assert(#errors == 0, "http append errors: " .. table.concat(errors, "; "))
assert(appended.body == "true|true", "http append body: " .. tostring(appended.body))
print("http parameters append ok: " .. appended.body)

local overridden = nil
local override_request = selenite.http.get(base .. "/merge?a=true", function(response)
    overridden = response
end, {
    parameters = { a = "ok" },
    on_error = record("override"),
})
assert(override_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return overridden ~= nil or #errors > 0 end, 5.0), "http override timed out")
assert(#errors == 0, "http override errors: " .. table.concat(errors, "; "))
assert(overridden.body == "ok|", "http override body: " .. tostring(overridden.body))
print("http parameters override ok: " .. overridden.body)

local posted = nil
local post_request = selenite.http.post(base .. "/echo", function(response)
    posted = response
end, {
    headers = { ["content-type"] = "text/plain" },
    body = "hello-body",
    on_error = record("post"),
})
assert(post_request ~= nil, "selenite.http.post returned nil")
assert(pump_until(function() return posted ~= nil or #errors > 0 end, 5.0), "http POST timed out")
assert(#errors == 0, "http POST errors: " .. table.concat(errors, "; "))
assert(posted.status == 200, "http POST status: " .. tostring(posted.status))
assert(posted.body == "post:hello-body", "http POST body: " .. tostring(posted.body))
print("http POST ok: " .. posted.status .. " " .. posted.body)

local routed = nil
local route_request = selenite.http(base .. "/route", function(response)
    routed = response
end, {
    on_error = record("route"),
})
assert(route_request ~= nil, "selenite.http returned nil")
assert(pump_until(function() return routed ~= nil or #errors > 0 end, 5.0), "http route timed out")
assert(routed.body == "route:/route", "http route body: " .. tostring(routed.body))
print("http route ok: " .. routed.body)

local user = nil
local user_request = selenite.http.get(base .. "/users/42", function(response)
    user = response
end, {
    on_error = record("user"),
})
assert(user_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return user ~= nil or #errors > 0 end, 5.0), "http user timed out")
assert(#errors == 0, "http user errors: " .. table.concat(errors, "; "))
assert(user.status == 200, "http user status: " .. tostring(user.status))
assert(user.body == "user:42", "http user body: " .. tostring(user.body))
print("http path param ok: " .. user.body)

local file = nil
local file_request = selenite.http.get(base .. "/files/a/b.txt", function(response)
    file = response
end, {
    on_error = record("file"),
})
assert(file_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return file ~= nil or #errors > 0 end, 5.0), "http file timed out")
assert(#errors == 0, "http file errors: " .. table.concat(errors, "; "))
assert(file.status == 200, "http file status: " .. tostring(file.status))
assert(file.body == "file:a/b.txt", "http file body: " .. tostring(file.body))
print("http wildcard param ok: " .. file.body)

local exact_route = nil
local exact_request = selenite.http.get(base .. "/example/test", function(response)
    exact_route = response
end, {
    on_error = record("exact-route"),
})
assert(exact_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return exact_route ~= nil or #errors > 0 end, 5.0), "http exact route timed out")
assert(exact_route.status == 200 and exact_route.body == "exact:/example/test",
    "http exact route body: " .. tostring(exact_route.body))

local wildcard_route = nil
local wildcard_request = selenite.http.get(base .. "/example/other", function(response)
    wildcard_route = response
end, {
    on_error = record("wildcard-route"),
})
assert(wildcard_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return wildcard_route ~= nil or #errors > 0 end, 5.0), "http wildcard route timed out")
assert(wildcard_route.status == 200 and wildcard_route.body == "wildcard:/example/other",
    "http wildcard route body: " .. tostring(wildcard_route.body))
print("http route specificity ok")

local json_response = nil
local json_request = selenite.http.get(base .. "/json", function(response)
    json_response = response
end, {
    on_error = record("json"),
})
assert(json_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return json_response ~= nil or #errors > 0 end, 5.0), "http json timed out")
assert(#errors == 0, "http json errors: " .. table.concat(errors, "; "))
assert(json_response.headers["content-type"] == "application/json", "http json content type: " .. tostring(json_response.headers["content-type"]))
local decoded, decode_err = selenite.codecs.json.decode(json_response.body)
assert(decode_err == nil and decoded.ok == true, "http json body: " .. tostring(json_response.body))
assert(decoded.name == "lua" and #decoded.items == 3 and decoded.items[3] == 3, "http json values")
print("http json ok: " .. json_response.body)

local json_bad_response = nil
local json_bad_request = selenite.http.get(base .. "/json-bad", function(response)
    json_bad_response = response
end, {
    on_error = record("json_bad"),
})
assert(json_bad_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return json_bad_response ~= nil or #errors > 0 end, 5.0), "http json error timed out")
assert(#errors == 0, "http json error errors: " .. table.concat(errors, "; "))
assert(json_bad_response.status == 500, "http json error status: " .. tostring(json_bad_response.status))
assert(json_bad_response.body == "internal server error", "http json error body: " .. tostring(json_bad_response.body))
print("http json error ok: " .. json_bad_response.body)

local headers_response = nil
local headers_request = selenite.http.get(base .. "/headers", function(response)
    headers_response = response
end, {
    on_error = record("headers"),
})
assert(headers_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return headers_response ~= nil or #errors > 0 end, 5.0), "http headers timed out")
assert(#errors == 0, "http headers errors: " .. table.concat(errors, "; "))
assert(headers_response.headers["x-a"] == "1" and headers_response.headers["x-b"] == "2", "http headers convenience")
print("http headers ok")

local redirect_get = nil
local redirect_get_request = selenite.http.get(base .. "/redirect-get", function(response)
    redirect_get = response
end, {
    on_error = record("redirect_get"),
})
assert(redirect_get_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return redirect_get ~= nil or #errors > 0 end, 5.0), "http redirect GET timed out")
assert(#errors == 0, "http redirect GET errors: " .. table.concat(errors, "; "))
assert(redirect_get.status == 302, "http redirect GET status: " .. tostring(redirect_get.status))
assert(redirect_get.headers["location"] == "/route", "http redirect GET location: " .. tostring(redirect_get.headers["location"]))
print("http redirect GET ok: " .. tostring(redirect_get.status))

local redirect_target = selenite.http.serve("127.0.0.1", 0, {
    on_request = function(req, res)
        res:status(200)
        res:send((req.headers.authorization or "none") .. "|" .. (req.headers["x-api-key"] or "none") .. "|" .. (req.headers.accept or "none"))
    end,
})
assert(redirect_target ~= nil, "redirect target server returned nil")
server:get("/redirect-cross", function(req, res)
    res:redirect("http://127.0.0.1:" .. tostring(redirect_target:port()) .. "/", 302)
end)
local cross_response = nil
local cross_request = selenite.http.get(base .. "/redirect-cross", function(response)
    cross_response = response
end, {
    follow_redirects = true,
    headers = {
        authorization = "Bearer secret",
        ["x-api-key"] = "secret",
        accept = "text/plain",
    },
    on_error = record("redirect_cross_strip"),
})
assert(cross_request ~= nil, "cross-host redirect request returned nil")
assert(pump_until(function() return cross_response ~= nil or #errors > 0 end, 5.0), "cross-host redirect timed out")
assert(#errors == 0, "cross-host redirect errors: " .. table.concat(errors, "; "))
assert(cross_response.status == 200, "cross-host redirect status: " .. tostring(cross_response.status))
assert(cross_response.body == "none|none|text/plain", "cross-host headers not stripped: " .. tostring(cross_response.body))
redirect_target:close()
print("http redirect header stripping ok")

local redirect_post = nil
local redirect_post_request = selenite.http.post(base .. "/redirect-post", function(response)
    redirect_post = response
end, {
    body = "go",
    on_error = record("redirect_post"),
})
assert(redirect_post_request ~= nil, "selenite.http.post returned nil")
assert(pump_until(function() return redirect_post ~= nil or #errors > 0 end, 5.0), "http redirect POST timed out")
assert(#errors == 0, "http redirect POST errors: " .. table.concat(errors, "; "))
assert(redirect_post.status == 303, "http redirect POST status: " .. tostring(redirect_post.status))
print("http redirect POST ok: " .. tostring(redirect_post.status))

local redirect_explicit = nil
local redirect_explicit_request = selenite.http.get(base .. "/redirect-explicit", function(response)
    redirect_explicit = response
end, {
    on_error = record("redirect_explicit"),
})
assert(redirect_explicit_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return redirect_explicit ~= nil or #errors > 0 end, 5.0), "http redirect explicit timed out")
assert(#errors == 0, "http redirect explicit errors: " .. table.concat(errors, "; "))
assert(redirect_explicit.status == 307, "http redirect explicit status: " .. tostring(redirect_explicit.status))
print("http redirect explicit ok: " .. tostring(redirect_explicit.status))

local cookie_set = nil
local cookie_set_request = selenite.http.get(base .. "/cookie/set", function(response)
    cookie_set = response
end, {
    on_error = record("cookie_set"),
})
assert(cookie_set_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return cookie_set ~= nil or #errors > 0 end, 5.0), "http cookie set timed out")
assert(#errors == 0, "http cookie set errors: " .. table.concat(errors, "; "))
local set_cookie = cookie_set.headers["set-cookie"] or ""
assert(set_cookie:find("session=abc", 1, true) ~= nil, "http cookie value: " .. set_cookie)
assert(set_cookie:find("Path=/", 1, true) ~= nil, "http cookie path: " .. set_cookie)
assert(set_cookie:find("Max-Age=60", 1, true) ~= nil, "http cookie max age: " .. set_cookie)
assert(set_cookie:find("HttpOnly", 1, true) ~= nil, "http cookie http_only: " .. set_cookie)
assert(set_cookie:find("SameSite=Lax", 1, true) ~= nil, "http cookie same_site: " .. set_cookie)
print("http cookie set ok: " .. set_cookie)

local cookie_echo = nil
local cookie_echo_request = selenite.http.get(base .. "/cookie/echo", function(response)
    cookie_echo = response
end, {
    cookies = { session = "abc" },
    on_error = record("cookie_echo"),
})
assert(cookie_echo_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return cookie_echo ~= nil or #errors > 0 end, 5.0), "http cookie echo timed out")
assert(#errors == 0, "http cookie echo errors: " .. table.concat(errors, "; "))
assert(cookie_echo.body == "cookie:abc", "http cookie echo body: " .. tostring(cookie_echo.body))
print("http cookie echo ok: " .. cookie_echo.body)

local cookie_override = nil
local cookie_override_request = selenite.http.get(base .. "/cookie/echo", function(response)
    cookie_override = response
end, {
    headers = { cookie = "session=header" },
    cookies = { session = "options" },
    on_error = record("cookie_override"),
})
assert(cookie_override_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return cookie_override ~= nil or #errors > 0 end, 5.0), "http cookie override timed out")
assert(#errors == 0, "http cookie override errors: " .. table.concat(errors, "; "))
assert(cookie_override.body == "cookie:header", "http cookie override body: " .. tostring(cookie_override.body))
print("http cookie override ok: " .. cookie_override.body)

local compression_body = string.rep("compress-me-", 2000)
local compression_server = selenite.http.serve("127.0.0.1", 0, {
    compression = true,
    on_request = function(req, res)
        res:header("content-type", "text/plain")
        res:status(200)
        res:send(compression_body)
    end,
})
assert(compression_server ~= nil, "compression server returned nil")
local compression_base = "http://127.0.0.1:" .. tostring(compression_server:port())
local compression_response = nil
local compression_request = selenite.http.get(compression_base .. "/", function(response)
    compression_response = response
end, {
    on_error = record("compression"),
})
assert(compression_request ~= nil, "selenite.http.get returned nil")
assert(pump_until(function() return compression_response ~= nil or #errors > 0 end, 5.0), "http compression timed out")
assert(#errors == 0, "http compression errors: " .. table.concat(errors, "; "))
assert(compression_response.status == 200, "http compression status: " .. tostring(compression_response.status))
assert(compression_response.body == compression_body, "http compression body mismatch")
local compression_encoding = compression_response.headers["content-encoding"]
assert(compression_encoding == nil or compression_encoding == "gzip" or compression_encoding == "deflate"
    or compression_encoding == "br" or compression_encoding == "zstd", "http compression encoding: " .. tostring(compression_encoding))
print("http compression ok: " .. tostring(compression_encoding))
compression_request:close()
compression_server:close()

get_request:close()
append_request:close()
override_request:close()
post_request:close()
route_request:close()
user_request:close()
file_request:close()
json_request:close()
json_bad_request:close()
headers_request:close()
cross_request:close()
redirect_get_request:close()
redirect_post_request:close()
redirect_explicit_request:close()
cookie_set_request:close()
cookie_echo_request:close()
cookie_override_request:close()
server:close()
pump_until(function() return false end, 0.1)

print("E2E_HTTP_OK")
