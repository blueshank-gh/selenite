local selenite = assert(package.loadlib(assert(os.getenv("SELENITE_DLL")), "luaopen_selenite"))()

local port = tonumber(os.getenv("PORT") or "3443")
local cert_file = assert(io.open(assert(os.getenv("TLS_CERT")), "rb"))
local cert = cert_file:read("*a")
cert_file:close()
local key_file = assert(io.open(assert(os.getenv("TLS_KEY")), "rb"))
local key = key_file:read("*a")
key_file:close()

local workers = os.getenv("IO_WORKERS") or "1"
if workers ~= "1" then
    assert(selenite.runtime.configure({ io_threads = tonumber(workers) }))
end

local server = assert(selenite.http.serve("127.0.0.1", port, {
    tls = true,
    cert_pem = cert,
    key_pem = key,
    http2 = false,
    io_workers = workers,
}))

local n = -1
server:get("/", function(req, res)
    n = n + 1
    res:header("content-type", "text/html; charset=utf-8")
    res:send("Hello World! (request number: " .. n .. ")")
end)

print("listening selenite port=" .. tostring(server:port()) .. " io_workers=" .. tostring(server:io_workers()))

while true do
    selenite.runtime()
    selenite.runtime.wait()
end
