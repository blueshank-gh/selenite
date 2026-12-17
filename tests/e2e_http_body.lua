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
    runtime_errors[#runtime_errors + 1] = tostring(err.source) .. ":" .. tostring(err.message)
end)

local function encode_outcome(value, err)
    if err then
        if type(err) ~= "table" then
            return "bad_error"
        end
        if type(err.code) ~= "string" or type(err.message) ~= "string" or err.message == "" then
            return "bad_error_shape"
        end
        return "err:" .. err.code
    end
    if value == nil then
        return "ok:null"
    end
    local encoded, encode_err = selenite.codecs.json.encode(value)
    if encode_err then
        return "encode_error"
    end
    return "ok:" .. encoded
end

local function ok_payload(body)
    assert(type(body) == "string" and body:sub(1, 3) == "ok:", "expected ok outcome: " .. tostring(body))
    local value, err = selenite.codecs.json.decode(body:sub(4))
    assert(err == nil, "outcome decode failed: " .. tostring(body))
    return value
end

local function err_code(body)
    assert(type(body) == "string" and body:sub(1, 4) == "err:", "expected error outcome: " .. tostring(body))
    return body:sub(5)
end

local function query_options(req)
    local mode = req.query.mode
    if mode == "not_table" then
        return "bad"
    elseif mode == "non_number_limit" then
        return { limit = "abc" }
    elseif mode == "negative_limit" then
        return { limit = -1 }
    elseif mode == "over_limit" then
        return { limit = 129 }
    elseif mode == "limitmax" then
        return { limit = 128 }
    elseif mode == "limit5" then
        return { limit = 5 }
    elseif mode == "limit0" then
        return { limit = 0 }
    elseif mode == "strict_false" then
        return { strict_content_type = false }
    elseif mode == "bad_strict" then
        return { strict_content_type = "yes" }
    elseif mode == "depth2" then
        return { depth_limit = 2 }
    elseif mode == "depth4" then
        return { depth_limit = 4 }
    elseif mode == "maxdepth2" then
        return { max_depth = 2 }
    elseif mode == "invalid_depth" then
        return { depth_limit = 0 }
    elseif mode == "maxinput10" then
        return { max_input_bytes = 10 }
    elseif mode == "bad_maxinput" then
        return { max_input_bytes = 0 }
    end
    return nil
end

local server = assert(selenite.http.serve({
    port = 0,
    max_body_bytes = 128,
    on_request = function(req, res)
        if req.method == "POST" and req.path == "/fallback-json" then
            local value, err = req:json()
            res:send(encode_outcome(value, err))
        elseif req.method == "POST" and req.path == "/fallback-form" then
            local value, err = req:form()
            res:send(encode_outcome(value, err))
        else
            res:status(404)
            res:send("missing")
        end
    end,
}))

local function json_route(req, res)
    local options = query_options(req)
    local value, err
    if options ~= nil then
        value, err = req:json(options)
    else
        value, err = req:json()
    end
    res:send(encode_outcome(value, err))
end

local function form_route(req, res)
    local options = query_options(req)
    local value, err
    if options ~= nil then
        value, err = req:form(options)
    else
        value, err = req:form()
    end
    res:send(encode_outcome(value, err))
end

server:post("/json", json_route)
server:post("/form", form_route)
server:post("/json/raw", function(req, res)
    local value, err = req:json()
    if err then
        res:send(encode_outcome(value, err))
    else
        res:send(req.body)
    end
end)
server:post("/form/raw", function(req, res)
    local value, err = req:form()
    if err then
        res:send(encode_outcome(value, err))
    else
        res:send(req.body)
    end
end)

server:use("/mw-json", function(req, res, next)
    local value, err = req:json()
    req.state.outcome = encode_outcome(value, err)
    req.state.raw = req.body
    next()
end)
server:post("/mw-json", function(req, res)
    res:send(req.state.outcome .. "|" .. req.state.raw)
end)

server:use("/mw-form", function(req, res, next)
    local value, err = req:form()
    req.state.outcome = encode_outcome(value, err)
    next()
end)
server:post("/mw-form", function(req, res)
    res:send(req.state.outcome)
end)

