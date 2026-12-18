local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function response_complete(response)
    local header_end = response:find("\r\n\r\n", 1, true)
    if header_end == nil then
        return false
    end
    local head = response:sub(1, header_end - 1)
    local length = tonumber(head:lower():match("content%-length:%s*(%d+)"))
    if length ~= nil then
        return #response >= header_end + 3 + length
    end
    return true
end

local function raw_exchange(port, payload, timeout)
    local received = ""
    local closed = false
    local socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send(payload)
        end,
        on_data = function(_, chunk)
            received = received .. chunk
        end,
        on_close = function()
            closed = true
        end,
    }))
    local ok = pump_until(function()
        return closed or response_complete(received)
    end, timeout or 3.0)
    local complete = response_complete(received)
    socket:close()
    return received, closed or complete
end

local function expect_raw(port, payload, status, body_text, label)
    local received, ok = raw_exchange(port, payload)
    assert(ok, label .. " did not close: " .. tostring(received))
    local first = received:match("^HTTP/1%.1 (%d%d%d)")
    assert(first == tostring(status), label .. " status: " .. tostring(first) .. " response: " .. tostring(received))
    if body_text ~= nil then
        assert(received:find(body_text, 1, true) ~= nil, label .. " body mismatch: " .. tostring(received))
    end
    return received
end

local function fetch(method, url, options)
    local result = {}
    local request_options = options or {}
    request_options.on_error = function(err)
        result.error = err
    end
    local request
    if method == "GET" then
        request = assert(selenite.http.get(url, function(response)
            result.response = response
        end, request_options))
    else
        request = assert(selenite.http.post(url, function(response)
            result.response = response
        end, request_options))
    end
    assert(pump_until(function()
        return result.response ~= nil or result.error ~= nil
    end, 5.0), "http request timed out")
    request:close()
    assert(result.error == nil, "http request error: " .. tostring(result.error and result.error.message))
    return result.response
end

local function base_url(server)
    return "http://127.0.0.1:" .. tostring(server:port())
end

do
    local default_server = assert(selenite.http.serve({ port = 0 }))
    expect_raw(
        default_server:port(),
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 8388609\r\nConnection: close\r\n\r\n",
        413,
        "payload too large",
        "default body limit")
    default_server:close()
end
print("default request body limit ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 32,
        max_response_bytes = 1024,
        on_request = function(req, res)
            if req.path == "/big" then
                res:send(string.rep("a", 200))
            else
                res:send("ok")
            end
        end,
    }))
    local base = base_url(server)
    local response = fetch("GET", base .. "/big")
    assert(response.status == 200 and response.body == string.rep("a", 200), "separate response cap failed")
    response = fetch("POST", base .. "/", { body = string.rep("b", 100) })
    assert(response.status == 413 and response.body == "payload too large", "separate body cap failed: " .. tostring(response.status))
    local cfg = server:config()
    assert(cfg.max_body_bytes == 32 and cfg.max_response_bytes == 1024, "separate caps config mismatch")
    server:close()
end
print("separate request and response caps ok")

do
    local captured = {}
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 32,
        expose_errors = true,
        on_request = function(_, res)
            local ok, err = res:send(string.rep("c", 64))
            captured.ok = ok
            captured.err = err
        end,
    }))
    local response = fetch("GET", base_url(server) .. "/")
    assert(captured.ok == nil and captured.err == "response_too_large", "inherited response cap error: " .. tostring(captured.err))
    assert(response.status == 500 and response.body == "response exceeds max_response_bytes", "inherited response cap status: " .. tostring(response.status) .. " " .. tostring(response.body))
    assert(server:config().max_response_bytes == 32, "max_response_bytes did not inherit max_body_bytes")
    server:close()
