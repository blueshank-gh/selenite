local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
end

local workers = tonumber(os.getenv("SELENITE_IO_THREADS") or "4")
if workers == nil or workers < 1 then
    workers = 4
end
workers = math.floor(workers)
local configured = selenite.runtime.configure({ io_threads = workers })
assert(configured ~= nil and configured.io_workers == workers, "sharded shutdown configure failed")

local http_hang_started = 0
local http_finished = 0
local stream_finished = 0
local ws_opened = 0
local ws_messages = 0
local upgrade_opened = 0
local rpc_started = 0
local rpc_finished = 0
local h2_started = 0
local h2_finished = 0

local silent_sockets = {}
local silent_port = nil
local silent_listener = nil
for offset = 0, 60 do
    local state = { failed = false }
    local candidate = 46000 + workers * 200 + offset
    local listener = selenite.raw.tcp_listen("127.0.0.1", candidate, {
        on_accept = function(_, socket)
            silent_sockets[#silent_sockets + 1] = socket
            socket:on_data(function() end)
            socket:on_error(function() end)
        end,
        on_error = function(_, err)
            if err ~= nil and err.code == "bind_error" then
                state.failed = true
            end
        end,
    })
    if listener ~= nil then
        local deadline = selenite.util.now() + 0.05
        while selenite.util.now() < deadline and not state.failed do
            selenite.runtime()
            selenite.util.sleep(0.002)
        end
        selenite.runtime()
        if not state.failed then
            silent_listener = listener
            silent_port = candidate
            break
        end
        listener:close()
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
end
assert(silent_listener ~= nil and silent_port ~= nil, "sharded shutdown silent listener bind failed")
local silent_url = "http://127.0.0.1:" .. tostring(silent_port) .. "/"

local function hang_wait()
    local request = assert(selenite.http.get(silent_url, { timeout_ms = 30000 }))
    request:await()
end

local http_server = assert(selenite.http.serve("127.0.0.1", 0, {
    io_workers = workers,
    on_request = function(req, res)
        if req.path == "/hang" then
            http_hang_started = http_hang_started + 1
            hang_wait()
            http_finished = http_finished + 1
            res:status(200)
            res:send("late")
        else
            res:status(200)
            res:send("ok")
        end
    end,
}))
assert(http_server:io_workers() == workers, "sharded shutdown http workers")
http_server:ws("/ws", {
    on_open = function()
        upgrade_opened = upgrade_opened + 1
    end,
    on_message = function(self, message)
        self:send("upgrade:" .. message)
    end,
})

local ws_server = assert(selenite.ws.listen("127.0.0.1", 0, {
    io_workers = workers,
    on_message = function(self, message, binary)
        if not binary then
            ws_messages = ws_messages + 1
            self:send("echo:" .. message)
        end
    end,
}))
assert(ws_server:io_workers() == workers, "sharded shutdown ws workers")

local rpc_server = assert(selenite.rpc.serve("127.0.0.1", 0, {
    io_workers = workers,
    path = "/rpc",
    methods = {
        ["slow"] = function()
            rpc_started = rpc_started + 1
            hang_wait()
            rpc_finished = rpc_finished + 1
            return true
        end,
    },
}))
assert(pump_until(function() return rpc_server:is_running() end, 3.0), "sharded shutdown rpc not running")
local rpc_client = assert(selenite.rpc.client("http://127.0.0.1:" .. tostring(rpc_server:port()) .. "/rpc", { timeout_ms = 30000 }))

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
local h2_server = nil
if cert_path and cert_path ~= "" and key_path and key_path ~= "" then
    local cert = read_pem(cert_path)
    local key = read_pem(key_path)
    h2_server = selenite.http.serve("127.0.0.1", 0, {
        tls = true,
        cert_pem = cert,
        key_pem = key,
        http2 = true,
        io_workers = workers,
        shutdown_timeout_ms = 500,
        on_request = function(req, res)
            if req.path == "/hang" then
                h2_started = h2_started + 1
                hang_wait()
                h2_finished = h2_finished + 1
                res:status(200)
                res:send("late")
            else
                res:status(200)
                res:send("ok")
            end
        end,
    })
    if h2_server ~= nil then
        assert(h2_server:io_workers() == workers, "sharded shutdown h2 workers")
    end
end

local base = "http://127.0.0.1:" .. tostring(http_server:port())
local raw_sockets = {}
for index = 1, 4 do
    local socket = assert(selenite.raw.tcp_connect("127.0.0.1", http_server:port(), {
        on_connect = function(self)
            self:send("GET /hang?id=raw" .. tostring(index) .. " HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
        end,
        on_data = function() end,
        on_error = function() end,
        on_close = function() end,
    }, { read_timeout_ms = 5000, write_timeout_ms = 5000 }))
    raw_sockets[#raw_sockets + 1] = socket
end

local http_requests = {}
for index = 1, 3 do
    local request = assert(selenite.http.get(base .. "/hang?id=" .. tostring(index), function(response, err)
        if response ~= nil or err ~= nil then
            http_finished = http_finished + 1
        end
    end, { timeout_ms = 30000 }))
    http_requests[#http_requests + 1] = request
end
local stream_request = assert(selenite.http.stream(base .. "/hang", function(update)
    if update.done then
        stream_finished = stream_finished + 1
    end
end))

local ws_clients = {}
for index = 1, 4 do
    local client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(ws_server:port()) .. "/", {
        on_open = function(self)
            ws_opened = ws_opened + 1
            self:send("armed" .. tostring(index))
        end,
        on_message = function() end,
        on_error = function() end,
    }))
    ws_clients[#ws_clients + 1] = client
end

local upgrade_clients = {}
for index = 1, 2 do
    local client = assert(selenite.ws.connect("ws://127.0.0.1:" .. tostring(http_server:port()) .. "/ws", {
        on_open = function(self)
            self:send("armed" .. tostring(index))
        end,
        on_message = function() end,
        on_error = function() end,
    }))
    upgrade_clients[#upgrade_clients + 1] = client
end

local rpc_calls = {}
for index = 1, 3 do
    local call = assert(rpc_client:call("slow", { index }))
    call:on_response(function()
        rpc_finished = rpc_finished + 1
    end)
    call:on_error(function()
        rpc_finished = rpc_finished + 1
    end)
    rpc_calls[#rpc_calls + 1] = call
end

local h2_requests = {}
if h2_server ~= nil then
    local h2_base = "https://127.0.0.1:" .. tostring(h2_server:port())
    for index = 1, 3 do
        local request = assert(selenite.http.get(h2_base .. "/hang?id=" .. tostring(index), function(response, err)
            if response ~= nil or err ~= nil then
                h2_finished = h2_finished + 1
            end
        end, { verify_tls = false, http_version = "2", timeout_ms = 30000 }))
        h2_requests[#h2_requests + 1] = request
    end
end

assert(pump_until(function()
    if http_hang_started < 3 then
        return false
    end
    if ws_opened < 4 then
        return false
    end
    if upgrade_opened < 2 then
        return false
    end
    if rpc_started < 3 then
        return false
    end
    if h2_server ~= nil and h2_started < 3 then
        return false
    end
    return true
end, 10.0), "sharded shutdown did not arm: http=" .. tostring(http_hang_started)
    .. " ws=" .. tostring(ws_opened) .. " upgrade=" .. tostring(upgrade_opened)
    .. " rpc=" .. tostring(rpc_started) .. " h2=" .. tostring(h2_started))

for _, socket in ipairs(raw_sockets) do
    socket:send("GET /hang?id=extra HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
end
selenite.util.sleep(0.05)
local stats = selenite.runtime.stats()
assert(stats.io_workers == workers, "sharded shutdown stats io_workers mismatch")
assert(http_finished == 0, "sharded shutdown http handler finished early")
assert(stream_finished == 0, "sharded shutdown stream finished early")
assert(rpc_finished == 0, "sharded shutdown rpc handler finished early")
assert(h2_finished == 0, "sharded shutdown h2 handler finished early")
print("sharded shutdown armed: workers=" .. tostring(workers) .. " queued=" .. tostring(stats.queued)
    .. " handles=" .. tostring(selenite.runtime().handles))
print("E2E_SHARDED_SHUTDOWN_ARMED")