server:post("/route-mw", function(req, res, next)
    req.state.value, req.state.err = req:json()
    next()
end, function(req, res)
    res:send(encode_outcome(req.state.value, req.state.err))
end)

server:post("/error-mw-json", function(req, res, next)
    next("trigger-json")
end)
server:post("/error-mw-form", function(req, res, next)
    next("trigger-form")
end)
server:use(function(err, req, res, next)
    if req.path == "/error-mw-json" then
        local value, perr = req:json()
        res:status(200)
        res:send(encode_outcome(value, perr))
        return
    end
    if req.path == "/error-mw-form" then
        local value, perr = req:form()
        res:status(200)
        res:send(encode_outcome(value, perr))
        return
    end
    next()
end)

local base = "http://127.0.0.1:" .. tostring(server:port())
local json_headers = { ["content-type"] = "application/json" }
local form_headers = { ["content-type"] = "application/x-www-form-urlencoded" }

local function http_request(method, path, body, headers)
    local result = {}
    local options = { method = method }
    if body ~= nil then
        options.body = body
    end
    if headers ~= nil then
        options.headers = headers
    end
    local request = selenite.http(base .. path, function(response, err)
        result.response = response
        result.error = err
    end, options)
    assert(request ~= nil, "request returned nil: " .. method .. " " .. path)
    assert(pump_until(function()
        return result.response ~= nil or result.error ~= nil
    end, 5.0), "request timed out: " .. method .. " " .. path)
    request:close()
    assert(result.error == nil, "transport error: " .. tostring(result.error and result.error.code) .. " " .. tostring(result.error and result.error.message))
    assert(result.response ~= nil, "missing response for " .. method .. " " .. path)
    return result.response
end

local function raw_request(port, text)
    local received = ""
    local closed = false
    local socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send(text)
        end,
        on_data = function(_, chunk)
            received = received .. chunk
        end,
        on_close = function()
            closed = true
        end,
    }))
    assert(pump_until(function() return closed end, 5.0), "raw request did not close")
    socket:close()
    return received
end

local function raw_body(text)
    local header_end = text:find("\r\n\r\n", 1, true)
    assert(header_end ~= nil, "raw response missing header terminator: " .. tostring(text))
    return text:sub(header_end + 4)
end

local response = http_request("POST", "/json", '{"b":2,"a":1}', json_headers)
local value = ok_payload(response.body)
assert(type(value) == "table" and value.a == 1 and value.b == 2, "json object failed: " .. tostring(response.body))
print("json object ok")