end
print("inherited response cap ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 32,
        max_response_bytes = 0,
        on_request = function(req, res)
            if req.path == "/big" then
                res:send(string.rep("d", 300))
            else
                res:send("ok")
            end
        end,
    }))
    local base = base_url(server)
    local response = fetch("GET", base .. "/big")
    assert(response.status == 200 and #response.body == 300, "unlimited response cap failed")
    response = fetch("POST", base .. "/", { body = string.rep("e", 64) })
    assert(response.status == 413, "request cap with unlimited response failed")
    server:close()
end
print("unlimited response cap ok")

do
    local payload = string.rep("f", 100 * 1024)
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 0,
        on_request = function(req, res)
            res:send(req.body)
        end,
    }))
    local response = fetch("POST", base_url(server) .. "/", { body = payload })
    assert(response.status == 200 and #response.body == #payload, "unlimited request body failed")
    server:close()
end
print("unlimited request body ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 16,
        max_response_bytes = 16,
        on_request = function(_, res)
            res:send("ok")
        end,
    }))
    local chained, configure_error = server:configure({
        max_body_bytes = -1,
        max_response_bytes = -1,
        max_header_bytes = -1,
        max_headers = -1,
        max_header_name_bytes = -1,
        max_header_value_bytes = -1,
        max_url_bytes = -1,
        max_header_list_size = -1,
        max_concurrent_streams = -1,
        stream_buffer_bytes = -1,
        max_connections = -1,
        header_timeout_ms = -1,
        body_timeout_ms = -1,
        idle_timeout_ms = -1,
        keep_alive_timeout_ms = -1,
        handler_timeout_ms = -1,
        write_timeout_ms = -1,
        shutdown_timeout_ms = -1,
        compression_min_bytes = -1,
        send_queue_capacity = -1,
    })
    assert(chained == server and configure_error == nil, "negative configure failed: " .. tostring(configure_error))
    local cfg = server:config()
    assert(cfg.max_body_bytes == 8388608, "max_body reset failed")
    assert(cfg.max_response_bytes == 8388608, "max_response reset failed")
    assert(cfg.max_header_bytes == 65536, "max_header_bytes reset failed")
    assert(cfg.max_headers == 100, "max_headers reset failed")
    assert(cfg.max_header_name_bytes == 256, "max_header_name_bytes reset failed")
    assert(cfg.max_header_value_bytes == 8192, "max_header_value_bytes reset failed")
    assert(cfg.max_url_bytes == 8192, "max_url_bytes reset failed")
    assert(cfg.max_header_list_size == 65536, "max_header_list_size reset failed")
    assert(cfg.max_concurrent_streams == 100, "max_concurrent_streams reset failed")
    assert(cfg.stream_buffer_bytes == 1048576, "stream_buffer_bytes reset failed")
    assert(cfg.max_connections == 1024, "max_connections reset failed")
    assert(cfg.header_timeout_ms == 30000, "header_timeout_ms reset failed")
    assert(cfg.body_timeout_ms == 30000, "body_timeout_ms reset failed")
    assert(cfg.idle_timeout_ms == 60000, "idle_timeout_ms reset failed")
    assert(cfg.keep_alive_timeout_ms == 60000, "keep_alive_timeout_ms reset failed")
    assert(cfg.handler_timeout_ms == 30000, "handler_timeout_ms reset failed")
    assert(cfg.write_timeout_ms == 30000, "write_timeout_ms reset failed")
    assert(cfg.shutdown_timeout_ms == 1000, "shutdown_timeout_ms reset failed")
    assert(cfg.compression_min_bytes == 256, "compression_min_bytes reset failed")
    assert(cfg.send_queue_capacity == 256, "send_queue_capacity reset failed")
    server:close()
end
print("negative reset defaults ok")

do
    local server = assert(selenite.http.serve({ port = 0 }))
    local cases = {
        { max_body_bytes = "x" },
        { max_body_bytes = 1.5 },
        { max_response_bytes = 2.25 },
        { max_headers = true },
        { compression = 1 },
        { expose_errors = "yes" },
    }
    local before = server:config()
    for i = 1, #cases do
        local result, code = server:configure(cases[i])
        assert(result == nil and code == "invalid_argument", "invalid type case " .. tostring(i) .. " code: " .. tostring(code))
    end
    local result, code = server:configure(42)
    assert(result == nil and code == "invalid_argument", "non-table configure code: " .. tostring(code))
    local after = server:config()
    assert(after.max_body_bytes == before.max_body_bytes and after.compression == before.compression, "invalid configure changed state")
    local bad_server, bad_code = selenite.http.serve({ port = 0, max_body_bytes = "x" })
    assert(bad_server == nil and bad_code == "invalid_argument", "invalid initial option code: " .. tostring(bad_code))
    local bad_server_float, bad_float_code = selenite.http.serve({ port = 0, max_headers = 2.5 })
    assert(bad_server_float == nil and bad_float_code == "invalid_argument", "invalid initial float code: " .. tostring(bad_float_code))
    server:close()
