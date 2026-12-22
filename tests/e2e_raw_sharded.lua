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

local function try_tcp_listener(base_port, callbacks, options)
    for offset = 0, 30 do
        local state = { failed = false, accepted = {} }
        local port = base_port + offset
        local listener = selenite.raw.tcp_listen("127.0.0.1", port, {
            on_accept = function(self, socket)
                state.accepted[#state.accepted + 1] = socket
                if callbacks.on_accept then
                    callbacks.on_accept(self, socket, state)
                end
            end,
            on_error = function(self, err)
                if err ~= nil and err.code == "bind_error" then
                    state.failed = true
                    return
                end
                if callbacks.on_error then
                    callbacks.on_error(self, err)
                end
            end,
            on_close = callbacks.on_close,
        }, options or { read_timeout_ms = 5000, write_timeout_ms = 5000 })
        if listener ~= nil then
            local deadline = selenite.util.now() + 0.05
            while selenite.util.now() < deadline and not state.failed do
                selenite.runtime()
                selenite.util.sleep(0.002)
            end
            selenite.runtime()
            if not state.failed then
                return listener, port, state
            end
            listener:close()
            selenite.runtime()
            selenite.util.sleep(0.002)
        end
    end
    error("could not bind tcp listener at base port " .. tostring(base_port))
end

local function bind_udp_server(base_port, callbacks, options)
    for offset = 0, 30 do
        local state = { failed = false }
        local port = base_port + offset
        local server = selenite.raw.udp_bind("127.0.0.1", port, {
            on_data = callbacks.on_data,
            on_error = function(self, err)
                if err ~= nil and err.code == "bind_error" then
                    state.failed = true
                    return
                end
                if callbacks.on_error then
                    callbacks.on_error(self, err)
                end
            end,
        }, options)
        if server ~= nil then
            local deadline = selenite.util.now() + 0.05
            while selenite.util.now() < deadline and not state.failed do
                selenite.runtime()
                selenite.util.sleep(0.002)
            end
            selenite.runtime()
            if not state.failed then
                return server, port
            end
            server:close()
            selenite.runtime()
            selenite.util.sleep(0.002)
        end
    end
    error("could not bind udp server at base port " .. tostring(base_port))
end

local function run_worker_suite(workers)
    local configured = selenite.runtime.configure({ io_threads = workers })
    assert(configured ~= nil, "configure failed for workers=" .. tostring(workers))
    assert(configured.io_workers == workers, "io_workers mismatch for workers=" .. tostring(workers))
    local stats = selenite.runtime.stats()
    assert(stats.io_workers == workers, "stats io_workers mismatch")
    assert(stats.cpu_budget >= 1, "stats cpu_budget missing")

    local base_port = 36000 + workers * 1000
    local errors = {}

    local echo_listener, echo_port = try_tcp_listener(base_port, {
        on_accept = function(self, socket, state)
            socket:on_data(function(conn, chunk)
                conn:send(chunk)
            end)
            socket:on_error(function(_, err)
                if err.code ~= "socket_error" then
                    errors[#errors + 1] = "echo server: " .. tostring(err.code) .. " " .. tostring(err.message)
                end
            end)
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "echo listener: " .. tostring(err.code) .. " " .. tostring(err.message)
        end,
    })

    local client_count = math.max(4, workers * 2)
    local clients = {}
    for index = 1, client_count do
        local state = { connected = false, received = "", closed = false, error = nil, expected = "" }
        local parts = {}
        for part = 1, 8 do
            local letter = string.char(65 + ((index + part) % 26))
            parts[part] = string.rep(letter, 64) .. ":" .. tostring(index) .. ":" .. tostring(part) .. ";"
        end
        state.expected = table.concat(parts)
        local client = assert(selenite.raw.tcp_connect("127.0.0.1", echo_port, {
            on_connect = function(self)
                state.connected = true
                for _, part in ipairs(parts) do
                    assert(self:send(part) == true, "client send failed")
                end
            end,
            on_data = function(_, chunk)
                state.received = state.received .. chunk
            end,
            on_error = function(_, err)
                state.error = err
            end,
            on_close = function()
                state.closed = true
            end,
        }, { read_timeout_ms = 5000, write_timeout_ms = 5000, nodelay = true }))
        clients[#clients + 1] = { handle = client, state = state }
    end

    assert(pump_until(function()
        for _, entry in ipairs(clients) do
            if not entry.state.connected or #entry.state.received < #entry.state.expected then
                return false
            end
        end
        return true
    end, 10.0), "echo clients timed out for workers=" .. tostring(workers))
    for _, entry in ipairs(clients) do
        assert(entry.state.error == nil, "echo client error: " .. tostring(entry.state.error and entry.state.error.code))
        assert(entry.state.received == entry.state.expected, "echo data ordering mismatch for workers=" .. tostring(workers))
        assert(entry.handle:close() == true, "client close returned false")
        assert(entry.handle:close() == false, "second client close returned true")
    end
    assert(pump_until(function()
        return selenite.runtime().handles <= 1
    end, 5.0), "accepted echo handles did not close: " .. tostring(selenite.runtime().handles))

    local gc_state = { connected = false, received = "", expected = string.rep("G", 256) }
    local gc_client = assert(selenite.raw.tcp_connect("127.0.0.1", echo_port, {
        on_connect = function(self)
            gc_state.connected = true
            self:send(gc_state.expected)
        end,
        on_data = function(_, chunk)
            gc_state.received = gc_state.received .. chunk
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "gc client: " .. tostring(err.code)
        end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000 }))
    assert(pump_until(function()
        return gc_state.connected and gc_state.received == gc_state.expected
    end, 5.0), "gc client echo timed out")
    gc_client = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function()
        return selenite.runtime().handles <= 1
    end, 5.0), "gc client handle leaked: " .. tostring(selenite.runtime().handles))

    local timeout_listener, timeout_port, timeout_server = try_tcp_listener(base_port + 100, {
        on_accept = function(_, socket)
            socket:on_data(function() end)
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "timeout listener: " .. tostring(err.code)
        end,
    })
    local timeout_state = { connected = false, error = nil, closed = false, order = {} }
    local timeout_client = assert(selenite.raw.tcp_connect("127.0.0.1", timeout_port, {
        on_connect = function()
            timeout_state.connected = true
        end,
        on_error = function(_, err)
            timeout_state.error = err
            timeout_state.order[#timeout_state.order + 1] = "error"
        end,
        on_close = function()
            timeout_state.closed = true
            timeout_state.order[#timeout_state.order + 1] = "close"
        end,
    }, { read_timeout_ms = 80, write_timeout_ms = 5000 }))
    assert(pump_until(function()
        return timeout_state.connected and timeout_state.error ~= nil and timeout_state.closed
    end, 5.0), "timeout client did not fire for workers=" .. tostring(workers))
    assert(timeout_state.error.code == "timeout",
        "timeout code mismatch workers=" .. tostring(workers) .. ": " .. tostring(timeout_state.error.code) .. " "
            .. tostring(timeout_state.error.message))
    assert(timeout_state.error.message == "read timed out", "timeout message mismatch")
    assert(#timeout_state.order == 2 and timeout_state.order[1] == "error" and timeout_state.order[2] == "close",
        "timeout callback order changed")
    timeout_client:close()
    timeout_listener:close()
    for _, socket in ipairs(timeout_server.accepted) do
        socket:close()
    end
    pump_until(function() return false end, 0.03)

    local udp_errors = {}
    local udp_received = nil
    local udp_server, udp_port = bind_udp_server(base_port + 200, {
        on_data = function(self, data, peer)
            self:send_to(data, peer.host, peer.port)
        end,
        on_error = function(_, err)
            udp_errors[#udp_errors + 1] = "udp server: " .. tostring(err.code)
        end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000 })
    assert(udp_server ~= nil, "udp server bind failed")
    local udp_client = assert(selenite.raw.udp_bind("127.0.0.1", 0, {
        on_data = function(_, data)
            udp_received = data
        end,
        on_error = function(_, err)
            udp_errors[#udp_errors + 1] = "udp client: " .. tostring(err.code)
        end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000 }))
    selenite.util.sleep(0.03)
    selenite.runtime()
    assert(udp_client:send_to("udp shard " .. tostring(workers), "127.0.0.1", udp_port) == true, "udp send failed")
    assert(pump_until(function() return udp_received ~= nil end, 5.0), "udp echo timed out for workers=" .. tostring(workers))
    assert(udp_received == "udp shard " .. tostring(workers),
        "udp echo mismatch workers=" .. tostring(workers) .. " got=" .. tostring(udp_received))
    assert(#udp_errors == 0, "udp errors: " .. table.concat(udp_errors, "; "))
    assert(udp_client:close() == true and udp_server:close() == true, "udp close failed")
    pump_until(function() return false end, 0.02)

    echo_listener:close()
    assert(pump_until(function()
        return selenite.runtime().handles == 0
    end, 5.0), "handles leaked for workers=" .. tostring(workers) .. ": " .. tostring(selenite.runtime().handles))
    assert(#errors == 0, "raw sharded errors for workers=" .. tostring(workers) .. ": " .. table.concat(errors, "; "))
    print("raw sharded ok: workers=" .. tostring(workers))
end

for _, workers in ipairs(parse_worker_list()) do
    run_worker_suite(workers)
end
print("E2E_RAW_SHARDED_OK")
