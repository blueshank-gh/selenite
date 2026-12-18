local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local cpu_configured, cpu_code = selenite.runtime.configure({ cpu_threads = 2, cpu_force = true })
assert(cpu_configured ~= nil and cpu_configured.cpu_workers == 2,
    "configure cpu_threads=2 failed: " .. tostring(cpu_code))
assert(selenite.runtime.stats().cpu_workers == 2, "cpu_workers stats missing")

local function make_noise_chunks(count, chunk_size, seed)
    local chunks = {}
    local x = seed
    for chunk_index = 1, count do
        local parts = {}
        for i = 1, chunk_size do
            x = (1664525 * x + 1013904223) % 2147483648
            local byte = math.floor(x / 65536) % 256
            parts[i] = string.char(byte)
        end
        chunks[chunk_index] = table.concat(parts)
    end
    return chunks
end

local function http_request(method, url, options, timeout)
    local opts = {}
    if options then
        for key, value in pairs(options) do
            opts[key] = value
        end
    end
    opts.method = method
    local result = {}
    local request = selenite.http(url, function(response, err)
        result.response = response
        result.error = err
    end, opts)
    assert(request ~= nil, method .. " request returned nil: " .. url)
    assert(pump_until(function()
        return result.response ~= nil or result.error ~= nil
    end, timeout or 5.0), method .. " request timed out: " .. url)
    request:close()
    return result.response, result.error
end

local function raw_socket(port, payload, timeout)
    local received = ""
    local closed = false
    local socket = assert(selenite.raw.tcp_connect("127.0.0.1", port, {
        on_connect = function(self)
            self:send(payload)
        end,
        on_data = function(_, chunk)
            received = received .. chunk
        end,
        on_close = function()
            closed = true
        end,
    }))
    local ok = pump_until(function()
        return closed
    end, timeout or 5.0)
    socket:close()
    assert(ok, "raw request did not close: " .. tostring(received))
    return received
end

local function raw_method(port, method, path, extra_headers, body)
    local payload = method .. " " .. path .. " HTTP/1.1\r\nHost: x\r\n"
    payload = payload .. (extra_headers or "")
    if body ~= nil then
        payload = payload .. "Content-Length: " .. tostring(#body) .. "\r\n"
    end
    payload = payload .. "Connection: close\r\n\r\n"
    if body ~= nil then
        payload = payload .. body
    end
    return raw_socket(port, payload)
end

local function raw_get(port, path, extra_headers)
    return raw_method(port, "GET", path, extra_headers)
end

local function raw_post(port, path, extra_headers, body)
    return raw_method(port, "POST", path, extra_headers, body)
end

local function parse_raw(raw)
    local header_end = raw:find("\r\n\r\n", 1, true)
    assert(header_end ~= nil, "raw response missing header terminator: " .. tostring(raw))
    local head = raw:sub(1, header_end - 1)
    local status = tonumber(head:match("^HTTP/1%.1 (%d%d%d)"))
    assert(status ~= nil, "raw response missing status: " .. tostring(head))
    local headers = {}
    for line in (head .. "\r\n"):gmatch("([^\r\n]+)\r\n") do
        local name, value = line:match("^([^:]+):%s*(.*)$")
        if name ~= nil then
            local key = name:lower()
            if headers[key] == nil then
                headers[key] = value
            else
                headers[key] = headers[key] .. ", " .. value
            end
        end
    end
    return status, headers, raw:sub(header_end + 4), head
end

local function header_token_count(value, wanted)
    if value == nil then
        return 0
    end
    local count = 0
    for token in value:gmatch("[^,]+") do
        if token:match("^%s*(.-)%s*$"):lower() == wanted then
            count = count + 1
        end
    end
    return count
end

local function header_has_token(value, wanted)
    return header_token_count(value, wanted) > 0
end

local b64 = assert(selenite.codecs.base64.decode)
local payload_json = '{"name":"lua","count":3,"text":"compressed request body"}'
local payload_form = "a=1&b=hello+world&dup=first&dup=second"
local payload_raw = string.rep("decode-me-", 20)
local gzip_json = b64("H4sIAAAAAAAC/6tWykvMTVWyUsopTVTSUUrOL80rUbIy1lEqSa0AMoACuQVFqcXFqSkKRamFpanFJQpJ+SmVSrUAPnsL/DkAAAA=")
local deflate_json = b64("eJyrVspLzE1VslLKKU1U0lFKzi/NK1GyMtZRKkmtADKAArkFRanFxakpCkWphaWpxSUKSfkplUq1ABuxE4M=")
local gzip_form = b64("H4sIAAAAAAAC/0u0NVRLss1IzcnJ1y7PL8pJUUspLbBNyywqLgGzilOT8/NSAJrS+H8mAAAA")
local deflate_form = b64("eJxLtDVUS7LNSM3Jydcuzy/KSVFLKS2wTcssKi4Bs4pTk/PzUgAEQg34")
local gzip_raw = b64("H4sIAAAAAAAC/0tJTc5PSdXNTdVNGdIsAPLNPSDIAAAA")
local deflate_raw = b64("eJxLSU3OT0nVzU3VTRnSLAAUIEdB")
local gzip_bomb = b64("H4sIAAAAAAAC/+3BAQ0AAADCoKzvX8IeDigAAADg3QBz3JmcABAAAA==")
local deflate_bomb = b64("eJztwQENAAAAwqCs71/CHg4oAAAA4N0A78sQWw==")

local probe = assert(selenite.http.serve("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = 0,
    on_request = function(req, res)
        res:status(200)
        res:header("content-type", "text/plain")
        res:send(string.rep("p", 512))
    end,
}))
local probe_port = probe:port()
local function probe_encoding(encoding)
    local raw = raw_get(probe_port, "/", "Accept-Encoding: " .. encoding .. "\r\n")
    local status, headers = parse_raw(raw)
    assert(status == 200, "probe status: " .. tostring(status))
    return headers["content-encoding"] == encoding
