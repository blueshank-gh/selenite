local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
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

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
local cert = cert_path and cert_path ~= "" and read_pem(cert_path) or nil
local key = key_path and key_path ~= "" and read_pem(key_path) or nil
if not cert or cert == "" or not key or key == "" then
    print("rpc tls skipped: no fixture path")
    print("E2E_RPC_TLS_OK")
    return
end

local target_url = nil
local server, server_error = selenite.rpc.serve("127.0.0.1", 0, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    methods = {
        ["math.add"] = function(params)
            return params[1] + params[2]
        end,
        ["math.add_async"] = function(params)
            local promise = selenite.util.promise(function()
                return params[1] + params[2]
            end)
            return promise:await()
        end,
        ["http.fetch"] = function(params)
            local request = selenite.http.get(target_url .. "/" .. tostring(params.path))
            local response, err = request:await()
            if err then
                return nil, { code = "rpc_server_error", message = "upstream failed" }
            end
            return response.body
        end,
    },
})
if server == nil then
    assert(server_error == "tls_unavailable", "rpc tls serve error: " .. tostring(server_error))
    local client, client_error = selenite.rpc.client("https://127.0.0.1:1/")
    assert(client == nil, "rpc https client accepted without tls")
    assert(client_error == "tls_unavailable", "rpc https client error: " .. tostring(client_error))
    print("rpc tls unavailable ok")
    print("E2E_RPC_TLS_OK")
    return
end

local url = "https://127.0.0.1:" .. tostring(server:port()) .. "/"
local ok_client = assert(selenite.rpc.client(url, { verify_tls = false }))
local ok_result, ok_error = selenite.util.await(function()
    local call = ok_client:call("math.add", { 1, 2 })
    local result, err = call:await()
    call:close()
    return result, err
end, 5.0)
assert(ok_error == nil, "rpc tls call error: " .. tostring(ok_error and ok_error.code) .. " " .. tostring(ok_error and ok_error.cause))
assert(ok_result == 3, "rpc tls result: " .. tostring(ok_result))

local async_result, async_error = selenite.util.await(function()
    local call = ok_client:call("math.add_async", { 4, 5 })
    local result, err = call:await()
    call:close()
    return result, err
end, 5.0)
assert(async_error == nil, "rpc tls async call error: " .. tostring(async_error and async_error.code))
assert(async_result == 9, "rpc tls async result: " .. tostring(async_result))

local target = assert(selenite.http.serve({
    port = 0,
    on_request = function(req, res)
        res:status(200)
        res:send("tls-fetch:" .. req.path)
    end,
}))
target_url = "http://127.0.0.1:" .. tostring(target:port())
local fetch_result, fetch_error = selenite.util.await(function()
    local call = ok_client:call("http.fetch", { path = "abc" })
    local result, err = call:await()
    call:close()
    return result, err
end, 5.0)
assert(fetch_error == nil, "rpc tls async fetch error: " .. tostring(fetch_error and fetch_error.code))
assert(fetch_result == "tls-fetch:/abc", "rpc tls async fetch result: " .. tostring(fetch_result))
target:close()
ok_client:close()

local fail_client = assert(selenite.rpc.client(url, { verify_tls = true }))
local fail_result, fail_error = selenite.util.await(function()
    local call = fail_client:call("math.add", { 1, 2 })
    local result, err = call:await()
    call:close()
    return result, err
end, 5.0)
assert(fail_result == nil, "self-signed rpc tls accepted verified request")
assert(fail_error ~= nil and fail_error.cause == "tls_error",
    "rpc tls verify error: " .. tostring(fail_error and fail_error.cause))fail_client:close()
server:close()
pump_until(function() return false end, 0.05)
print("E2E_RPC_TLS_OK")
