local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function fetch(url, options, timeout)
    local opts = {}
    if options then
        for key, value in pairs(options) do
            opts[key] = value
        end
    end
    opts.verify_tls = false
    local result = {}
    local request = assert(selenite.http.get(url, function(response, err)
        result.response = response
        result.error = err
    end, opts))
    assert(pump_until(function() return result.response ~= nil or result.error ~= nil end, timeout or 5.0),
        "http2 off request timed out")
    request:close()
    return result.response, result.error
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
    print("http2 off skipped: no fixture path")
    print("E2E_HTTP2_OFF_OK")
    return
end

local server, server_error = selenite.http.serve("127.0.0.1", 0, {
    tls = true,
        cert_pem = cert,
        key_pem = key,
    http2 = true,
    on_request = function(req, res)
        res:status(200)
        res:send("unexpected")
    end,
})
if server ~= nil then
    server:close()
end
assert(server == nil, "http2=true should fail when HTTP/2 is not compiled in")
assert(server_error == "http2_unavailable", "http2 unavailable error: " .. tostring(server_error))
print("http2 unavailable option ok")

local h1_server, h1_server_error = selenite.http.serve("127.0.0.1", 0, {
    tls = true,
        cert_pem = cert,
        key_pem = key,
    http2 = false,
    on_request = function(req, res)
        res:status(200)
        res:send("h1:" .. req.http_version)
    end,
})
assert(h1_server ~= nil, "http2=false server error: " .. tostring(h1_server_error))
local base = "https://127.0.0.1:" .. tostring(h1_server:port())
local response, response_error = fetch(base .. "/", { http_version = "auto" })
assert(response_error == nil, "http2 off fetch error: " .. tostring(response_error and response_error.code))
assert(response.http_version == "1.1", "http2 off negotiated: " .. tostring(response.http_version))
assert(response.body == "h1:1.1", "http2 off body: " .. tostring(response.body))
h1_server:close()
print("http2 false option ok")
print("E2E_HTTP2_OFF_OK")