end
local zlib_enabled = probe_encoding("gzip")
local brotli_enabled = probe_encoding("br")
local zstd_enabled = probe_encoding("zstd")
probe:close()

if brotli_enabled or zstd_enabled then
    local codec_payload = string.rep("codec-compressible-text-", 300)
    local codec_server = assert(selenite.http.serve("127.0.0.1", 0, {
        compression = true,
        compression_min_bytes = 0,
        on_request = function(req, res)
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(codec_payload)
        end,
    }))
    local codec_port = codec_server:port()
    local function codec_get(accept_encoding)
        return parse_raw(raw_get(codec_port, "/", "Accept-Encoding: " .. accept_encoding .. "\r\n"))
    end
    local function expect_codec(accept_encoding, expected, message)
        local status, headers, body = codec_get(accept_encoding)
        assert(status == 200, message .. " status: " .. tostring(status))
        assert(headers["content-encoding"] == expected,
            message .. " encoding: " .. tostring(headers["content-encoding"]) .. " expected " .. tostring(expected))
        if expected ~= nil then
            assert(header_token_count(headers["vary"], "accept-encoding") == 1, message .. " vary: " .. tostring(headers["vary"]))
            assert(tonumber(headers["content-length"]) ~= nil and tonumber(headers["content-length"]) < #codec_payload,
                message .. " content-length: " .. tostring(headers["content-length"]))
            assert(body ~= codec_payload, message .. " body should be encoded")
        else
            assert(body == codec_payload, message .. " identity body mismatch")
        end
    end
    expect_codec("br", brotli_enabled and "br" or nil, "brotli response")
    expect_codec("zstd", zstd_enabled and "zstd" or nil, "zstd response")
    local priority = brotli_enabled and "br" or (zstd_enabled and "zstd" or nil)
    expect_codec("br, zstd, gzip, deflate", priority, "codec priority tie")
    expect_codec("*", priority, "wildcard codec priority")
    expect_codec("zstd, gzip", zstd_enabled and "zstd" or (zlib_enabled and "gzip" or nil), "zstd fallback")
    expect_codec("br;q=0.4, zstd;q=0.8", zstd_enabled and "zstd" or (brotli_enabled and "br" or nil), "codec q ordering")
    expect_codec("gzip;q=0.9, br;q=0.2", zlib_enabled and "gzip" or (brotli_enabled and "br" or nil), "gzip q over brotli")
    expect_codec("br;q=0", nil, "brotli q=0")
    local identity_status = codec_get("identity;q=0")
    assert(identity_status == 406, "identity;q=0 with available codecs should return 406: " .. tostring(identity_status))
    local br_identity_status, br_identity_headers = codec_get("identity;q=0, br")
    if brotli_enabled then
        assert(br_identity_status == 200 and br_identity_headers["content-encoding"] == "br",
            "identity;q=0 with brotli should select br")
    else
        assert(br_identity_status == 406, "identity;q=0 with unavailable brotli should return 406")
    end
    local zstd_identity_status, zstd_identity_headers = codec_get("identity;q=0, zstd")
    if zstd_enabled then
        assert(zstd_identity_status == 200 and zstd_identity_headers["content-encoding"] == "zstd",
            "identity;q=0 with zstd should select zstd")
    else
        assert(zstd_identity_status == 406, "identity;q=0 with unavailable zstd should return 406")
    end
    codec_server:close()
    print("brotli and zstd negotiation ok: br=" .. tostring(brotli_enabled) .. " zstd=" .. tostring(zstd_enabled))
end

if not zlib_enabled then
    local handler_calls = 0
    local off_server = assert(selenite.http.serve("127.0.0.1", 0, {
        compression = true,
        compression_min_bytes = 0,
        on_request = function(req, res)
            handler_calls = handler_calls + 1
            if req.path == "/text" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:send(string.rep("z", 512))
            else
                res:status(200)
                res:header("content-type", "text/plain")
                res:send("body:" .. req.body .. ":ce=" .. tostring(req.content_encoding))
            end
        end,
    }))
    local off_port = off_server:port()
    local off_raw = raw_get(off_port, "/text", "Accept-Encoding: gzip\r\n")
    local off_status, off_headers, off_body = parse_raw(off_raw)
    assert(off_status == 200, "zlib-off status: " .. tostring(off_status))
    assert(off_headers["content-encoding"] == nil, "zlib-off response should not set content-encoding")
    assert(off_body == string.rep("z", 512), "zlib-off response body mismatch")

    local off_response, off_error = http_request("GET", "http://127.0.0.1:" .. tostring(off_port) .. "/text", {
        headers = { ["accept-encoding"] = "gzip" },
    })
    assert(off_error == nil, "zlib-off client error: " .. tostring(off_error and off_error.code))
    assert(off_response.body == string.rep("z", 512), "zlib-off client body")
    assert(off_response.headers["content-encoding"] == nil, "zlib-off client content-encoding")

    handler_calls = 0
    local off_post, off_post_error = http_request("POST", "http://127.0.0.1:" .. tostring(off_port) .. "/echo", {
        headers = {
            ["content-type"] = "text/plain",
            ["content-encoding"] = "gzip",
        },
        body = gzip_raw,
    })
    assert(off_post_error == nil, "zlib-off gzip post transport error")
    assert(off_post.status == 415, "zlib-off gzip status: " .. tostring(off_post.status))
    assert(handler_calls == 0, "zlib-off gzip handler invoked")

    local off_deflate, off_deflate_error = http_request("POST", "http://127.0.0.1:" .. tostring(off_port) .. "/echo", {
        headers = {
            ["content-type"] = "text/plain",
            ["content-encoding"] = "deflate",
        },
        body = deflate_raw,
    })
    assert(off_deflate_error == nil, "zlib-off deflate post transport error")
    assert(off_deflate.status == 415, "zlib-off deflate status: " .. tostring(off_deflate.status))
    assert(handler_calls == 0, "zlib-off deflate handler invoked")

    local off_unknown, off_unknown_error = http_request("POST", "http://127.0.0.1:" .. tostring(off_port) .. "/echo", {
        headers = {
            ["content-type"] = "text/plain",
            ["content-encoding"] = "br",
        },
        body = "plain",
    })
    assert(off_unknown_error == nil, "zlib-off br post transport error")
    assert(off_unknown.status == 415, "zlib-off br status: " .. tostring(off_unknown.status))
    assert(handler_calls == 0, "zlib-off br handler invoked")

    local off_identity, off_identity_error = http_request("POST", "http://127.0.0.1:" .. tostring(off_port) .. "/echo", {
        headers = {
            ["content-type"] = "text/plain",
            ["content-encoding"] = "identity",
        },
        body = "plain-body",
    })
    assert(off_identity_error == nil, "zlib-off identity post transport error")
    assert(off_identity.status == 200, "zlib-off identity status: " .. tostring(off_identity.status))
    assert(off_identity.body == "body:plain-body:ce=identity", "zlib-off identity body: " .. tostring(off_identity.body))
    assert(handler_calls == 1, "zlib-off identity handler count: " .. tostring(handler_calls))

    off_server:close()
    pump_until(function() return false end, 0.05)
    print("zlib disabled compression behavior ok")
    print("E2E_HTTP_COMPRESSION_ZLIB_OFF_OK")
    return
