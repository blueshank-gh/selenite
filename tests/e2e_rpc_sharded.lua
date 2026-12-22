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
            assert(configured.io_workers == workers, "rpc configure mismatch")
            return configured
        end
        last_code = code
        collectgarbage("collect")
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    error("rpc configure failed for workers=" .. tostring(workers) .. ": " .. tostring(last_code))
end

local function make_rpc_server(workers)
    local server, err = selenite.rpc.serve("127.0.0.1", 0, {
        io_workers = workers,
        path = "/rpc",
        methods = {
            ["math.add"] = function(params)
                return params[1] + params[2]
            end,
            ["echo.text"] = function(params)
                return params[1]
            end,
        },
    })
    assert(server ~= nil, "rpc.serve returned nil: " .. tostring(err))
    return server
end

for _, workers in ipairs(parse_worker_list()) do
    configure_workers(workers)
    local errors = {}

    local bad = selenite.rpc.serve("127.0.0.1", 0, { io_workers = "bogus" })
    assert(bad == nil, "invalid rpc io_workers accepted")
    local too_many, too_many_code = selenite.rpc.serve("127.0.0.1", 0, { io_workers = workers + 1 })
    assert(too_many == nil and too_many_code == "io_workers_unavailable",
        "rpc io_workers above runtime shards: " .. tostring(too_many_code))

    local server = make_rpc_server(workers)
    assert(server:io_workers() == workers, "rpc server workers: " .. tostring(server:io_workers()))
    assert(pump_until(function() return server:is_running() end, 3.0), "rpc server did not start")
    local base = "http://127.0.0.1:" .. tostring(server:port()) .. "/rpc"
    local client = assert(selenite.rpc.client(base, { timeout_ms = 5000 }))
    assert(client:is_open(), "rpc client not open")

    local awaited, awaited_err = selenite.util.await(function()
        local call = client:call("math.add", { 2, 3 })
        local value, err = call:await()
        call:close()
        return value, err
    end, 5.0)
    assert(awaited == 5 and awaited_err == nil, "rpc await add failed: " .. tostring(awaited))

    local call_count = 8
    local call_remaining = call_count
    local call_results = {}
    local calls = {}
    for index = 1, call_count do
        local idx = index
        local call = assert(client:call("math.add", { idx, 100 }))
        call:on_response(function(value)
            call_results[idx] = value
            call_remaining = call_remaining - 1
        end)
        call:on_error(function(err)
            errors[#errors + 1] = "call " .. tostring(idx) .. ": " .. tostring(err and err.code)
            call_remaining = call_remaining - 1
        end)
        calls[#calls + 1] = call
    end
    assert(pump_until(function() return call_remaining == 0 end, 10.0), "rpc concurrent calls timed out")
    for index = 1, call_count do
        assert(call_results[index] == index + 100, "rpc concurrent result " .. tostring(index) .. ": " .. tostring(call_results[index]))
        calls[index]:close()
    end
    calls = nil
    collectgarbage("collect")
    print("rpc sharded calls ok: workers=" .. tostring(workers))

    local gc_client = assert(selenite.rpc.client(base, { timeout_ms = 5000 }))
    local gc_value, gc_err = selenite.util.await(function()
        local call = gc_client:call("echo.text", { "gc" })
        local value, err = call:await()
        call:close()
        return value, err
    end, 5.0)
    assert(gc_value == "gc" and gc_err == nil, "rpc gc call failed")
    gc_client = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 2 end, 5.0),
        "rpc client handles leaked: " .. tostring(selenite.runtime().handles))
    client:close()
    client = nil
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles <= 1 end, 5.0),
        "rpc client close handles leaked: " .. tostring(selenite.runtime().handles))
    print("rpc sharded close gc ok: workers=" .. tostring(workers))

    server:close()
    server = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "rpc server handles leaked: " .. tostring(selenite.runtime().handles))

    local restarted = make_rpc_server(workers)
    assert(restarted:io_workers() == workers, "rpc restarted workers")
    assert(pump_until(function() return restarted:is_running() end, 3.0), "rpc restarted not running")
    local restart_client = assert(selenite.rpc.client("http://127.0.0.1:" .. tostring(restarted:port()) .. "/rpc", { timeout_ms = 5000 }))
    local restart_value, restart_err = selenite.util.await(function()
        local call = restart_client:call("math.add", { 4, 6 })
        local value, err = call:await()
        call:close()
        return value, err
    end, 5.0)
    assert(restart_value == 10 and restart_err == nil, "rpc restart call failed")
    restart_client:close()
    restart_client = nil
    restarted:close()
    restarted = nil
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0),
        "rpc restart handles leaked: " .. tostring(selenite.runtime().handles))
    assert(#errors == 0, "rpc errors: " .. table.concat(errors, "; "))
    print("rpc sharded stop restart ok: workers=" .. tostring(workers))
end
print("E2E_RPC_SHARDED_OK")
