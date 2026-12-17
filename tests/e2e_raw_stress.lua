local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.001)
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

local function bind_tcp_listener(base_port, callbacks, options)
    for offset = 0, 30 do
        local state = { failed = false }
        local listener = selenite.raw.tcp_listen("127.0.0.1", base_port + offset, {
            on_accept = callbacks.on_accept,
            on_error = function(self, err)
                if err ~= nil and err.code == "bind_error" then
                    state.failed = true
                    return
                end
                if callbacks.on_error then
                    callbacks.on_error(self, err)
                end
            end,
        }, options or { read_timeout_ms = 5000, write_timeout_ms = 5000 })
        if listener ~= nil then
            local deadline = selenite.util.now() + 0.05
            while selenite.util.now() < deadline and not state.failed do
                selenite.runtime()
                selenite.util.sleep(0.002)
            end
            selenite.runtime()
            if not state.failed then
                return listener, base_port + offset
            end
            listener:close()
            selenite.runtime()
            selenite.util.sleep(0.002)
        end
    end
    error("could not bind stress listener")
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

local iterations = tonumber(os.getenv("SELENITE_STRESS_ITERATIONS") or "16")

for _, workers in ipairs(parse_worker_list()) do
    local configured = selenite.runtime.configure({ io_threads = workers })
    assert(configured ~= nil and configured.io_workers == workers, "stress configure failed")

    local base_port = 40000 + workers * 500
    local errors = {}
    local listener, port = bind_tcp_listener(base_port, {
        on_accept = function(_, socket)
            socket:on_data(function(conn, chunk)
                conn:send(chunk)
            end)
            socket:on_error(function(_, err)
                if err.code ~= "socket_error" then
                    errors[#errors + 1] = "echo: " .. tostring(err.code)
                end
            end)
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "listener: " .. tostring(err.code)
        end,
    })

    local udp_server, udp_port = bind_udp_server(base_port + 200, {
        on_data = function(self, data, peer)
            self:send_to(data, peer.host, peer.port)
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "udp server: " .. tostring(err.code)
        end,
    }, { read_timeout_ms = 60000, write_timeout_ms = 5000 })
    assert(udp_server ~= nil, "udp server bind failed")
    local baseline_handles = selenite.runtime().handles
    assert(baseline_handles <= 2, "unexpected baseline handles: " .. tostring(baseline_handles))

    for iteration = 1, iterations do
        local batch = 3
        local clients = {}
        for slot = 1, batch do
            local payload = string.rep(string.char(65 + ((iteration + slot) % 26)), 128) .. ":" .. tostring(iteration) .. ":" .. tostring(slot)
            local state = { connected = false, received = "" }
            local client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
                on_connect = function(self)
                    state.connected = true
                    assert(self:send(payload) == true, "stress send failed")
                end,
                on_data = function(_, chunk)
                    state.received = state.received .. chunk
                end,
                on_error = function(_, err)
                    errors[#errors + 1] = "stress client: " .. tostring(err.code)
                end,
            }, { read_timeout_ms = 5000, write_timeout_ms = 5000, nodelay = true }))
            clients[#clients + 1] = { handle = client, payload = payload, state = state }
        end
        assert(pump_until(function()
            for _, entry in ipairs(clients) do
                if not entry.state.connected or #entry.state.received < #entry.payload then
                    return false
                end
            end
            return true
        end, 10.0), "stress echo timed out iteration=" .. tostring(iteration))
        for index, entry in ipairs(clients) do
            assert(entry.state.received == entry.payload, "stress echo mismatch iteration=" .. tostring(iteration))
            if (iteration + index) % 2 == 0 then
                assert(entry.handle:close() == true, "stress close failed")
            else
                entry.handle = nil
            end
        end
        clients = nil
        collectgarbage("collect")
        collectgarbage("collect")
        assert(pump_until(function()
            return selenite.runtime().handles <= baseline_handles
        end, 5.0), "stress handles leaked at iteration=" .. tostring(iteration) .. " handles=" .. tostring(selenite.runtime().handles))

        if iteration % 4 == 0 then
            local udp_payload = "udp-" .. tostring(workers) .. "-" .. tostring(iteration)
            local udp_received = nil
            local udp_client = assert(selenite.raw.udp_bind("127.0.0.1", 0, {
                on_data = function(_, data)
                    udp_received = data
                end,
                on_error = function(_, err)
                    errors[#errors + 1] = "udp client: " .. tostring(err.code)
                end,
            }, { read_timeout_ms = 5000, write_timeout_ms = 5000 }))
            assert(udp_client:send_to(udp_payload, "127.0.0.1", udp_port) == true, "udp send failed")
            assert(pump_until(function() return udp_received ~= nil end, 5.0),
                "udp stress timeout iteration=" .. tostring(iteration) .. " errors=" .. table.concat(errors, "; "))
            assert(udp_received == udp_payload, "udp stress mismatch")
            if iteration % 8 == 0 then
                udp_client = nil
                collectgarbage("collect")
                collectgarbage("collect")
            else
                udp_client:close()
            end
            assert(pump_until(function()
                return selenite.runtime().handles <= baseline_handles
            end, 5.0), "udp stress handle leaked")
        end
        selenite.runtime()
    end

    listener:close()
    udp_server:close()
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function()
        return selenite.runtime().handles == 0
    end, 5.0), "stress leaked handles for workers=" .. tostring(workers) .. ": " .. tostring(selenite.runtime().handles))
    assert(#errors == 0, "stress errors for workers=" .. tostring(workers) .. ": " .. table.concat(errors, "; "))
    print("raw stress ok: workers=" .. tostring(workers))
end
print("E2E_RAW_STRESS_OK")