end

local large_body = string.rep("compressible-text-0123456789-", 40)
local existing_body = string.rep("already-encoded-", 30)
local noise_chunks = make_noise_chunks(16, 16384, 12345)
local drain_chunks = make_noise_chunks(24, 65536, 67890)
local h2_drain_chunks = make_noise_chunks(64, 4000, 13579)
local h2_queue_first = make_noise_chunks(1, 200000, 24680)[1]
local h2_queue_second = make_noise_chunks(1, 1, 97531)[1]
local order_chunks = {}
do
    local seeds = { 111, 222, 333, 444, 555, 666, 777, 888 }
    local sizes = { 16384, 37, 9000, 1, 12288, 5, 8192, 64 }
    for i = 1, #sizes do
        order_chunks[i] = make_noise_chunks(1, sizes[i], seeds[i])[1]
    end
end
local order_expected = table.concat(order_chunks)
local h1_queue_full = 0

local server = assert(selenite.http.serve("127.0.0.1", 0, {
    compression = true,
    on_request = function(req, res)
        if req.path == "/text" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(large_body)
        elseif req.path == "/below" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(string.rep("b", 255))
        elseif req.path == "/at" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(string.rep("c", 256))
        elseif req.path == "/above" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(string.rep("d", 257))
        elseif req.path == "/json" then
            res:json({ ok = true, data = string.rep("j", 400), list = { 1, 2, 3 } })
        elseif req.path == "/queue-probe" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(h2_queue_first)
        elseif req.path == "/binary" then
            res:status(200)
            res:header("content-type", "application/octet-stream")
            res:send(string.rep("x", 400))
        elseif req.path == "/svg" then
            res:status(200)
            res:header("content-type", "image/svg+xml; charset=utf-8")
            res:send(string.rep("<svg></svg>", 40))
        elseif req.path == "/existing" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:header("content-encoding", "gzip")
            res:send(existing_body)
        elseif req.path == "/vary" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:header("vary", "Origin")
            res:send(large_body)
        elseif req.path == "/vary-existing" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:header("vary", "Origin, Accept-Encoding")
            res:send(large_body)
        elseif req.path == "/vary-star" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:header("vary", "*")
            res:send(large_body)
        elseif req.path == "/no-transform" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:header("cache-control", "public, no-transform")
            res:send(large_body)
        elseif req.path == "/range" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(large_body)
        elseif req.path == "/partial" then
            res:status(206)
            res:header("content-type", "text/plain")
            res:header("content-range", "bytes 0-99/1000")
            res:send(string.rep("r", 100))
        elseif req.path == "/head" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:send(large_body)
        elseif req.path == "/204" then
            res:status(204)
            res:header("content-type", "text/plain")
            res:send("ignored")
        elseif req.path == "/304" then
            res:status(304)
            res:header("content-type", "text/plain")
            res:send("ignored")
        elseif req.path == "/stream" then
            res:status(200)
            res:header("content-type", "text/plain")
            res:write("alpha-")
            res:write("beta-")
            res:finish("gamma")
        elseif req.path == "/order" then
            res:status(200)
            res:header("content-type", "text/plain")
            for i = 1, #order_chunks do
                local ok, write_err = res:write(order_chunks[i])
                assert(ok, "h1 order write failed: " .. tostring(write_err))
            end
            res:finish()
        elseif req.path == "/stream-binary" then
            res:status(200)
            res:header("content-type", "application/octet-stream")
            res:write("bin-")
            res:finish("ary")
        elseif req.path == "/drain" then
            res:status(200)
            res:header("content-type", "text/plain")
            for i = 1, #drain_chunks do
                while true do
                    local ok, write_err = res:write(drain_chunks[i])
                    if ok then
                        break
                    end
                    if write_err == "queue_full" then
                        h1_queue_full = h1_queue_full + 1
                        local drained, drain_err = res:drain()
                        assert(drained, tostring(drain_err))
                    else
                        error("h1 compressed drain write failed: " .. tostring(write_err))
                    end
                end
            end
            res:finish()
        elseif req.path == "/big-stream" then
            res:status(200)
            res:header("content-type", "text/plain")
            for i = 1, #noise_chunks do
                while true do
                    local ok, write_err = res:write(noise_chunks[i])
                    if ok then
                        break
                    end
                    if write_err == "queue_full" then
                        local drained, drain_err = res:drain()
                        assert(drained, tostring(drain_err))
                    else
                        error("h1 big stream write failed: " .. tostring(write_err))
                    end
                end
            end
            res:finish()
        else
            res:status(404)
            res:send("not found")
        end
    end,
}))
local port = server:port()
local base = "http://127.0.0.1:" .. tostring(port)

