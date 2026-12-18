local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

assert(selenite.nats ~= nil, "selenite.nats missing")
assert(type(selenite.nats.connect) == "function", "selenite.nats.connect missing")

local bad_client, bad_err = selenite.nats.connect("not-a-url")
assert(bad_client == nil, "bad url should return nil")
assert(bad_err == "invalid_argument", "bad url error: " .. tostring(bad_err))

local probe, probe_err = selenite.raw.tcp_connect("127.0.0.1", 9, { tls = true })
if probe then
    probe:close()
end
if probe_err == "tls_unavailable" then
    local tls_client, tls_err = selenite.nats.connect("tls://127.0.0.1:4222")
    assert(tls_client == nil, "tls should fail without TLS support")
    assert(tls_err == "tls_unavailable", "tls error: " .. tostring(tls_err))
    print("nats tls_unavailable ok")
end

local PORT = 19222
local server_errors = {}
local client_errors = {}
local stats = { info = 0, connects = 0, pings = 0, subs = 0, unsubs = 0, pubs = 0, messages = 0 }
local connections = {}

local function tokenize(subject)
    local parts = {}
    for part in string.gmatch(subject, "([^%.]+)") do
        parts[#parts + 1] = part
    end
    return parts
end

local function subject_matches(filter, subject)
    local filter_parts = tokenize(filter)
    local subject_parts = tokenize(subject)
    local index = 1
    while index <= #filter_parts do
        if filter_parts[index] == ">" then
            return true
        end
        if index > #subject_parts then
            return false
        end
        if filter_parts[index] ~= "*" and filter_parts[index] ~= subject_parts[index] then
            return false
        end
        index = index + 1
    end
    return index > #subject_parts
end

local function build_msg(subject, sid, reply, payload)
    local head = "MSG " .. subject .. " " .. sid
    if reply and reply ~= "" then
        head = head .. " " .. reply
    end
    head = head .. " " .. tostring(#payload) .. "\r\n"
    local buf = selenite.buffer.new()
    buf:write_string(head)
    buf:write_string(payload)
    buf:write_string("\r\n")
    return buf:tostring()
end

local function route_publish(subject, reply, payload)
    stats.pubs = stats.pubs + 1
    for conn, state in pairs(connections) do
        for sid, sub in pairs(state.subs) do
            if subject_matches(sub.subject, subject) then
                conn:send(build_msg(subject, sid, reply, payload))
                stats.messages = stats.messages + 1
            end
        end
    end
end

local function handle_line(conn, state, line)
    local tokens = {}
    for token in string.gmatch(line, "(%S+)") do
        tokens[#tokens + 1] = token
    end
    local verb = tokens[1]
    if verb == "CONNECT" then
        stats.connects = stats.connects + 1
        conn:send("+OK\r\n")
    elseif verb == "PING" then
        stats.pings = stats.pings + 1
        conn:send("PONG\r\n")
    elseif verb == "SUB" then
        local subject = tokens[2]
        local queue = nil
        local sid
        if #tokens == 4 then
            queue = tokens[3]
            sid = tokens[4]
        else
            sid = tokens[3]
        end
        state.subs[sid] = { subject = subject, queue = queue }
        stats.subs = stats.subs + 1
    elseif verb == "UNSUB" then
        state.subs[tokens[2]] = nil
        stats.unsubs = stats.unsubs + 1
    elseif verb == "PUB" then
        local subject = tokens[2]
        local reply = nil
        local size
        if #tokens == 4 then
            reply = tokens[3]
            size = tonumber(tokens[4])
        elseif #tokens == 3 then
            size = tonumber(tokens[3])
        else
            return
        end
        state.mode = "payload"
        state.pending = { subject = subject, reply = reply, size = size }
    end
end

local function on_data(conn, chunk)
    local state = connections[conn]
    if not state then
        return
    end
    state.buffer = state.buffer .. chunk
    while true do
        if state.mode == "line" then
            local crlf = string.find(state.buffer, "\r\n", 1, true)
            if not crlf then
                return
            end
            local line = string.sub(state.buffer, 1, crlf - 1)
            state.buffer = string.sub(state.buffer, crlf + 2)
            handle_line(conn, state, line)
        elseif state.mode == "payload" then
            local pending = state.pending
            if #state.buffer < pending.size + 2 then
                return
            end
            local payload = string.sub(state.buffer, 1, pending.size)
            state.buffer = string.sub(state.buffer, pending.size + 3)
            state.mode = "line"
            state.pending = nil
            route_publish(pending.subject, pending.reply, payload)
        end
    end
end

local listener = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(_, socket)
        connections[socket] = { buffer = "", mode = "line", pending = nil, subs = {} }
        socket:on_data(on_data)
        socket:on_close(function(conn)
            connections[conn] = nil
        end)
        socket:on_error(function(_, err)
            server_errors[#server_errors + 1] = err
        end)
        socket:send('INFO {"max_payload":1048576}\r\n')
        stats.info = stats.info + 1
    end,
    on_error = function(_, err)
        server_errors[#server_errors + 1] = err
    end,
})
assert(listener ~= nil, "nats mock tcp_listen failed")
selenite.util.sleep(0.05)

local connected = false
local disconnected = false
local client = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), {
    name = "selenite_e2e",
    on_connect = function()
        connected = true
    end,
    on_disconnect = function()
        disconnected = true
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = err
    end,
})
assert(client ~= nil, "selenite.nats.connect returned nil")
assert(client:id() > 0, "client id missing")
assert(pump_until(function()
    return connected or #client_errors > 0
end, 5.0), "nats connect timed out")
assert(#client_errors == 0, "nats connect error: " .. tostring(client_errors[1] and client_errors[1].code))
assert(client:is_connected(), "client is not connected")
assert(stats.connects >= 1, "server did not receive CONNECT")
assert(stats.pings >= 1, "server did not receive connect PING")
print("nats connect ok")

local received = {}
local subscription = client:subscribe("test.echo", {
    on_message = function(sub, msg)
        received[#received + 1] = {
            subscription = sub,
            subject = msg.subject,
            payload = msg.data,
            reply = msg.reply,
            headers = msg.headers,
        }
    end,
})
assert(subscription ~= nil, "subscribe returned nil")
assert(subscription:id() > 0, "subscription id missing")
assert(pump_until(function()
    return stats.subs >= 1
end, 5.0), "server did not record subscription")
print("nats subscribe ok")

assert(client:publish("test.echo", "hello") == true, "publish failed")
assert(pump_until(function()
    return #received >= 1
end, 5.0), "publish delivery timed out")
assert(received[1].subject == "test.echo", "publish subject: " .. tostring(received[1].subject))
assert(received[1].payload == "hello", "publish payload: " .. tostring(received[1].payload))
assert(received[1].reply == nil, "publish reply should be nil")
print("nats publish ok")

local wildcard = {}
local wildcard_sub = client:subscribe("test.*", {
    on_message = function(_, msg)
        wildcard[#wildcard + 1] = { subject = msg.subject, payload = msg.data }
    end,
})
assert(wildcard_sub ~= nil, "wildcard subscribe failed")
assert(pump_until(function()
    return stats.subs >= 2
end, 5.0), "server did not record wildcard subscription")
assert(client:publish("test.one", "wild") == true, "wildcard publish failed")
assert(pump_until(function()
    return #wildcard >= 1
end, 5.0), "wildcard delivery timed out")
assert(wildcard[1].payload == "wild", "wildcard payload: " .. tostring(wildcard[1].payload))
print("nats wildcard ok")

local service = client:subscribe("svc.echo", {
    on_message = function(_, msg)
        if msg.reply then
            client:publish(msg.reply, "re:" .. msg.data)
        end
    end,
})
assert(service ~= nil, "service subscribe failed")
assert(pump_until(function()
    return stats.subs >= 3
end, 5.0), "server did not record service subscription")

local response, request_err = selenite.util.await(function()
    local request = client:request("svc.echo", "ping", { timeout_ms = 2000 })
    assert(request ~= nil, "request returned nil")
    assert(request:id() > 0, "request id missing")
    return request:await()
end, 5.0)
assert(response ~= nil, "request response nil: " .. tostring(request_err and request_err.code))
assert(response.data == "re:ping", "request data: " .. tostring(response.data))
assert(type(response.subject) == "string" and string.sub(response.subject, 1, 7) == "_INBOX.", "request subject: " .. tostring(response.subject))
print("nats request/reply ok")

local flush_ok, flush_err = selenite.util.await(function()
    local flush = client:flush()
    assert(flush ~= nil, "flush returned nil")
    return flush:await()
end, 5.0)
assert(flush_ok == true, "flush failed: " .. tostring(flush_err and flush_err.code))
print("nats flush ok")

local cleared_request_hits = 0
local cleared_request = client:request("svc.echo", "clear", { timeout_ms = 2000 })
assert(cleared_request ~= nil, "cleared nats request returned nil")
assert(cleared_request:on_response(function()
    cleared_request_hits = cleared_request_hits + 1
end) == cleared_request, "nats request on_response set did not return request")
assert(cleared_request:on_response(nil) == cleared_request, "nats request on_response clear did not return request")
assert(cleared_request:on_error(false) == cleared_request, "nats request on_error clear did not return request")
local cleared_response, cleared_request_err = selenite.util.await(function()
    return cleared_request:await()
end, 5.0)
assert(cleared_request_err == nil and cleared_response ~= nil, "nats cleared request await failed")
assert(cleared_response.data == "re:clear", "nats cleared request data: " .. tostring(cleared_response and cleared_response.data))
assert(cleared_request_hits == 0, "cleared nats request callback fired")

local cleared_flush_hits = 0
local cleared_flush = client:flush()
assert(cleared_flush ~= nil, "cleared nats flush returned nil")
assert(cleared_flush:on_response(function()
    cleared_flush_hits = cleared_flush_hits + 1
end) == cleared_flush, "nats flush on_response set did not return flush")
assert(cleared_flush:on_response(nil) == cleared_flush, "nats flush on_response clear did not return flush")
assert(cleared_flush:on_error(false) == cleared_flush, "nats flush on_error clear did not return flush")
local cleared_flush_ok, cleared_flush_err = selenite.util.await(function()
    return cleared_flush:await()
end, 5.0)
assert(cleared_flush_ok == true and cleared_flush_err == nil, "nats cleared flush await failed")
assert(cleared_flush_hits == 0, "cleared nats flush callback fired")
print("nats callback clearing ok")

assert(client:publish("test.echo", "flushed", { flush = true }) == true, "publish with flush failed")
assert(pump_until(function()
    return #received >= 2
end, 5.0), "publish with flush delivery timed out")
assert(received[2].payload == "flushed", "publish with flush payload: " .. tostring(received[2].payload))
print("nats publish flush ok")

local before_unsub = #received
assert(subscription:unsubscribe() == true, "unsubscribe failed")
assert(pump_until(function()
    return stats.unsubs >= 1
end, 5.0), "server did not see UNSUB")
assert(client:publish("test.echo", "after-unsubscribe") == true, "post-unsubscribe publish failed")
pump_until(function()
    return false
end, 0.3)
assert(#received == before_unsub, "message delivered after unsubscribe")
print("nats unsubscribe ok")

assert(#server_errors == 0, "server transport errors: " .. tostring(server_errors[1] and server_errors[1].code))
assert(#client_errors == 0, "client errors: " .. tostring(client_errors[1] and client_errors[1].code))

assert(client:close() == true, "client close failed")
listener:close()
pump_until(function()
    return false
end, 0.1)
assert(disconnected == false, "user close should not fire on_disconnect")

print("E2E_NATS_OK")
