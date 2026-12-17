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
    local text = os.getenv("SELENITE_IO_THREADS") or "1,2,4"
    local out = {}
    for item in string.gmatch(text, "([^,]+)") do
        local value = tonumber(item)
        if value ~= nil and value >= 1 then
            out[#out + 1] = math.floor(value)
        end
    end
    if #out == 0 then
        out = { 1, 2, 4 }
    end
    return out
end

local function configure_workers(workers)
    local deadline = selenite.util.now() + 5.0
    local last_code = nil
    while selenite.util.now() < deadline do
        local configured, code = selenite.runtime.configure({ io_threads = workers })
        if configured ~= nil then
            assert(configured.io_workers == workers, "stress configure mismatch")
            return configured
        end
        last_code = code
        collectgarbage("collect")
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    error("stress configure failed for workers=" .. tostring(workers) .. ": " .. tostring(last_code))
end

local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
end

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
local cert = nil
local key = nil
if cert_path and cert_path ~= "" and key_path and key_path ~= "" then
    cert = read_pem(cert_path)
    key = read_pem(key_path)
end

local iterations = tonumber(os.getenv("SELENITE_STRESS_ITERATIONS") or "3")
if iterations == nil or iterations < 1 then
    iterations = 3
end

for _, workers in ipairs(parse_worker_list()) do
    configure_workers(workers)
    local errors = {}

    local http_server = assert(selenite.http.serve("127.0.0.1", 0, {
        io_workers = workers,
        on_request = function(req, res)
            if req.path == "/ping" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:send("pong:" .. tostring((req.query and req.query.id) or ""))
            else
                res:status(404)
                res:send("missing")
            end
        end,
    }))
    assert(http_server:io_workers() == workers, "stress http workers")
    http_server:ws("/ws", {
        on_message = function(self, message, binary)
            if not binary then
                self:send("up:" .. message)
            end
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "http ws: " .. tostring(err.code)
        end,
    })
    local http_port = http_server:port()

    local ws_server = assert(selenite.ws.listen("127.0.0.1", 0, {
        io_workers = workers,
        on_message = function(self, message, binary)
            if not binary then
                self:send("ws:" .. message)
            end
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "ws server: " .. tostring(err.code)
        end,
    }))
    local ws_url = "ws://127.0.0.1:" .. tostring(ws_server:port()) .. "/"

    local rpc_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
        io_workers = workers,
        path = "/rpc",
        methods = {
            ["math.add"] = function(params)
                return params[1] + params[2]
            end,
        },
    }))
    assert(pump_until(function() return rpc_server:is_running() end, 3.0), "stress rpc not running")
    local rpc_client = assert(selenite.rpc.client("http://127.0.0.1:" .. tostring(rpc_server:port()) .. "/rpc", { timeout_ms = 5000 }))

    local h2_server = nil
    local h2_base = nil
    if cert ~= nil and key ~= nil then
        local server, err = selenite.http.serve("127.0.0.1", 0, {
            tls = true,
            cert_pem = cert,
            key_pem = key,
            http2 = true,
            io_workers = workers,
            on_request = function(req, res)
                res:status(200)
                res:header("content-type", "text/plain")
                res:send("h2pong:" .. tostring((req.query and req.query.id) or ""))
            end,
        })
        if server ~= nil then
            h2_server = server
            h2_base = "https://127.0.0.1:" .. tostring(h2_server:port())
        else
            assert(err == "tls_unavailable", "stress h2 server error: " .. tostring(err))
        end
    end

    local baseline = selenite.runtime().handles
    local upgrade_url = "ws://127.0.0.1:" .. tostring(http_port) .. "/ws"

    for iteration = 1, iterations do
        local raw_count = 3
        local raw_done = 0
        local raw_handles = {}
        for slot = 1, raw_count do
            local state = { connected = false, got = nil }
            local handle = assert(selenite.raw.tcp_connect("127.0.0.1", http_port, {
                on_connect = function(self)
                    state.connected = true
                    self:send("GET /ping?id=raw" .. tostring(iteration) .. "-" .. tostring(slot)
                        .. " HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
                end,
                on_data = function(_, chunk)
                    if chunk:find("pong:raw", 1, true) ~= nil and state.got == nil then
                        state.got = chunk
                        raw_done = raw_done + 1
                    end
                end,
                on_error = function(_, err)
                    errors[#errors + 1] = "stress raw: " .. tostring(err.code)
                end,
            }, { read_timeout_ms = 5000, write_timeout_ms = 5000, nodelay = true }))
            raw_handles[#raw_handles + 1] = { handle = handle, state = state }
        end
        assert(pump_until(function() return raw_done >= raw_count end, 10.0),
            "stress raw http timed out iteration=" .. tostring(iteration))
        for index, entry in ipairs(raw_handles) do
            assert(entry.state.connected and entry.state.got ~= nil, "stress raw missing response")
            if index % 2 == 0 then
                entry.handle:close()
            end
            entry.handle = nil
        end
        raw_handles = nil
        collectgarbage("collect")

        local get_count = 4
        local get_done = 0
        local get_requests = {}
        for index = 1, get_count do
            local idx = index
            local request = assert(selenite.http.get(
                "http://127.0.0.1:" .. tostring(http_port) .. "/ping?id=g" .. tostring(idx), function(response, err)
                    if err ~= nil then
                        errors[#errors + 1] = "stress get: " .. tostring(err.code)
                    elseif response == nil or response.body ~= ("pong:g" .. tostring(idx)) then
                        errors[#errors + 1] = "stress get body: " .. tostring(response and response.body)
                    end
                    get_done = get_done + 1
                end))
            get_requests[#get_requests + 1] = request
        end
        assert(pump_until(function() return get_done >= get_count end, 10.0), "stress http get timed out")
        for index, request in ipairs(get_requests) do
            if index % 2 == 0 then
                request:close()
            end
            get_requests[index] = nil
        end
        get_requests = nil
        collectgarbage("collect")

        local ws_count = 4
        local ws_done = 0
        local ws_clients = {}
        for index = 1, ws_count do
            local idx = index
            local state = { got = nil }
            local handle = assert(selenite.ws.connect(ws_url, {
                on_open = function(self)
                    self:send("m" .. tostring(idx))
                end,
                on_message = function(_, message, binary)
                    if not binary and state.got == nil then
                        state.got = message
                        ws_done = ws_done + 1
                    end
                end,
                on_error = function(_, err)
                    errors[#errors + 1] = "stress ws: " .. tostring(err.code)
                end,
            }))
            ws_clients[#ws_clients + 1] = { handle = handle, state = state, idx = idx }
        end
        assert(pump_until(function() return ws_done >= ws_count end, 10.0), "stress ws timed out")
        for index, entry in ipairs(ws_clients) do
            assert(entry.state.got == "ws:m" .. tostring(entry.idx), "stress ws mismatch")
            if index % 2 == 0 then
                entry.handle:close()
            end
            entry.handle = nil
        end
        ws_clients = nil
        collectgarbage("collect")

        local up_count = 2
        local up_done = 0
        local up_clients = {}
        for index = 1, up_count do
            local idx = index
            local state = { got = nil }
            local handle = assert(selenite.ws.connect(upgrade_url, {
                on_open = function(self)
                    self:send("u" .. tostring(idx))
                end,
                on_message = function(_, message, binary)
                    if not binary and state.got == nil then
                        state.got = message
                        up_done = up_done + 1
                    end
                end,
                on_error = function(_, err)
                    errors[#errors + 1] = "stress upgrade: " .. tostring(err.code)
                end,
            }))
            up_clients[#up_clients + 1] = { handle = handle, state = state, idx = idx }
        end
        assert(pump_until(function() return up_done >= up_count end, 10.0), "stress http upgrade timed out")
        for _, entry in ipairs(up_clients) do
            assert(entry.state.got == "up:u" .. tostring(entry.idx), "stress upgrade mismatch")
            entry.handle:close()
            entry.handle = nil
        end
        up_clients = nil
        collectgarbage("collect")

        local rpc_count = 4
        local rpc_done = 0
        local rpc_calls = {}
        for index = 1, rpc_count do
            local idx = index
            local call = assert(rpc_client:call("math.add", { idx, iteration }))
            call:on_response(function(value)
                if value ~= idx + iteration then
                    errors[#errors + 1] = "stress rpc result: " .. tostring(value)
                end
                rpc_done = rpc_done + 1
            end)
            call:on_error(function(err)
                errors[#errors + 1] = "stress rpc: " .. tostring(err and err.code)
                rpc_done = rpc_done + 1
            end)
            rpc_calls[#rpc_calls + 1] = call
        end
        assert(pump_until(function() return rpc_done >= rpc_count end, 10.0), "stress rpc timed out")
        for _, call in ipairs(rpc_calls) do
            call:close()
        end
        rpc_calls = nil
        collectgarbage("collect")

        if h2_server ~= nil then
            local h2_count = 4
            local h2_done = 0
            local h2_requests = {}
            for index = 1, h2_count do
                local idx = index
                local request = assert(selenite.http.get(h2_base .. "/ping?id=h2" .. tostring(idx), function(response, err)
                    if err ~= nil then
                        errors[#errors + 1] = "stress h2: " .. tostring(err.code)
                    elseif response == nil or response.body ~= ("h2pong:h2" .. tostring(idx)) then
                        errors[#errors + 1] = "stress h2 body: " .. tostring(response and response.body)
                    end
                    h2_done = h2_done + 1
                end, { verify_tls = false, http_version = "2" }))
                h2_requests[#h2_requests + 1] = request
            end
            assert(pump_until(function() return h2_done >= h2_count end, 15.0), "stress h2 timed out")
            for index, request in ipairs(h2_requests) do
                if index % 2 == 0 then
                    request:close()
                end
                h2_requests[index] = nil
            end
            h2_requests = nil
            collectgarbage("collect")
        end

        collectgarbage("collect")
        collectgarbage("collect")
        assert(pump_until(function() return selenite.runtime().handles <= baseline end, 5.0),
            "stress handles leaked iteration=" .. tostring(iteration) .. " handles=" .. tostring(selenite.runtime().handles)
                .. " baseline=" .. tostring(baseline))
        selenite.runtime()
    end

    rpc_client:close()
    rpc_client = nil
    rpc_server:close()
    rpc_server = nil
    if h2_server ~= nil then
        h2_server:close()
        h2_server = nil
    end
    ws_server:close()
    ws_server = nil
    http_server:close()
    http_server = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "stress final handles leaked: " .. tostring(selenite.runtime().handles))
    assert(#errors == 0, "stress errors: " .. table.concat(errors, "; "))
    print("sharded stress ok: workers=" .. tostring(workers) .. " iterations=" .. tostring(iterations))
end
print("E2E_SHARDED_STRESS_OK")