local probe_queue_status, probe_queue_headers = parse_raw(raw_get(port, "/queue-probe",
    "Accept-Encoding: gzip\r\n"))
assert(probe_queue_status == 200 and probe_queue_headers["content-encoding"] == "gzip",
    "queue probe compression failed")
local queue_compressed_bytes = assert(tonumber(probe_queue_headers["content-length"]),
    "queue probe content-length missing")
local h2_queue_buffer = queue_compressed_bytes - 2
assert(h2_queue_buffer > 0, "queue probe compressed size invalid")

local raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/text", "Accept-Encoding: gzip, deflate\r\n"))
assert(raw_status == 200, "gzip response status: " .. tostring(raw_status))
assert(raw_headers["content-encoding"] == "gzip", "gzip response encoding: " .. tostring(raw_headers["content-encoding"]))
assert(header_token_count(raw_headers["vary"], "accept-encoding") == 1,
    "gzip response vary: " .. tostring(raw_headers["vary"]))
assert(tonumber(raw_headers["content-length"]) ~= nil and tonumber(raw_headers["content-length"]) < #large_body,
    "gzip response content-length: " .. tostring(raw_headers["content-length"]))
assert(raw_body ~= large_body, "gzip response body should be encoded")
print("response gzip encoding headers ok")

raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: deflate\r\n"))
assert(raw_headers["content-encoding"] == "deflate", "deflate response encoding: " .. tostring(raw_headers["content-encoding"]))
print("response deflate encoding headers ok")

raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: gzip, deflate\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "q tie should prefer gzip")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: deflate, gzip\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "q tie should prefer gzip regardless of order")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: gzip;q=0.4, deflate;q=0.8\r\n"))
assert(raw_headers["content-encoding"] == "deflate", "higher deflate q should select deflate")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: GZIP\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "case-insensitive accept-encoding")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: gzip;q=0\r\n"))
assert(raw_headers["content-encoding"] == nil, "gzip q=0 should not compress")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: gzip;q=abc\r\n"))
assert(raw_headers["content-encoding"] == nil, "malformed q should be ignored")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: gzip;q=1.5\r\n"))
assert(raw_headers["content-encoding"] == nil, "q > 1 should be ignored")
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/text", "Accept-Encoding: br\r\n"))
if brotli_enabled then
    assert(raw_status == 200 and raw_headers["content-encoding"] == "br" and raw_body ~= large_body,
        "brotli response should compress")
else
    assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == large_body,
        "unavailable brotli should fall back to identity")
end
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/text", "Accept-Encoding: zstd\r\n"))
if zstd_enabled then
    assert(raw_status == 200 and raw_headers["content-encoding"] == "zstd" and raw_body ~= large_body,
        "zstd response should compress")
else
    assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == large_body,
        "unavailable zstd should fall back to identity")
end
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/text"))
assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == large_body,
    "missing accept-encoding should be identity")
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/text", "Accept-Encoding: identity\r\n"))
assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == large_body,
    "identity accept-encoding should be identity")
print("accept-encoding negotiation ok")

raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/text", "Accept-Encoding: identity;q=0\r\n"))
assert(raw_status == 406, "identity;q=0 should return 406: " .. tostring(raw_status))
assert(raw_headers["content-encoding"] == nil, "406 should not be compressed")
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: identity;q=0, br\r\n"))
if brotli_enabled then
    assert(raw_status == 200 and raw_headers["content-encoding"] == "br",
        "identity;q=0 with brotli should select br: " .. tostring(raw_status))
else
    assert(raw_status == 406, "identity;q=0 with br should return 406: " .. tostring(raw_status))
end
raw_status = parse_raw(raw_get(port, "/text", "Accept-Encoding: *;q=0\r\n"))
assert(raw_status == 406, "wildcard q=0 should return 406: " .. tostring(raw_status))
raw_status, raw_headers = parse_raw(raw_get(port, "/text", "Accept-Encoding: identity;q=0, gzip;q=0.5\r\n"))
assert(raw_status == 200 and raw_headers["content-encoding"] == "gzip",
    "identity;q=0 with gzip should compress gzip")
print("identity forbidden handling ok")

