local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local function parse_worker_list()
    local text = os.getenv("SELENITE_IO_THREADS") or "0,1,2,4"
    local out = {}
    for item in string.gmatch(text, "([^,]+)") do
        local value = tonumber(item)
        if value ~= nil and value >= 0 then
            out[#out + 1] = math.floor(value)
        end
    end
    if #out == 0 then
        out = { 0, 1, 2, 4 }
    end
    return out
end

local function configure_workers(workers)
    local deadline = selenite.util.now() + 5.0
    local last_code = nil
    while selenite.util.now() < deadline do
        local configured, code = selenite.runtime.configure({ io_threads = workers })
        if configured ~= nil then
            assert(configured.io_workers == workers, "io_workers mismatch for workers=" .. tostring(workers))
            return configured
        end
        last_code = code
        collectgarbage("collect")
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    error("configure failed for workers=" .. tostring(workers) .. ": " .. tostring(last_code))
end

local function take_response(buffer)
    local header_end = buffer:find("\r\n\r\n", 1, true)
    if header_end == nil then
        return nil
    end
    local headers = buffer:sub(1, header_end - 1)
    local length = tonumber(headers:match("[Cc]ontent%-[Ll]ength:%s*(%d+)")) or 0
    local total = header_end + 3 + length
    if #buffer < total then
        return nil
    end
    local status = headers:match("^HTTP/1%.1 (%d+)")
    local body = buffer:sub(header_end + 4, total)
    return status, body, buffer:sub(total + 1)
end

local function make_server(workers)
    local server = selenite.http.serve("127.0.0.1", 0, {
        io_workers = workers,
        on_request = function(req, res)
            if req.path == "/echo" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:send("ok:" .. tostring(req.query.id or ""))
            elseif req.path == "/stream" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:header("x-stream", "yes")
                res:write("a-")
                res:write("b-")
                res:finish("c")
            elseif req.path == "/drain" then
                res:status(200)
                res:header("content-type", "application/octet-stream")
                local chunk = string.rep("d", 65536)
                for _ = 1, 24 do
                    while true do
                        local ok, err = res:write(chunk)
                        if ok then
                            break
                        end
                        if err == "queue_full" then
                            local drained, drain_err = res:drain()
                            assert(drained, tostring(drain_err))
                        else
                            error("drain write failed: " .. tostring(err))
                        end
                    end
                end
                res:finish()
            else
                res:status(404)
                res:send("missing")
            end
        end,
    })
    assert(server ~= nil, "http.serve returned nil with io_workers=" .. tostring(workers))
    return server
end

local function http_get(url, options)
    local result = {}
    result.request = assert(selenite.http.get(url, function(response, err)
        result.response = response
        result.error = err
    end, options))
    return result
end

for _, workers in ipairs(parse_worker_list()) do
    configure_workers(workers)
    local stats = selenite.runtime.stats()
    assert(stats.io_workers == workers, "stats io_workers mismatch")

    local bad = selenite.http.serve("127.0.0.1", 0, { io_workers = "bogus" })
    assert(bad == nil, "invalid io_workers accepted")
    local too_many, too_many_code = selenite.http.serve("127.0.0.1", 0, { io_workers = workers + 1 })
    assert(too_many == nil and too_many_code == "io_workers_unavailable",
        "io_workers above runtime shards: " .. tostring(too_many_code))
    local auto_server = assert(selenite.http.serve("127.0.0.1", 0, { io_workers = "auto" }))
    local auto_workers = auto_server:io_workers()
    assert(auto_workers <= workers, "auto server worker count")
    if workers > 0 then
        assert(auto_workers >= 1, "auto server worker count")
    else
        assert(auto_workers == 0, "auto inline server worker count")
    end
    auto_server:close()
    auto_server = nil
    collectgarbage("collect")

    local server = make_server(workers)
    assert(server:io_workers() == workers, "server worker count: " .. tostring(server:io_workers()))
    local port = server:port()
    local base = "http://127.0.0.1:" .. tostring(port)

    local keepalive_count = 4
    local requests_per_connection = 3
    local keepalive = {}
    local keepalive_done = 0
    local keepalive_errors = {}
    for client_index = 1, keepalive_count do
        local state = {
            connected = false,
            done = false,
            buffer = "",
            sent = 0,
            expected = nil,
            remaining = requests_per_connection,
        }
        local function send_next(handle)
            if state.remaining <= 0 then
                state.done = true
                keepalive_done = keepalive_done + 1
                handle:close()
                return
            end
            state.sent = state.sent + 1
            local id = tostring(client_index) .. "-" .. tostring(state.sent)
            state.expected = "ok:" .. id
            state.remaining = state.remaining - 1
            assert(handle:send("GET /echo?id=" .. id .. " HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n") == true,
                "keepalive send failed")
        end
        local handle = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
            on_connect = function(self)
                state.connected = true
                send_next(self)
            end,
            on_data = function(self, chunk)
                state.buffer = state.buffer .. chunk
                while true do
                    local status, body, rest = take_response(state.buffer)
                    if status == nil then
                        break
                    end
                    state.buffer = rest
                    if status ~= "200" or body ~= state.expected then
                        keepalive_errors[#keepalive_errors + 1] = "status=" .. tostring(status) .. " body=" .. tostring(body)
                        handle:close()
                        state.done = true
                        keepalive_done = keepalive_done + 1
                        return
                    end
                    if state.remaining == 0 then
                        state.done = true
                        keepalive_done = keepalive_done + 1
                        self:close()
                        return
                    end
                    send_next(self)
                end
            end,
            on_error = function(_, err)
                keepalive_errors[#keepalive_errors + 1] = "raw: " .. tostring(err.code)
            end,
            on_close = function() end,
        }, { read_timeout_ms = 5000, write_timeout_ms = 5000, nodelay = true }))
        keepalive[#keepalive + 1] = handle
    end
    assert(pump_until(function() return keepalive_done >= keepalive_count end, 10.0),
        "keepalive requests timed out workers=" .. tostring(workers))
    assert(#keepalive_errors == 0, "keepalive errors: " .. table.concat(keepalive_errors, "; "))
    keepalive = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0), "keepalive handles leaked")
    print("http sharded keepalive ok: workers=" .. tostring(workers))

    local concurrent_total = 8
    local concurrent_done = 0
    local concurrent_errors = {}
    local concurrent_requests = {}
    for index = 1, concurrent_total do
        local idx = index
        local result = {}
        local request = assert(selenite.http.get(base .. "/echo?id=c" .. tostring(idx), function(response, err)
            if err ~= nil then
                concurrent_errors[#concurrent_errors + 1] = "req " .. tostring(idx) .. ": " .. tostring(err.code)
            elseif response == nil or response.status ~= 200 or response.body ~= ("ok:c" .. tostring(idx)) then
                concurrent_errors[#concurrent_errors + 1] = "req " .. tostring(idx) .. " body="
                    .. tostring(response and response.body)
            end
            concurrent_done = concurrent_done + 1
        end))
        concurrent_requests[#concurrent_requests + 1] = request
    end
    assert(pump_until(function() return concurrent_done >= concurrent_total end, 10.0), "concurrent http timed out")
    assert(#concurrent_errors == 0, "concurrent http errors: " .. table.concat(concurrent_errors, "; "))
    for _, request in ipairs(concurrent_requests) do
        request:close()
    end
    concurrent_requests = nil
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0), "concurrent http handles leaked")
    print("http sharded concurrent requests ok: workers=" .. tostring(workers))

    local stream_chunks = {}
    local stream_result = { done = false }
    local stream_handle = assert(selenite.http.stream(base .. "/stream", function(update)
        if update.done then
            stream_result.done = true
            stream_result.status = update.status
            stream_result.headers = update.headers
        elseif update.body ~= "" then
            stream_chunks[#stream_chunks + 1] = update.body
        end
    end))
    assert(pump_until(function() return stream_result.done end, 10.0), "stream response timed out")
    assert(stream_result.status == 200, "stream status: " .. tostring(stream_result.status))
    assert(stream_result.headers["x-stream"] == "yes", "stream header missing")
    assert(table.concat(stream_chunks) == "a-b-c", "stream body: " .. table.concat(stream_chunks))
    stream_handle:close()
    stream_handle = nil
    collectgarbage("collect")

    local drain_call = http_get(base .. "/drain")
    assert(pump_until(function() return drain_call.response ~= nil or drain_call.error ~= nil end, 15.0),
        "drain response timed out workers=" .. tostring(workers))
    assert(drain_call.error == nil, "drain error: " .. tostring(drain_call.error and drain_call.error.code))
    assert(drain_call.response.status == 200, "drain status: " .. tostring(drain_call.response.status))
    assert(#drain_call.response.body == 24 * 65536, "drain body size: " .. tostring(#drain_call.response.body))
    assert(drain_call.response.body:sub(1, 1) == "d", "drain body prefix")
    drain_call.request:close()
    drain_call = nil
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0), "drain request handles leaked")
    print("http sharded stream drain ok: workers=" .. tostring(workers))

    local gc_state = { received = false }
    local gc_handle = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send("GET /echo?id=gc HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
        end,
        on_data = function(_, chunk)
            if chunk:find("ok:gc", 1, true) ~= nil then
                gc_state.received = true
            end
        end,
        on_error = function(_, err)
            keepalive_errors[#keepalive_errors + 1] = "gc: " .. tostring(err.code)
        end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000 }))
    assert(pump_until(function() return gc_state.received end, 5.0), "gc raw request timed out")
    gc_handle = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0), "gc raw handle leaked")
    local after_gc = http_get(base .. "/echo?id=aftergc")
    assert(pump_until(function() return after_gc.response ~= nil or after_gc.error ~= nil end, 5.0), "http after gc timed out")
    assert(after_gc.error == nil and after_gc.response.body == "ok:aftergc", "http after gc failed")
    after_gc.request:close()
    after_gc = nil
    collectgarbage("collect")
    print("http sharded connection close gc ok: workers=" .. tostring(workers))

    local old_socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send("GET /echo?id=old HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
        end,
        on_data = function() end,
        on_error = function() end,
        on_close = function() end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000 }))
    selenite.util.sleep(0.02)
    server:close()
    assert(not server:is_running(), "server still running after close")
    old_socket:close()
    old_socket = nil
    server = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0), "post stop handles leaked")

    local restarted = make_server(workers)
    assert(restarted:io_workers() == workers, "restarted server worker count")
    local restarted_call = http_get("http://127.0.0.1:" .. tostring(restarted:port()) .. "/echo?id=restart")
    assert(pump_until(function()
        return restarted_call.response ~= nil or restarted_call.error ~= nil
    end, 5.0), "restarted http server timed out")
    assert(restarted_call.error == nil and restarted_call.response.body == "ok:restart", "restarted http server failed")
    restarted_call.request:close()
    restarted_call = nil
    restarted:close()
    restarted = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0), "restarted server handles leaked")
    print("http sharded stop restart ok: workers=" .. tostring(workers))
end
print("E2E_HTTP_SHARDED_OK")
