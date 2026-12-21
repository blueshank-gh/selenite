local function env_int(name, default)
    local raw = os.getenv(name)
    if raw == nil or raw == "" then
        return default
    end
    local value = tonumber(raw)
    if value == nil then
        return default
    end
    return math.floor(value)
end

local HTTP_PORT = env_int("SELENITE_BENCH_HTTP_PORT", 19500)
local RPC_PORT = env_int("SELENITE_BENCH_RPC_PORT", 19501)
local WS_PORT = env_int("SELENITE_BENCH_WS_PORT", 19502)
local PORTS_FILE = os.getenv("SELENITE_BENCH_PORTS_FILE") or "tools/bench/bench_service_ports.txt"
local SERVER_TTL = tonumber(os.getenv("SELENITE_BENCH_SERVER_TTL") or "") or 180

local BODY_1K = string.rep("A", 1024)
local BODY_256K = string.rep("L", 262144)
local POST_PREFIX = "0123456789abcdef"
local POST_BODY = string.rep(POST_PREFIX, 4096)
local POST_LEN = #POST_BODY

local note_count = 0
local running = true
local shutdown_at = nil
local errors = {}

local function record_error(where)
    return function(_, err)
        if type(err) == "table" then
            errors[#errors + 1] = where .. ":" .. tostring(err.code) .. ":" .. tostring(err.message)
        else
            errors[#errors + 1] = where .. ":" .. tostring(err)
        end
    end
end

local function bind_with_retry(base_port, factory)
    if base_port <= 0 then
        return factory(0)
    end
    for offset = 0, 9 do
        local candidate = base_port + offset
        local handle, err = factory(candidate)
        if handle ~= nil then
            return handle, nil
        end
        if err ~= "bind_error" then
            return nil, err
        end
    end
    return nil, "bind_error"
end

local http_server, http_err = bind_with_retry(HTTP_PORT, function(port)
    return selenite.http.serve("127.0.0.1", port, {
        on_request = function(req, res)
            local path = req.path
            if req.method == "GET" and path == "/get1k" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:send(BODY_1K)
            elseif req.method == "GET" and path == "/get256k" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:send(BODY_256K)
            elseif req.method == "POST" and path == "/post64k" then
                local body = req.body or ""
                if #body == POST_LEN and body:sub(1, 16) == POST_PREFIX and body:sub(-16) == POST_PREFIX then
                    res:status(200)
                    res:header("content-type", "text/plain")
                    res:send("ok:" .. tostring(#body))
                else
                    res:status(400)
                    res:send("bad:" .. tostring(#body))
                end
            elseif req.method == "GET" and path == "/__shutdown" then
                if shutdown_at == nil then
                    shutdown_at = selenite.util.now() + 0.2
                end
                res:status(200)
                res:header("content-type", "text/plain")
                res:send("bye")
            elseif req.method == "GET" and path == "/__ping" then
                res:status(200)
                res:send("pong")
            else
                res:status(404)
                res:send("missing")
            end
        end,
        on_error = record_error("http_server"),
    })
end)
if http_server == nil then
    error("service_mock http bind failed: " .. tostring(http_err))
end

local rpc_server, rpc_err = bind_with_retry(RPC_PORT, function(port)
    return selenite.rpc.serve("127.0.0.1", port, {
        path = "/rpc",
        methods = {
            ["bench.noop"] = function()
                return 1
            end,
            ["bench.echo"] = function(params)
                return { ok = true, v = params.v or 0 }
            end,
            ["bench.note"] = function(params)
                note_count = note_count + (params.n or 1)
                return true
            end,
            ["bench.count"] = function()
                return note_count
            end,
        },
    })
end)
if rpc_server == nil then
    http_server:close()
    error("service_mock rpc bind failed: " .. tostring(rpc_err))
end

local ws_server, ws_err = bind_with_retry(WS_PORT, function(port)
    return selenite.ws.listen("127.0.0.1", port, {
        send_queue_capacity = 4096,
        max_body_bytes = 8 * 1024 * 1024,
        on_message = function(self, message, binary)
            local ok, send_err
            if binary then
                ok, send_err = self:send_binary(message)
            else
                ok, send_err = self:send(message)
            end
            if ok ~= true then
                errors[#errors + 1] = "ws_send:" .. tostring(send_err)
            end
        end,
        on_error = record_error("ws_server"),
    })
end)
if ws_server == nil then
    rpc_server:close()
    http_server:close()
    error("service_mock ws bind failed: " .. tostring(ws_err))
end

selenite.runtime.on_error(function(err)
    errors[#errors + 1] = "runtime:" .. tostring(err.source) .. ":" .. tostring(err.message)
end)

local http_port = http_server:port()
local rpc_port = rpc_server:port()
local ws_port = ws_server:port()

local ports_file = io.open(PORTS_FILE, "w")
if ports_file == nil then
    ws_server:close()
    rpc_server:close()
    http_server:close()
    error("service_mock could not write ports file: " .. PORTS_FILE)
end
ports_file:write("http=" .. tostring(http_port) .. "\n")
ports_file:write("rpc=" .. tostring(rpc_port) .. "\n")
ports_file:write("ws=" .. tostring(ws_port) .. "\n")
ports_file:close()

print(string.format("READY http=%d rpc=%d ws=%d", http_port, rpc_port, ws_port))
if io.stdout and io.stdout.flush then
    io.stdout:flush()
end

local deadline = selenite.util.now() + SERVER_TTL
while running do
    selenite.runtime()
    local now = selenite.util.now()
    if shutdown_at ~= nil and now >= shutdown_at then
        running = false
    elseif now >= deadline then
        running = false
    end
end

ws_server:close()
rpc_server:close()
http_server:close()
for _ = 1, 50 do
    selenite.runtime()
end
os.remove(PORTS_FILE)

if #errors > 0 then
    print(string.format("SERVER_ERRORS count=%d first=%s", #errors, tostring(errors[1])))
end
print("DONE")
