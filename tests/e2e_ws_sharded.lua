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
            assert(configured.io_workers == workers, "ws configure mismatch")
            return configured
        end
        last_code = code
        collectgarbage("collect")
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    error("ws configure failed for workers=" .. tostring(workers) .. ": " .. tostring(last_code))
end

for _, workers in ipairs(parse_worker_list()) do
    configure_workers(workers)
    local errors = {}

    local ws_server = selenite.ws.listen("127.0.0.1", 0, {
        io_workers = workers,
        on_message = function(self, message, binary)
            if binary then
                self:send_binary("bin:" .. message)
            else
                self:send("echo:" .. message)
            end
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "server: " .. tostring(err.code) .. " " .. tostring(err.message)
        end,
    })
    assert(ws_server ~= nil, "ws.listen returned nil for workers=" .. tostring(workers))
    assert(ws_server:io_workers() == workers, "ws server workers: " .. tostring(ws_server:io_workers()))
    local ws_url = "ws://127.0.0.1:" .. tostring(ws_server:port()) .. "/echo"

    local client_count = 6
    local clients = {}
    local done_count = 0
    for index = 1, client_count do
        local idx = index
        local state = { opened = false, text = nil, binary = nil, done = false }
        local handle = assert(selenite.ws.connect(ws_url, {
            on_open = function(self)
                state.opened = true
                self:send("m" .. tostring(idx))
                self:send_binary("b" .. tostring(idx))
            end,
            on_message = function(_, message, binary)
                if binary then
                    state.binary = message
                else
                    state.text = message
                end
                if state.text ~= nil and state.binary ~= nil and not state.done then
                    state.done = true
                    done_count = done_count + 1
                end
            end,
            on_error = function(_, err)
                errors[#errors + 1] = "client " .. tostring(idx) .. ": " .. tostring(err.code)
            end,
        }))
        clients[#clients + 1] = { handle = handle, state = state }
    end
    assert(pump_until(function() return done_count >= client_count end, 10.0),
        "ws concurrent echo timed out workers=" .. tostring(workers))
    for index, entry in ipairs(clients) do
        assert(entry.state.opened, "ws client did not open")
        assert(entry.state.text == "echo:m" .. tostring(index), "ws text mismatch: " .. tostring(entry.state.text))
        assert(entry.state.binary == "bin:b" .. tostring(index), "ws binary mismatch: " .. tostring(entry.state.binary))
        if index % 2 == 0 then
            entry.handle:close()
        end
        entry.handle = nil
    end
    clients = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0),
        "ws handles leaked after close: " .. tostring(selenite.runtime().handles))
    print("ws sharded echo close ok: workers=" .. tostring(workers))

    local gc_state = { got = nil }
    local gc_client = assert(selenite.ws.connect(ws_url, {
        on_open = function(self)
            self:send("gc")
        end,
        on_message = function(_, message, binary)
            if not binary then
                gc_state.got = message
            end
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "gc client: " .. tostring(err.code)
        end,
    }))
    assert(pump_until(function() return gc_state.got ~= nil end, 5.0), "ws gc echo timed out")
    assert(gc_state.got == "echo:gc", "ws gc echo mismatch")
    gc_client = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0),
        "ws gc handle leaked: " .. tostring(selenite.runtime().handles))
    local after_gc = { got = nil }
    local after_gc_client = assert(selenite.ws.connect(ws_url, {
        on_open = function(self)
            self:send("aftergc")
        end,
        on_message = function(_, message, binary)
            if not binary then
                after_gc.got = message
            end
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "after gc: " .. tostring(err.code)
        end,
    }))
    assert(pump_until(function() return after_gc.got ~= nil end, 5.0), "ws after gc timed out")
    assert(after_gc.got == "echo:aftergc", "ws after gc mismatch")
    after_gc_client:close()
    after_gc_client = nil
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0),
        "ws after gc handle leaked: " .. tostring(selenite.runtime().handles))
    print("ws sharded gc ok: workers=" .. tostring(workers))

    local http_server = assert(selenite.http.serve("127.0.0.1", 0, { io_workers = workers }))
    assert(http_server:io_workers() == workers, "http upgrade server worker count")
    http_server:ws("/ws", {
        on_message = function(self, message, binary)
            if not binary then
                self:send("upgrade:" .. message)
            end
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "upgrade server: " .. tostring(err.code)
        end,
    })
    local upgrade_url = "ws://127.0.0.1:" .. tostring(http_server:port()) .. "/ws"
    local upgrade_count = 4
    local upgrade_done = 0
    local upgrade_clients = {}
    for index = 1, upgrade_count do
        local idx = index
        local state = { got = nil }
        local handle = assert(selenite.ws.connect(upgrade_url, {
            on_open = function(self)
                self:send("u" .. tostring(idx))
            end,
            on_message = function(_, message, binary)
                if not binary and state.got == nil then
                    state.got = message
                    upgrade_done = upgrade_done + 1
                end
            end,
            on_error = function(_, err)
                errors[#errors + 1] = "upgrade client " .. tostring(idx) .. ": " .. tostring(err.code)
            end,
        }))
        upgrade_clients[#upgrade_clients + 1] = { handle = handle, state = state, idx = idx }
    end
    assert(pump_until(function() return upgrade_done >= upgrade_count end, 10.0), "http ws upgrade timed out")
    for _, entry in ipairs(upgrade_clients) do
        assert(entry.state.got == "upgrade:u" .. tostring(entry.idx), "http upgrade echo mismatch")
        entry.handle:close()
        entry.handle = nil
    end
    upgrade_clients = nil
    collectgarbage("collect")
    collectgarbage("collect")

    local upgrade_close = { opened = false, closed = false }
    local upgrade_close_client = assert(selenite.ws.connect(upgrade_url, {
        on_open = function()
            upgrade_close.opened = true
        end,
        on_close = function()
            upgrade_close.closed = true
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "upgrade close: " .. tostring(err.code)
        end,
    }))
    assert(pump_until(function() return upgrade_close.opened end, 5.0), "http upgrade close client did not open")
    assert(http_server:close() == true, "http server close returned false")
    assert(pump_until(function() return upgrade_close.closed or upgrade_close_client:is_closed() end, 3.0),
        "http server close did not close upgraded websocket")
    upgrade_close_client:close()
    upgrade_close_client = nil
    http_server = nil
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0),
        "http upgrade handles leaked: " .. tostring(selenite.runtime().handles))
    print("ws sharded http upgrade ok: workers=" .. tostring(workers))

    local ws_close = { opened = false, closed = false }
    local ws_close_client = assert(selenite.ws.connect(ws_url, {
        on_open = function()
            ws_close.opened = true
        end,
        on_close = function()
            ws_close.closed = true
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "ws close: " .. tostring(err.code)
        end,
    }))
    assert(pump_until(function() return ws_close.opened end, 5.0), "ws close client did not open")
    assert(ws_server:close() == true, "ws server close returned false")
    assert(pump_until(function() return ws_close.closed or ws_close_client:is_closed() end, 3.0),
        "ws server close did not close active websocket")
    ws_close_client:close()
    ws_close_client = nil
    ws_server = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "ws server handles leaked: " .. tostring(selenite.runtime().handles))

    local restarted = assert(selenite.ws.listen("127.0.0.1", 0, {
        io_workers = workers,
        on_message = function(self, message)
            self:send("restart:" .. message)
        end,
    }))
    assert(restarted:io_workers() == workers, "ws restarted workers")
    local restart_state = { got = nil }
    local restart_client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(restarted:port()) .. "/", {
        on_open = function(self)
            self:send("ping")
        end,
        on_message = function(_, message)
            restart_state.got = message
        end,
        on_error = function(_, err)
            errors[#errors + 1] = "restart client: " .. tostring(err.code)
        end,
    }))
    assert(pump_until(function() return restart_state.got ~= nil end, 5.0), "ws restart echo timed out")
    assert(restart_state.got == "restart:ping", "ws restart echo mismatch")
    restart_client:close()
    restart_client = nil
    restarted:close()
    restarted = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "ws restart handles leaked: " .. tostring(selenite.runtime().handles))
    assert(#errors == 0, "ws errors: " .. table.concat(errors, "; "))
    print("ws sharded stop restart ok: workers=" .. tostring(workers))
end
print("E2E_WS_SHARDED_OK")