end
print("invalid option types ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        max_header_name_bytes = 8,
        max_header_value_bytes = 8,
        max_url_bytes = 10,
        max_header_bytes = 1024,
        on_request = function(_, res)
            res:send("ok")
        end,
    }))
    local port = server:port()
    expect_raw(port, "GET / HTTP/1.1\r\nHost: x\r\nX-Long-Header: v\r\nConnection: close\r\n\r\n", 431, "request header name too large", "http1 header name")
    expect_raw(port, "GET / HTTP/1.1\r\nHost: x\r\nX-Test: 123456789\r\nConnection: close\r\n\r\n", 431, "request header value too large", "http1 header value")
    expect_raw(port, "GET /12345678901 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", 414, "uri too long", "http1 url")

    local configured = server:configure({
        max_header_name_bytes = 0,
        max_header_value_bytes = 0,
        max_url_bytes = 0,
        max_header_bytes = 0,
        max_headers = 0,
        max_body_bytes = 0,
    })
    assert(configured == server, "zero limit configure failed")
    local long_name = string.rep("X", 64)
    local long_value = string.rep("v", 128)
    local long_path = "/" .. string.rep("p", 200)
    local headers = "Host: x\r\n" .. long_name .. ": " .. long_value .. "\r\n"
    for i = 1, 20 do
        headers = headers .. "X-H" .. tostring(i) .. ": " .. string.rep("z", 20) .. "\r\n"
    end
    local received = expect_raw(port, "GET " .. long_path .. " HTTP/1.1\r\n" .. headers .. "Connection: close\r\n\r\n", 200, "ok", "http1 zero limits")
    assert(received ~= nil, "zero limits response missing")
    server:close()
end
print("http1 per-field limits ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        max_response_bytes = 64,
        max_connections = 8,
        on_request = function(_, res)
            res:send("ok")
        end,
    }))
    local cfg = server:config()
    local chained, err = server:configure({ max_header_value_bytes = 4096, handler_timeout_ms = 15000 })
    assert(chained == server and err == nil, "partial configure failed")
    local updated = server:config()
    assert(updated.max_header_value_bytes == 4096 and updated.handler_timeout_ms == 15000, "partial configure values wrong")
    assert(updated.max_response_bytes == cfg.max_response_bytes and updated.max_connections == cfg.max_connections, "partial configure changed other values")
    updated.max_body_bytes = 1
    updated.max_response_bytes = 1
    local fresh = server:config()
    assert(fresh.max_body_bytes == cfg.max_body_bytes and fresh.max_response_bytes == cfg.max_response_bytes, "config table mutation leaked")

    local startup_cases = {
        { host = "127.0.0.1" },
        { port = 12345 },
        { tls = false },
        { cert_pem = "x" },
        { key_pem = "x" },
        { http2 = true },
        { http3 = false },
        { alt_svc = false },
        { io_workers = "1" },
        { backlog = 8 },
        { on_request = function() end },
        { on_error = function() end },
    }
    for i = 1, #startup_cases do
        local result, code = server:configure(startup_cases[i])
        assert(result == nil and code == "immutable_option", "startup case " .. tostring(i) .. " code: " .. tostring(code))
    end
    local unchanged = server:config()
    assert(unchanged.max_header_value_bytes == 4096 and unchanged.max_body_bytes == fresh.max_body_bytes, "startup rejection changed state")

    local result, code = server:configure({ unknown_option = 1 })
    assert(result == nil and code == "invalid_argument", "unknown key code: " .. tostring(code))
    local unchanged_after_unknown = server:config()
    assert(unchanged_after_unknown.max_header_value_bytes == 4096, "unknown key changed state")

    local body_result, body_code = server:configure({ max_body_bytes = 4, port = 12345 })
    assert(body_result == nil and body_code == "immutable_option", "immutable precedence code: " .. tostring(body_code))
    assert(server:config().max_body_bytes == fresh.max_body_bytes, "failed configure applied values")
    server:close()

    local closed_result, closed_code = server:configure({ max_body_bytes = 1 })
    assert(closed_result == nil and closed_code == "closed", "closed configure code: " .. tostring(closed_code))
    assert(server:config().max_body_bytes == fresh.max_body_bytes, "closed configure changed state")
end
print("server configure and config ok")

do
    local captured = {}
    local server = assert(selenite.http.serve({ port = 0 }))
    server:get("/live-send", function(_, res)
        local configured = server:configure({ max_response_bytes = 4 })
        captured.configured = configured
        local ok, err = res:send("123456789")
        captured.ok = ok
        captured.err = err
    end)
    local response = fetch("GET", base_url(server) .. "/live-send")
    assert(captured.configured == server, "handler configure did not return server")
    assert(captured.ok == nil and captured.err == "response_too_large", "live response cap error: " .. tostring(captured.err))
    assert(response.status == 500, "live response cap status: " .. tostring(response.status))
    assert(server:config().max_response_bytes == 4, "live response cap not recorded")
    server:close()
end
print("live response cap on existing handler ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 64,
        on_request = function(req, res)
            res:send(req.body)
        end,
    }))
    local base = base_url(server)
    local response = fetch("POST", base, { body = string.rep("g", 16) })
    assert(response.status == 200, "pre-live body request failed")
    assert(server:configure({ max_body_bytes = 4 }) == server, "live body configure failed")
    response = fetch("POST", base, { body = string.rep("g", 8) })
    assert(response.status == 413, "live body cap did not reject: " .. tostring(response.status))
    server:close()
end
print("live request body cap ok")

