local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local workers = tonumber(os.getenv("SELENITE_IO_THREADS") or "4")
if workers == nil or workers < 1 then
    workers = 4
end
workers = math.floor(workers)
local configured = selenite.runtime.configure({ io_threads = workers })
assert(configured ~= nil and configured.io_workers == workers, "shutdown configure failed")

local base_port = 45000 + workers * 500
local listener = nil
local port = nil
local listener_failed = false
local accepted = {}
for offset = 0, 30 do
    listener_failed = false
    accepted = {}
    local candidate_port = base_port + offset
    listener = assert(selenite.raw.tcp_listen("127.0.0.1", candidate_port, {
        on_accept = function(_, socket)
            accepted[#accepted + 1] = socket
            socket:on_data(function() end)
        end,
        on_error = function(_, err)
            if err ~= nil and err.code == "bind_error" then
                listener_failed = true
            end
        end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000, nodelay = true }))
    local deadline = selenite.util.now() + 0.05
    while selenite.util.now() < deadline and not listener_failed do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    if not listener_failed then
        port = candidate_port
        break
    end
    listener:close()
    listener = nil
    selenite.runtime()
    selenite.util.sleep(0.002)
end
assert(listener ~= nil and port ~= nil, "shutdown listener bind failed")

local clients = {}
local connected = 0
for index = 1, 8 do
    local client = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function()
            connected = connected + 1
        end,
        on_data = function() end,
        on_error = function() end,
        on_close = function() end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000, nodelay = true }))
    clients[#clients + 1] = client
end
assert(pump_until(function()
    return connected >= #clients and #accepted >= #clients
end, 10.0), "shutdown raw connections did not establish: connected=" .. tostring(connected) .. " accepted=" .. tostring(#accepted))

local payload = string.rep("P", 512)
for _, socket in ipairs(accepted) do
    for _ = 1, 4 do
        assert(socket:send(payload) == true, "shutdown pending send failed")
    end
end
local payload_from_client = string.rep("C", 256)
for _, client in ipairs(clients) do
    for _ = 1, 4 do
        assert(client:send(payload_from_client) == true, "shutdown pending client send failed")
    end
end
selenite.util.sleep(0.08)
local stats = selenite.runtime.stats()
assert(stats.queued > 0, "no pending raw events queued before shutdown")
assert(stats.io_workers == workers, "shutdown stats io_workers mismatch")
print("raw shutdown armed: workers=" .. tostring(workers) .. " queued=" .. tostring(stats.queued) .. " handles=" .. tostring(selenite.runtime().handles))
print("E2E_RAW_SHUTDOWN_ARMED")
