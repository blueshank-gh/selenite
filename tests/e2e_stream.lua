local port = COMM_STREAM_PORT
assert(type(port) == "number", "COMM_STREAM_PORT is not set")
local url = "http://127.0.0.1:" .. tostring(port) .. "/stream"

local chunks = {}
local final = nil
local updates = 0

local handle = selenite.http.stream(url, function(update)
    updates = updates + 1
    if update.done then
        final = update
    else
        assert(update.status == 100, "interim status: " .. tostring(update.status))
        assert(update.url == url, "interim url: " .. tostring(update.url))
        chunks[#chunks + 1] = update.body
    end
end)
assert(handle ~= nil, "selenite.http.stream returned nil")

local deadline = selenite.util.now() + 5.0
while final == nil and selenite.util.now() < deadline do
    selenite.runtime()
    selenite.util.sleep(0.005)
end
assert(final ~= nil, "stream did not finish")

local body = table.concat(chunks)
assert(body == "alpha-beta-gamma", "stream body: " .. tostring(body))
assert(final.status == 200, "final status: " .. tostring(final.status) .. " reason: " .. tostring(final.reason))
assert(final.done == true, "final done flag")
assert(final.body == "", "final body should be empty: " .. tostring(final.body))
assert(final.url == url, "final url: " .. tostring(final.url))
assert(final.headers ~= nil, "final headers missing")
assert(final.headers["x-stream"] == "yes", "final header: " .. tostring(final.headers["x-stream"]))
assert(final.http_version == "1.1", "final version: " .. tostring(final.http_version))
assert(updates >= 2, "expected at least one interim update and one final update")
handle:close()
print("stream ok: " .. body .. " status " .. tostring(final.status))

local cancel_chunks = 0
local cancel_final = nil
local cancel_handle = selenite.http.stream(url, function(update)
    if update.done then
        cancel_final = update
        return
    end
    cancel_chunks = cancel_chunks + 1
    return false
end)
assert(cancel_handle ~= nil, "selenite.http.stream returned nil")

local cancel_deadline = selenite.util.now() + 1.0
while selenite.util.now() < cancel_deadline do
    selenite.runtime()
    selenite.util.sleep(0.005)
end
assert(cancel_chunks == 1, "cancel chunks: " .. tostring(cancel_chunks))
assert(cancel_final == nil, "cancelled stream should not deliver a final update")
assert(cancel_handle:close() == false, "cancelled stream should already be released")
print("stream cancellation ok: chunks " .. tostring(cancel_chunks))

print("E2E_STREAM_OK")