response = http_request("POST", "/json", "[1,2,3]", json_headers)
value = ok_payload(response.body)
assert(type(value) == "table" and #value == 3 and value[1] == 1 and value[2] == 2 and value[3] == 3, "json array failed")
print("json array ok")

response = http_request("POST", "/json", '"hello"', json_headers)
value = ok_payload(response.body)
assert(value == "hello", "json string failed: " .. tostring(response.body))
response = http_request("POST", "/json", "42", json_headers)
value = ok_payload(response.body)
assert(value == 42, "json number failed: " .. tostring(response.body))
response = http_request("POST", "/json", "true", json_headers)
value = ok_payload(response.body)
assert(value == true, "json boolean true failed: " .. tostring(response.body))
response = http_request("POST", "/json", "false", json_headers)
value = ok_payload(response.body)
assert(value == false, "json boolean false failed: " .. tostring(response.body))
response = http_request("POST", "/json", "null", json_headers)
assert(response.body == "ok:null", "json null failed: " .. tostring(response.body))
print("json primitives ok")

response = http_request("POST", "/json", '{"a":', json_headers)
assert(err_code(response.body) == "invalid_json", "invalid json code: " .. tostring(response.body))
response = http_request("POST", "/json", "", json_headers)
assert(err_code(response.body) == "invalid_json", "empty json code: " .. tostring(response.body))
print("json invalid ok")

response = http_request("POST", "/json", '{"a":1}', { ["content-type"] = "text/plain" })
assert(err_code(response.body) == "invalid_content_type", "wrong content type code: " .. tostring(response.body))
local raw_json = '{"a":1}'
local raw_response = raw_request(server:port(),
    "POST /json HTTP/1.1\r\nHost: x\r\nContent-Length: " .. #raw_json .. "\r\nConnection: close\r\n\r\n" .. raw_json)
assert(err_code(raw_body(raw_response)) == "invalid_content_type", "missing content type failed")
response = http_request("POST", "/json?mode=strict_false", '{"a":1}', { ["content-type"] = "text/plain" })
value = ok_payload(response.body)
assert(value.a == 1, "strict_content_type false failed: " .. tostring(response.body))
response = http_request("POST", "/json", '{"a":1}', { ["content-type"] = "Application/JSON; Charset=UTF-8" })
value = ok_payload(response.body)
assert(value.a == 1, "case insensitive content type failed: " .. tostring(response.body))
print("json content type ok")

response = http_request("POST", "/json?mode=limit5", '{"value":"abcdef"}', json_headers)
assert(err_code(response.body) == "too_large", "json limit code: " .. tostring(response.body))
response = http_request("POST", "/json?mode=limit0", '{"a":1}', json_headers)
assert(err_code(response.body) == "too_large", "json limit zero nonempty code: " .. tostring(response.body))
response = http_request("POST", "/json?mode=limit0", "", json_headers)
assert(err_code(response.body) == "invalid_json", "json limit zero empty code: " .. tostring(response.body))

local core = '{"pad":"default"}'
local padded = core .. string.rep(" ", 128 - #core)
assert(#padded == 128, "padded json length")
response = http_request("POST", "/json", padded, json_headers)
value = ok_payload(response.body)
assert(value.pad == "default", "default server cap parse failed: " .. tostring(response.body))
response = http_request("POST", "/json?mode=limitmax", padded, json_headers)
value = ok_payload(response.body)
assert(value.pad == "default", "max limit parse failed: " .. tostring(response.body))
for _, mode in ipairs({ "over_limit", "non_number_limit", "negative_limit", "not_table", "bad_strict" }) do
    response = http_request("POST", "/json?mode=" .. mode, '{"a":1}', json_headers)
    assert(err_code(response.body) == "invalid_argument", "json option " .. mode .. " code: " .. tostring(response.body))
end
print("json limits ok")

local nested = string.rep("[", 4) .. "0" .. string.rep("]", 4)
response = http_request("POST", "/json?mode=depth2", nested, json_headers)
assert(err_code(response.body) == "invalid_json", "depth_limit forward code: " .. tostring(response.body))
response = http_request("POST", "/json?mode=maxdepth2", nested, json_headers)
assert(err_code(response.body) == "invalid_json", "max_depth forward code: " .. tostring(response.body))
response = http_request("POST", "/json?mode=depth4", nested, json_headers)
value = ok_payload(response.body)
assert(type(value) == "table" and type(value[1]) == "table", "depth_limit raised parse failed")
response = http_request("POST", "/json?mode=invalid_depth", nested, json_headers)
assert(err_code(response.body) == "invalid_argument", "invalid depth code: " .. tostring(response.body))
response = http_request("POST", "/json?mode=maxinput10", '{"abcdef":1}', json_headers)
assert(err_code(response.body) == "too_large", "max_input_bytes code: " .. tostring(response.body))
response = http_request("POST", "/json?mode=bad_maxinput", '{"a":1}', json_headers)
assert(err_code(response.body) == "invalid_argument", "bad max_input_bytes code: " .. tostring(response.body))
print("json decoder options ok")

local raw_json_body = '{"raw":  true}'
response = http_request("POST", "/json/raw", raw_json_body, json_headers)
assert(response.body == raw_json_body, "json raw body changed: " .. tostring(response.body))
print("json raw body ok")

response = http_request("POST", "/form", "name=hello+world%21&path=a%2Fb%20c", form_headers)
value = ok_payload(response.body)
assert(value.name == "hello world!" and value.path == "a/b c", "form plus percent failed: " .. tostring(response.body))
local utf8 = string.char(0xE4, 0xBD, 0xA0, 0xE5, 0xA5, 0xBD)
response = http_request("POST", "/form", "text=%E4%BD%A0%E5%A5%BD", form_headers)
value = ok_payload(response.body)
assert(value.text == utf8, "form utf8 failed: " .. tostring(response.body))
print("form decoding ok")

response = http_request("POST", "/form", "a=&b=&flag", form_headers)
value = ok_payload(response.body)
assert(value.a == "" and value.b == "" and value.flag == "", "form empty values failed: " .. tostring(response.body))
response = http_request("POST", "/form", "a=1&a=2&a=3", form_headers)
value = ok_payload(response.body)
assert(value.a == "3", "form duplicate last wins failed: " .. tostring(response.body))
response = http_request("POST", "/form", "a=1&&b=2&", form_headers)
value = ok_payload(response.body)
assert(value.a == "1" and value.b == "2", "form ampersands failed: " .. tostring(response.body))
print("form duplicates and ampersands ok")

for _, body in ipairs({ "a=%", "a=%2", "a=%zz", "a=%G1", "%=1" }) do
    response = http_request("POST", "/form", body, form_headers)
    assert(err_code(response.body) == "invalid_form", "form malformed " .. body .. " code: " .. tostring(response.body))
end
print("form malformed ok")

response = http_request("POST", "/form", "", form_headers)
value = ok_payload(response.body)
assert(type(value) == "table" and next(value) == nil, "form empty body failed: " .. tostring(response.body))
response = http_request("POST", "/form?mode=limit5", "a=123456", form_headers)
assert(err_code(response.body) == "too_large", "form limit code: " .. tostring(response.body))
response = http_request("POST", "/form?mode=limit0", "a=1", form_headers)
assert(err_code(response.body) == "too_large", "form limit zero nonempty code: " .. tostring(response.body))
response = http_request("POST", "/form?mode=limit0", "", form_headers)
value = ok_payload(response.body)
assert(type(value) == "table" and next(value) == nil, "form limit zero empty failed")
for _, mode in ipairs({ "over_limit", "non_number_limit", "negative_limit", "not_table" }) do
    response = http_request("POST", "/form?mode=" .. mode, "a=1", form_headers)
    assert(err_code(response.body) == "invalid_argument", "form option " .. mode .. " code: " .. tostring(response.body))
end
print("form limits and options ok")

local raw_form_body = "a=hello+world&b=%2F"
response = http_request("POST", "/form/raw", raw_form_body, form_headers)
assert(response.body == raw_form_body, "form raw body changed: " .. tostring(response.body))
response = http_request("POST", "/form", "a=1&b=two+words", { ["content-type"] = "text/plain" })
value = ok_payload(response.body)
assert(value.a == "1" and value.b == "two words", "form wrong content type failed: " .. tostring(response.body))
local raw_form = "a=1&b=two+words"
local raw_form_response = raw_request(server:port(),
    "POST /form HTTP/1.1\r\nHost: x\r\nContent-Length: " .. #raw_form .. "\r\nConnection: close\r\n\r\n" .. raw_form)
value = ok_payload(raw_body(raw_form_response))
assert(value.a == "1" and value.b == "two words", "form missing content type failed")
print("form content type and raw ok")

response = http_request("POST", "/mw-json", '{"m":1}', json_headers)
assert(response.body == 'ok:{"m":1}|{"m":1}', "middleware json failed: " .. tostring(response.body))
response = http_request("POST", "/mw-json", "{bad", json_headers)
assert(response.body == "err:invalid_json|{bad", "middleware json error failed: " .. tostring(response.body))
response = http_request("POST", "/mw-form", "a=1&b=two+words", form_headers)
value = ok_payload(response.body)
assert(value.a == "1" and value.b == "two words", "middleware form failed: " .. tostring(response.body))
response = http_request("POST", "/mw-form", "a=%zz", form_headers)
assert(err_code(response.body) == "invalid_form", "middleware form error failed: " .. tostring(response.body))
print("middleware helpers ok")

response = http_request("POST", "/route-mw", '{"r":2}', json_headers)
value = ok_payload(response.body)
assert(value.r == 2, "route middleware json failed: " .. tostring(response.body))
response = http_request("POST", "/route-mw", "{bad", json_headers)
assert(err_code(response.body) == "invalid_json", "route middleware json error failed: " .. tostring(response.body))
print("route middleware helper ok")

response = http_request("POST", "/error-mw-json", '{"e":3}', json_headers)
assert(response.status == 200, "error middleware status: " .. tostring(response.status))
value = ok_payload(response.body)
assert(value.e == 3, "error middleware json failed: " .. tostring(response.body))
response = http_request("POST", "/error-mw-json", "{bad", json_headers)
assert(err_code(response.body) == "invalid_json", "error middleware json error failed: " .. tostring(response.body))
response = http_request("POST", "/error-mw-form", "x=1&y=a+b", form_headers)
value = ok_payload(response.body)
assert(value.x == "1" and value.y == "a b", "error middleware form failed: " .. tostring(response.body))
response = http_request("POST", "/error-mw-form", "x=%zz", form_headers)
assert(err_code(response.body) == "invalid_form", "error middleware form error failed: " .. tostring(response.body))
print("error middleware helpers ok")

response = http_request("POST", "/fallback-json", '{"f":4}', json_headers)
value = ok_payload(response.body)
assert(value.f == 4, "fallback json failed: " .. tostring(response.body))
response = http_request("POST", "/fallback-form", "q=a+b", form_headers)
value = ok_payload(response.body)
assert(value.q == "a b", "fallback form failed: " .. tostring(response.body))
print("on_request fallback helpers ok")

local cap_disabled_server = assert(selenite.http.serve({
    port = 0,
    max_body_bytes = 0,
    on_request = function(req, res)
        local mode = req.query.mode
        local options = nil
        if mode == "limit5" then
            options = { limit = 5 }
        elseif mode == "biglimit" then
            options = { limit = 10000000 }
        elseif mode == "negative" then
            options = { limit = -1 }
        end
        local value, err
        if options ~= nil then
            value, err = req:json(options)
        else
            value, err = req:json()
        end
        res:send(encode_outcome(value, err))
    end,
}))
local cap_disabled_base = "http://127.0.0.1:" .. tostring(cap_disabled_server:port())
local function cap_request(path, body)
    local result = {}
    local request = selenite.http.post(cap_disabled_base .. path, function(response, err)
        result.response = response
        result.error = err
    end, {
        headers = json_headers,
        body = body,
    })
    assert(request ~= nil, "cap disabled request returned nil")
    assert(pump_until(function()
        return result.response ~= nil or result.error ~= nil
    end, 5.0), "cap disabled request timed out")
    request:close()
    assert(result.error == nil, "cap disabled transport error: " .. tostring(result.error and result.error.message))
    return result.response
end
response = cap_request("/json?mode=limit5", '{"a":1}')
assert(err_code(response.body) == "too_large", "cap disabled limit code: " .. tostring(response.body))
response = cap_request("/json?mode=biglimit", '{"a":1}')
value = ok_payload(response.body)
assert(value.a == 1, "cap disabled big limit failed: " .. tostring(response.body))
response = cap_request("/json?mode=negative", '{"a":1}')
assert(err_code(response.body) == "invalid_argument", "cap disabled negative limit code: " .. tostring(response.body))
response = cap_request("/json", '{"a":1}')
value = ok_payload(response.body)
assert(value.a == 1, "cap disabled default failed: " .. tostring(response.body))
print("cap disabled server ok")

response = http_request("POST", "/json", '{"after":"errors"}', json_headers)
value = ok_payload(response.body)
assert(value.after == "errors", "server unusable after helper errors: " .. tostring(response.body))
assert(#runtime_errors == 0, "unexpected runtime errors: " .. table.concat(runtime_errors, "; "))
print("helper errors do not crash tasks ok")

cap_disabled_server:close()
server:close()
pump_until(function() return false end, 0.05)
selenite.runtime.on_error(nil)
print("E2E_HTTP_BODY_OK")