local client_response, client_error = http_request("GET", base .. "/text", {
    headers = { ["accept-encoding"] = "gzip" },
})
assert(client_error == nil, "client gzip error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == large_body, "client gzip body mismatch")
assert(client_response.headers["content-encoding"] == "gzip", "client gzip header missing")
print("libcurl gzip response decoding ok")

client_response, client_error = http_request("GET", base .. "/text", {
    headers = { ["accept-encoding"] = "deflate" },
})
assert(client_error == nil, "client deflate error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == large_body, "client deflate body mismatch")
assert(client_response.headers["content-encoding"] == "deflate", "client deflate header missing")
print("libcurl deflate response decoding ok")

client_response, client_error = http_request("GET", base .. "/text", nil)
assert(client_error == nil, "client default encoding error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == large_body, "client default body mismatch")
assert(client_response.headers["content-encoding"] ~= nil, "client default content-encoding missing")

client_response, client_error = http_request("GET", base .. "/json", {
    headers = { ["accept-encoding"] = "gzip" },
})
assert(client_error == nil, "client json error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.headers["content-encoding"] == "gzip",
    "client json content-encoding")
local decoded_json, decode_error = selenite.codecs.json.decode(client_response.body)
assert(decode_error == nil and decoded_json.ok == true and decoded_json.data == string.rep("j", 400),
    "client json decoded body mismatch")
print("res json compression ok")

raw_status, raw_headers = parse_raw(raw_get(port, "/below", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == nil, "below threshold should not compress")
raw_status, raw_headers = parse_raw(raw_get(port, "/at", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "at threshold should compress")
raw_status, raw_headers = parse_raw(raw_get(port, "/above", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "above threshold should compress")
print("compression_min_bytes threshold ok")

raw_status, raw_headers = parse_raw(raw_get(port, "/binary", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == nil, "octet-stream should not compress")
raw_status, raw_headers = parse_raw(raw_get(port, "/svg", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "image/svg+xml should compress")
print("content type filtering ok")

raw_status, raw_headers, raw_body, raw_head = parse_raw(raw_method(port, "HEAD", "/head", "Accept-Encoding: gzip\r\n"))
assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == "",
    "HEAD should skip compression")
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/204", "Accept-Encoding: gzip\r\n"))
assert(raw_status == 204 and raw_headers["content-encoding"] == nil and raw_body == "",
    "204 should skip compression")
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/304", "Accept-Encoding: gzip\r\n"))
assert(raw_status == 304 and raw_headers["content-encoding"] == nil and raw_body == "",
    "304 should skip compression")
print("no-body response skips compression ok")

raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/range", "Accept-Encoding: gzip\r\nRange: bytes=0-10\r\n"))
assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == large_body,
    "request range should skip compression")
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/partial", "Accept-Encoding: gzip\r\n"))
assert(raw_status == 206 and raw_headers["content-encoding"] == nil, "206 should skip compression")
raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/no-transform", "Accept-Encoding: gzip\r\n"))
assert(raw_status == 200 and raw_headers["content-encoding"] == nil and raw_body == large_body,
    "no-transform should skip compression")
print("range and no-transform skips ok")

raw_status, raw_headers, raw_body = parse_raw(raw_get(port, "/existing", "Accept-Encoding: gzip\r\n"))
assert(raw_status == 200 and raw_headers["content-encoding"] == "gzip", "existing encoding preserved")
assert(header_token_count(raw_headers["content-encoding"], "gzip") == 1, "existing encoding duplicated")
assert(raw_body == existing_body, "existing encoded body untouched")
assert(raw_headers["vary"] == nil, "existing encoded response vary untouched")
print("existing content-encoding untouched ok")

raw_status, raw_headers = parse_raw(raw_get(port, "/vary", "Accept-Encoding: gzip\r\n"))
assert(header_has_token(raw_headers["vary"], "origin") and header_has_token(raw_headers["vary"], "accept-encoding")
    and header_token_count(raw_headers["vary"], "accept-encoding") == 1, "vary merge failed: " .. tostring(raw_headers["vary"]))
raw_status, raw_headers = parse_raw(raw_get(port, "/vary-existing", "Accept-Encoding: gzip\r\n"))
assert(header_has_token(raw_headers["vary"], "origin") and header_token_count(raw_headers["vary"], "accept-encoding") == 1,
    "vary existing duplicate: " .. tostring(raw_headers["vary"]))
raw_status, raw_headers = parse_raw(raw_get(port, "/vary-star", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["vary"] == "*", "vary star changed: " .. tostring(raw_headers["vary"]))
print("vary header merge ok")

local zero_server = assert(selenite.http.serve("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = 0,
    on_request = function(req, res)
        res:status(200)
        res:header("content-type", "text/plain")
        res:send("x")
    end,
}))
raw_status, raw_headers = parse_raw(raw_get(zero_server:port(), "/", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == "gzip", "compression_min_bytes=0 should compress small bodies")
zero_server:close()

local negative_server = assert(selenite.http.serve("127.0.0.1", 0, {
    compression = true,
    compression_min_bytes = -5,
    on_request = function(req, res)
        res:status(200)
        res:header("content-type", "text/plain")
        res:send(string.rep("n", 255))
    end,
}))
raw_status, raw_headers = parse_raw(raw_get(negative_server:port(), "/", "Accept-Encoding: gzip\r\n"))
assert(raw_headers["content-encoding"] == nil, "negative compression_min_bytes should fall back to default")
negative_server:close()

client_response, client_error = http_request("GET", base .. "/stream", {
    headers = { ["accept-encoding"] = "gzip" },
})
assert(client_error == nil, "stream gzip error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == "alpha-beta-gamma",
    "stream gzip body: " .. tostring(client_response.body))
assert(client_response.headers["content-encoding"] == "gzip", "stream gzip header")
assert(client_response.headers["content-length"] == nil, "stream gzip should omit content-length")
print("http/1.1 streaming gzip ok")

client_response, client_error = http_request("GET", base .. "/order", {
    headers = { ["accept-encoding"] = "gzip" },
})
assert(client_error == nil, "order stream error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == order_expected,
    "order stream body mismatch: " .. tostring(client_response.body and #client_response.body))
assert(client_response.headers["content-encoding"] == "gzip", "order stream gzip header")
print("http/1.1 streaming ordering ok")

client_response, client_error = http_request("GET", base .. "/stream", {
    headers = { ["accept-encoding"] = "deflate" },
})
assert(client_error == nil, "stream deflate error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == "alpha-beta-gamma",
    "stream deflate body: " .. tostring(client_response.body))
assert(client_response.headers["content-encoding"] == "deflate", "stream deflate header")
assert(client_response.headers["content-length"] == nil, "stream deflate should omit content-length")
print("http/1.1 streaming deflate ok")

if brotli_enabled then
    local stream_status, stream_headers, stream_body = parse_raw(raw_get(port, "/stream", "Accept-Encoding: br\r\n"))
    assert(stream_status == 200 and stream_headers["content-encoding"] == "br",
        "stream brotli header: " .. tostring(stream_headers["content-encoding"]))
    assert(stream_headers["content-length"] == nil, "stream brotli should omit content-length")
    assert(stream_body ~= "alpha-beta-gamma", "stream brotli body should be encoded")
    print("http/1.1 streaming brotli headers ok")
end
if zstd_enabled then
    local stream_status, stream_headers, stream_body = parse_raw(raw_get(port, "/stream", "Accept-Encoding: zstd\r\n"))
    assert(stream_status == 200 and stream_headers["content-encoding"] == "zstd",
        "stream zstd header: " .. tostring(stream_headers["content-encoding"]))
    assert(stream_headers["content-length"] == nil, "stream zstd should omit content-length")
    assert(stream_body ~= "alpha-beta-gamma", "stream zstd body should be encoded")
    print("http/1.1 streaming zstd headers ok")
end

client_response, client_error = http_request("GET", base .. "/stream-binary", {
    headers = { ["accept-encoding"] = "gzip" },
})
assert(client_error == nil, "stream binary error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == "bin-ary", "stream binary body")
assert(client_response.headers["content-encoding"] == nil, "stream non-compressible should skip")
print("streaming content type skip ok")

local expected_big = table.concat(noise_chunks)
client_response, client_error = http_request("GET", base .. "/big-stream", {
    headers = { ["accept-encoding"] = "gzip" },
}, 15.0)
assert(client_error == nil, "big stream error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == expected_big, "big stream body mismatch")
assert(client_response.headers["content-encoding"] == "gzip", "big stream gzip header")
print("http/1.1 streaming compression ok")

local expected_drain = table.concat(drain_chunks)
client_response, client_error = http_request("GET", base .. "/drain", {
    headers = { ["accept-encoding"] = "gzip" },
}, 20.0)
assert(client_error == nil, "drain error: " .. tostring(client_error and client_error.code))
assert(client_response.status == 200 and client_response.body == expected_drain, "drain body mismatch")
assert(client_response.headers["content-encoding"] == "gzip", "drain gzip header")
print("http/1.1 compressed drain ok queue_full=" .. tostring(h1_queue_full))
server:close()

local decode_calls = 0
local decode_server = assert(selenite.http.serve("127.0.0.1", 0, {
    max_body_bytes = 1024,
    on_request = function(req, res)
        decode_calls = decode_calls + 1
        if req.path == "/raw" then
            res:status(200)
            res:send((req.content_encoding or "none") .. "|" .. req.body)
        elseif req.path == "/json" then
            local value, err = req:json()
            if err then
                res:status(200)
                res:send("err:" .. tostring(err.code))
            else
                res:status(200)
                res:send("json:" .. value.name .. ":" .. tostring(value.count) .. ":"
                    .. tostring(req.content_encoding))
            end
        elseif req.path == "/form" then
            local form, err = req:form()
            if err then
                res:status(200)
                res:send("err:" .. tostring(err.code))
            else
                res:status(200)
                res:send("form:" .. form.a .. ":" .. form.b .. ":" .. form.dup .. ":"
                    .. tostring(req.content_encoding))
            end
        else
            res:status(404)
            res:send("not found")
        end
    end,
}))
local decode_base = "http://127.0.0.1:" .. tostring(decode_server:port())

local decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "gzip", ["content-type"] = "text/plain" },
    body = gzip_raw,
})
assert(decoded_error == nil, "request gzip raw error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "gzip|" .. payload_raw,
    "request gzip raw body: " .. tostring(decoded.body))
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "deflate", ["content-type"] = "text/plain" },
    body = deflate_raw,
})
assert(decoded_error == nil, "request deflate raw error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "deflate|" .. payload_raw,
    "request deflate raw body: " .. tostring(decoded.body))
print("request gzip and deflate decoding ok")

decoded, decoded_error = http_request("POST", decode_base .. "/json", {
    headers = { ["content-encoding"] = "gzip", ["content-type"] = "application/json" },
    body = gzip_json,
})
assert(decoded_error == nil, "request gzip json error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "json:lua:3:gzip",
    "request gzip json body: " .. tostring(decoded.body))
decoded, decoded_error = http_request("POST", decode_base .. "/json", {
    headers = { ["content-encoding"] = "deflate", ["content-type"] = "application/json" },
    body = deflate_json,
})
assert(decoded_error == nil, "request deflate json error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "json:lua:3:deflate",
    "request deflate json body: " .. tostring(decoded.body))
decoded, decoded_error = http_request("POST", decode_base .. "/form", {
    headers = { ["content-encoding"] = "gzip", ["content-type"] = "application/x-www-form-urlencoded" },
    body = gzip_form,
})
assert(decoded_error == nil, "request gzip form error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "form:1:hello world:second:gzip",
    "request gzip form body: " .. tostring(decoded.body))
decoded, decoded_error = http_request("POST", decode_base .. "/form", {
    headers = { ["content-encoding"] = "deflate", ["content-type"] = "application/x-www-form-urlencoded" },
    body = deflate_form,
})
assert(decoded_error == nil, "request deflate form error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "form:1:hello world:second:deflate",
    "request deflate form body: " .. tostring(decoded.body))
print("request decode feeds req:json and req:form ok")

decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "GZIP", ["content-type"] = "text/plain" },
    body = gzip_raw,
})
assert(decoded_error == nil, "request uppercase GZIP error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "gzip|" .. payload_raw, "request uppercase GZIP body")
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "identity", ["content-type"] = "text/plain" },
    body = "plain-body",
})
assert(decoded_error == nil, "request identity error: " .. tostring(decoded_error and decoded_error.code))
assert(decoded.status == 200 and decoded.body == "identity|plain-body", "request identity body")
print("request encoding case and identity ok")

