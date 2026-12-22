local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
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
            assert(configured.io_workers == workers, "http2 configure mismatch")
            return configured
        end
        last_code = code
        collectgarbage("collect")
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    error("http2 configure failed for workers=" .. tostring(workers) .. ": " .. tostring(last_code))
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
    print("http2 sharded skipped: no fixture path")
    print("E2E_HTTP2_SHARDED_OK")
    return
end
local cert = read_pem(cert_path)
local key = read_pem(key_path)

local function make_server(workers)
    local server, err = selenite.http.serve("127.0.0.1", 0, {
        tls = true,
        cert_pem = cert,
        key_pem = key,
        http2 = true,
        io_workers = workers,
        handler_timeout_ms = 5000,
        on_request = function(req, res)
            if req.path == "/h2" then
                local id = tostring((req.query and req.query.id) or "")
                res:status(200)
                res:header("content-type", "text/plain")
                res:send("h2:" .. id)
            elseif req.path == "/stream" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:header("x-stream", "yes")
                res:write("one-")
                res:write("two-")
                res:finish("three")
            else
                res:status(404)
                res:send("missing")
            end
        end,
    })
    if server == nil then
        assert(err == "tls_unavailable", "http2 tls serve error: " .. tostring(err))
    end
    return server, err
end

for _, workers in ipairs(parse_worker_list()) do
    configure_workers(workers)
    local server, server_err = make_server(workers)
    if server == nil then
        print("http2 sharded skipped: tls unavailable")
        print("E2E_HTTP2_SHARDED_OK")
        return
    end
    assert(server_err == nil, "http2 serve error: " .. tostring(server_err))
    assert(server:io_workers() == workers, "http2 server workers: " .. tostring(server:io_workers()))
    local base = "https://127.0.0.1:" .. tostring(server:port())

    local total = 8
    local remaining = total
    local errors = {}
    local requests = {}
    for index = 1, total do
        local idx = index
        local request = assert(selenite.http.get(base .. "/h2?id=" .. tostring(idx), function(response, err)
            if err ~= nil then
                errors[#errors + 1] = "req " .. tostring(idx) .. ": " .. tostring(err.code)
            elseif response == nil or response.status ~= 200 or response.body ~= ("h2:" .. tostring(idx)) then
                errors[#errors + 1] = "req " .. tostring(idx) .. " body=" .. tostring(response and response.body)
            elseif response.http_version ~= "2" then
                errors[#errors + 1] = "req " .. tostring(idx) .. " version=" .. tostring(response.http_version)
            end
            remaining = remaining - 1
        end, { verify_tls = false, http_version = "2" }))
        requests[#requests + 1] = request
    end
    assert(pump_until(function() return remaining == 0 end, 15.0), "http2 concurrent requests timed out workers=" .. tostring(workers))
    assert(#errors == 0, "http2 concurrent errors: " .. table.concat(errors, "; "))
    for _, request in ipairs(requests) do
        request:close()
    end
    requests = nil
    collectgarbage("collect")
    collectgarbage("collect")

    local stream_result = {}
    local stream_request = assert(selenite.http.get(base .. "/stream", function(response, err)
        stream_result.response = response
        stream_result.error = err
    end, { verify_tls = false, http_version = "2" }))
    assert(pump_until(function()
        return stream_result.response ~= nil or stream_result.error ~= nil
    end, 10.0), "http2 stream request timed out")
    assert(stream_result.error == nil, "http2 stream error")
    assert(stream_result.response.status == 200, "http2 stream status")
    assert(stream_result.response.headers["x-stream"] == "yes", "http2 stream header")
    assert(stream_result.response.body == "one-two-three", "http2 stream body: " .. tostring(stream_result.response.body))
    stream_request:close()
    stream_result = nil
    stream_request = nil
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0),
        "http2 request handles leaked: " .. tostring(selenite.runtime().handles))

    server:close()
    server = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "http2 server handles leaked: " .. tostring(selenite.runtime().handles))

    local restarted, restart_err = make_server(workers)
    assert(restarted ~= nil, "http2 restart server failed: " .. tostring(restart_err))
    assert(restarted:io_workers() == workers, "http2 restarted workers")
    local restart_result = {}
    local restart_request = assert(selenite.http.get("https://127.0.0.1:" .. tostring(restarted:port()) .. "/h2?id=restart", function(response, err)
        restart_result.response = response
        restart_result.error = err
    end, { verify_tls = false, http_version = "2" }))
    assert(pump_until(function()
        return restart_result.response ~= nil or restart_result.error ~= nil
    end, 10.0), "http2 restart request timed out")
    assert(restart_result.error == nil and restart_result.response.body == "h2:restart", "http2 restart request failed")
    restart_request:close()
    restart_request = nil
    restart_result = nil
    restarted:close()
    restarted = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "http2 restart handles leaked: " .. tostring(selenite.runtime().handles))
    print("http2 sharded ok: workers=" .. tostring(workers))
end
print("E2E_HTTP2_SHARDED_OK")