do
    local server = assert(selenite.http.serve({
        port = 0,
        on_request = function(_, res)
            res:send("ok")
        end,
    }))
    local port = server:port()
    local first_received = ""
    local first_closed = false
    local first_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send("GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        end,
        on_data = function(_, chunk)
            first_received = first_received .. chunk
        end,
        on_close = function()
            first_closed = true
        end,
    }))
    assert(pump_until(function()
        return first_received:find("ok", 1, true) ~= nil
    end, 3.0), "first connection request timed out")
    assert(server:configure({ max_connections = 1 }) == server, "max connections configure failed")
    local second_closed = false
    local second_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send("GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        end,
        on_close = function()
            second_closed = true
        end,
    }))
    assert(pump_until(function()
        return second_closed
    end, 2.0), "lowered max_connections accepted new socket")
    second_socket:close()
    first_received = ""
    first_socket:send("GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    assert(pump_until(function()
        return first_received:find("HTTP/1.1 200", 1, true) ~= nil and first_closed
    end, 3.0), "existing connection unusable after lowering max_connections: " .. tostring(first_received))
    first_socket:close()
    server:close()
end
print("live max connections ok")

do
    local probe = assert(selenite.http.serve("127.0.0.1", 0, {}))
    local port = probe:port()
    probe:close()
    local first = assert(selenite.http.serve("127.0.0.1", port, {
        max_body_bytes = 64,
        on_request = function(req, res)
            res:send(req.body)
        end,
    }))
    local second = assert(selenite.http.serve("127.0.0.1", port, {
        max_body_bytes = 32,
        max_header_value_bytes = 128,
        port = port,
        tls = false,
        http2 = true,
        on_request = function(_, res)
            res:send("replaced")
        end,
    }))
    assert(first == second, "repeated serve did not return the same server")
    local cfg = second:config()
    assert(cfg.max_body_bytes == 32 and cfg.max_header_value_bytes == 128, "repeated serve did not apply tunables")
    local response = fetch("POST", "http://127.0.0.1:" .. tostring(port) .. "/", { body = string.rep("h", 40) })
    assert(response.status == 413, "repeated serve body cap failed: " .. tostring(response.status))
    local invalid, invalid_code = selenite.http.serve("127.0.0.1", port, { max_body_bytes = "bad" })
    assert(invalid == nil and invalid_code == "invalid_argument", "repeated serve invalid code: " .. tostring(invalid_code))
    assert(second:config().max_body_bytes == 32, "invalid repeated serve changed state")
    local unknown_result, unknown_code = selenite.http.serve("127.0.0.1", port, { unknown_option = 1 })
    assert(unknown_result == nil and unknown_code == "invalid_argument", "repeated serve unknown code: " .. tostring(unknown_code))
    second:close()

    local ephemeral_a = assert(selenite.http.serve({ port = 0 }))
    local ephemeral_b = assert(selenite.http.serve({ port = 0 }))
    assert(ephemeral_a ~= ephemeral_b and ephemeral_a:port() ~= ephemeral_b:port(), "port 0 server was reused")
    ephemeral_a:close()
    ephemeral_b:close()
end
print("repeated serve behavior ok")

do
    local ws_events = { echoes = {}, closes = 0 }
    local server = assert(selenite.http.serve({
        port = 0,
        max_body_bytes = 16,
        on_request = function(_, res)
            res:send("ok")
        end,
    }))
    server:ws("/ws", {
        on_message = function(self, message)
            self:send(message)
        end,
    })
    assert(server:configure({ max_body_bytes = 4 }) == server, "ws live body configure failed")
    local url = "ws://127.0.0.1:" .. tostring(server:port()) .. "/ws"
    local first = assert(selenite.ws.connect(url, {
        on_open = function(self)
            self:send("12345678")
        end,
        on_message = function(_, message)
            ws_events.echoes[#ws_events.echoes + 1] = message
        end,
        on_close = function()
            ws_events.closes = ws_events.closes + 1
        end,
    }))
    assert(pump_until(function()
        return ws_events.closes > 0
    end, 3.0), "ws oversized message did not close")
    assert(#ws_events.echoes == 0, "ws oversized message was echoed")
    first:close()

    ws_events.closes = 0
    assert(server:configure({ max_body_bytes = 32 }) == server, "ws live restore failed")
    local echoed = nil
    local second = assert(selenite.ws.connect(url, {
        on_open = function(self)
            self:send("12345678")
        end,
        on_message = function(_, message)
            echoed = message
        end,
    }))
    assert(pump_until(function()
        return echoed ~= nil
    end, 3.0), "ws raised limit did not echo: " .. tostring(echoed))
    assert(echoed == "12345678", "ws raised limit echo mismatch")
    second:close()
    server:close()
end
print("ws live max_body inheritance ok")

print("E2E_HTTP_LIMITS_OK")