local parsed_status, parsed_headers, parsed_body = parse_raw(raw_post(decode_server:port(), "/raw",
    "CONTENT-ENCODING: GZip\r\nContent-Type: text/plain\r\n", gzip_raw))
assert(parsed_status == 200 and parsed_body == "gzip|" .. payload_raw, "raw content-encoding case failed")

local before_reject = decode_calls
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "br" },
    body = "plain",
})
assert(decoded_error == nil and decoded.status == 415, "request br should return 415: " .. tostring(decoded and decoded.status))
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "zstd" },
    body = "plain",
})
assert(decoded_error == nil and decoded.status == 415, "request zstd should return 415: " .. tostring(decoded and decoded.status))
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "gzip, deflate" },
    body = gzip_raw,
})
assert(decoded_error == nil and decoded.status == 415, "multiple encodings should return 415: " .. tostring(decoded and decoded.status))
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "gzip" },
    body = "not-a-gzip-stream",
})
assert(decoded_error == nil and decoded.status == 400, "malformed gzip should return 400: " .. tostring(decoded and decoded.status))
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "deflate" },
    body = "not-a-deflate-stream",
})
assert(decoded_error == nil and decoded.status == 400, "malformed deflate should return 400: " .. tostring(decoded and decoded.status))
decoded, decoded_error = http_request("POST", decode_base .. "/raw", {
    headers = { ["content-encoding"] = "gzip" },
    body = gzip_raw:sub(1, #gzip_raw - 12),
})
assert(decoded_error == nil and decoded.status == 400, "truncated gzip should return 400: " .. tostring(decoded and decoded.status))
assert(decode_calls == before_reject, "rejected requests invoked handler: " .. tostring(decode_calls) .. " vs "
    .. tostring(before_reject))
print("request decode rejection statuses ok")

local small_calls = 0
local small_server = assert(selenite.http.serve("127.0.0.1", 0, {
    max_body_bytes = 128,
    on_request = function(req, res)
        small_calls = small_calls + 1
        res:status(200)
        res:send("ok")
    end,
}))
local small_base = "http://127.0.0.1:" .. tostring(small_server:port())
decoded, decoded_error = http_request("POST", small_base .. "/", {
    headers = { ["content-encoding"] = "gzip" },
    body = gzip_bomb,
})
assert(decoded_error == nil and decoded.status == 413, "gzip bomb should return 413: " .. tostring(decoded and decoded.status))
assert(small_calls == 0, "gzip bomb invoked handler")
decoded, decoded_error = http_request("POST", small_base .. "/", {
    headers = { ["content-encoding"] = "deflate" },
    body = deflate_bomb,
})
assert(decoded_error == nil and decoded.status == 413, "deflate bomb should return 413: " .. tostring(decoded and decoded.status))
assert(small_calls == 0, "deflate bomb invoked handler")
local too_big = gzip_raw .. string.rep("x", 160)
decoded, decoded_error = http_request("POST", small_base .. "/", {
    headers = { ["content-encoding"] = "gzip" },
    body = too_big,
})
assert(decoded_error == nil and decoded.status == 413, "compressed cap should return 413: " .. tostring(decoded and decoded.status))
assert(small_calls == 0, "compressed cap invoked handler")
print("compressed and decompressed caps ok")
small_server:close()
decode_server:close()

local uncapped_server = assert(selenite.http.serve("127.0.0.1", 0, {
    max_body_bytes = 0,
    on_request = function(req, res)
        res:status(200)
        res:send(tostring(#req.body))
    end,
}))
decoded, decoded_error = http_request("POST", "http://127.0.0.1:" .. tostring(uncapped_server:port()) .. "/", {
    headers = { ["content-encoding"] = "gzip" },
    body = gzip_bomb,
})
assert(decoded_error == nil and decoded.status == 200 and decoded.body == "4096",
    "max_body_bytes=0 decoded body: " .. tostring(decoded and decoded.body))
uncapped_server:close()
print("max_body_bytes=0 decode behavior ok")

local h2_probe, h2_probe_error = selenite.http.serve("127.0.0.1", 0, { http2 = true })
local h2_available = h2_probe ~= nil
if h2_probe ~= nil then
    h2_probe:close()
else
    assert(h2_probe_error == "http2_unavailable", "http2 probe error: " .. tostring(h2_probe_error))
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
if cert and cert ~= "" and key and key ~= "" then
    local h2_drain_queue_full = 0
    local h2_queue_full = 0
    local h2_server, h2_error = selenite.http.serve("127.0.0.1", 0, {
        tls = true,
    cert_pem = cert,
    key_pem = key,
        compression = true,
        stream_buffer_bytes = h2_queue_buffer,
        on_request = function(req, res)
            if req.path == "/stream" then
                res:status(200)
                res:header("content-type", "text/plain")
                res:write("one-")
                res:write("two-")
                res:finish("three")
            elseif req.path == "/order" then
                res:status(200)
                res:header("content-type", "text/plain")
                for i = 1, #order_chunks do
                    local ok, write_err = res:write(order_chunks[i])
                    assert(ok, "h2 order write failed: " .. tostring(write_err))
                end
                res:finish()
            elseif req.path == "/drain" then
                res:status(200)
                res:header("content-type", "text/plain")
                for i = 1, #h2_drain_chunks do
                    while true do
                        local ok, write_err = res:write(h2_drain_chunks[i])
                        if ok then
                            break
                        end
                        if write_err == "queue_full" then
                            h2_drain_queue_full = h2_drain_queue_full + 1
                            local drained, drain_err = res:drain()
                            assert(drained, tostring(drain_err))
                        else
                            error("h2 compressed drain write failed: " .. tostring(write_err))
                        end
                    end
                end
                res:finish()
            elseif req.path == "/queue" then
                res:status(200)
                res:header("content-type", "text/plain")
                for _ = 1, 8 do
                    for _, chunk in ipairs({ h2_queue_first, h2_queue_second }) do
                        while true do
                            local ok, write_err = res:write(chunk)
                            if ok then
                                break
                            end
                            if write_err == "queue_full" then
                                h2_queue_full = h2_queue_full + 1
                                local drained, drain_err = res:drain()
                                assert(drained, tostring(drain_err))
                            else
                                error("h2 compressed queue write failed: " .. tostring(write_err))
                            end
                        end
                    end
                end
                res:finish()
            elseif req.path == "/raw" then
                res:status(200)
                res:send((req.content_encoding or "none") .. "|" .. req.body)
            elseif req.path == "/json" then
                local value, err = req:json()
                if err then
                    res:status(200)
                    res:send("err:" .. tostring(err.code))
                else
                    res:status(200)
                    res:send("json:" .. value.name .. ":" .. tostring(value.count) .. ":"
                        .. tostring(req.content_encoding))
                end
            else
                res:status(404)
                res:send("missing")
            end
        end,
    })
    if h2_server == nil then
        assert(h2_error == "tls_unavailable" or h2_error == "http2_unavailable",
            "h2 compression server error: " .. tostring(h2_error))
        print("http2 compression skipped: " .. tostring(h2_error))
    else
        local h2_base = "https://127.0.0.1:" .. tostring(h2_server:port())
        local h2_response, h2_request_error = http_request("GET", h2_base .. "/stream", {
            verify_tls = false,
            http_version = "2",
            headers = { ["accept-encoding"] = "gzip" },
        })
        assert(h2_request_error == nil, "h2 stream error: " .. tostring(h2_request_error and h2_request_error.code))
        assert(h2_response.status == 200 and h2_response.body == "one-two-three",
            "h2 stream body: " .. tostring(h2_response.body))
        assert(h2_response.headers["content-encoding"] == "gzip", "h2 stream gzip header")
        assert(h2_response.headers["content-length"] == nil, "h2 stream should omit content-length")
        print("http2 streaming gzip ok")

        h2_response, h2_request_error = http_request("GET", h2_base .. "/order", {
            verify_tls = false,
            http_version = "2",
            headers = { ["accept-encoding"] = "gzip" },
        })
        assert(h2_request_error == nil, "h2 order stream error: " .. tostring(h2_request_error and h2_request_error.code))
        assert(h2_response.status == 200 and h2_response.body == order_expected,
            "h2 order body mismatch: " .. tostring(h2_response.body and #h2_response.body))
        assert(h2_response.headers["content-encoding"] == "gzip", "h2 order gzip header")
        print("http2 streaming ordering ok")

        local expected_h2_drain = table.concat(h2_drain_chunks)
        h2_response, h2_request_error = http_request("GET", h2_base .. "/drain", {
            verify_tls = false,
            http_version = "2",
            headers = { ["accept-encoding"] = "gzip" },
        }, 20.0)
        assert(h2_request_error == nil, "h2 drain error: " .. tostring(h2_request_error and h2_request_error.code))
        assert(h2_response.status == 200 and h2_response.body == expected_h2_drain, "h2 drain body mismatch")
        assert(h2_response.headers["content-encoding"] == "gzip", "h2 drain gzip header")
        assert(h2_response.http_version == (h2_available and "2" or "1.1"),
            "h2 drain version: " .. tostring(h2_response.http_version))
        print("http2 compressed drain ok queue_full=" .. tostring(h2_drain_queue_full))

        local expected_h2_queue = string.rep(h2_queue_first .. h2_queue_second, 8)
        h2_response, h2_request_error = http_request("GET", h2_base .. "/queue", {
            verify_tls = false,
            http_version = "2",
            headers = { ["accept-encoding"] = "gzip" },
        }, 20.0)
        assert(h2_request_error == nil, "h2 queue error: " .. tostring(h2_request_error and h2_request_error.code))
        assert(h2_response.status == 200 and h2_response.body == expected_h2_queue, "h2 queue body mismatch")
        assert(h2_response.headers["content-encoding"] == "gzip", "h2 queue gzip header")
        if h2_available then
            assert(h2_queue_full > 0, "h2 compressed queue did not hit queue_full")
        end
        print("http2 compressed backpressure retry ok queue_full=" .. tostring(h2_queue_full))

        h2_response, h2_request_error = http_request("POST", h2_base .. "/raw", {
            verify_tls = false,
            http_version = "2",
            headers = { ["content-encoding"] = "gzip", ["content-type"] = "text/plain" },
            body = gzip_raw,
        })
        assert(h2_request_error == nil, "h2 request gzip error: " .. tostring(h2_request_error and h2_request_error.code))
        assert(h2_response.status == 200 and h2_response.body == "gzip|" .. payload_raw,
            "h2 request gzip body: " .. tostring(h2_response.body))
        h2_response, h2_request_error = http_request("POST", h2_base .. "/json", {
            verify_tls = false,
            http_version = "2",
            headers = { ["content-encoding"] = "deflate", ["content-type"] = "application/json" },
            body = deflate_json,
        })
        assert(h2_request_error == nil, "h2 request deflate json error: " .. tostring(h2_request_error and h2_request_error.code))
        assert(h2_response.status == 200 and h2_response.body == "json:lua:3:deflate",
            "h2 request deflate json body: " .. tostring(h2_response.body))
        h2_response, h2_request_error = http_request("POST", h2_base .. "/raw", {
            verify_tls = false,
            http_version = "2",
            headers = { ["content-encoding"] = "br" },
            body = "plain",
        })
        assert(h2_request_error == nil and h2_response.status == 415,
            "h2 unsupported request encoding: " .. tostring(h2_response and h2_response.status))
        print("http2 request decoding ok")
        h2_server:close()
    end
else
    print("http2 compression skipped: no TLS fixture path")
end

pump_until(function() return false end, 0.05)
print("E2E_HTTP_COMPRESSION_OK")
