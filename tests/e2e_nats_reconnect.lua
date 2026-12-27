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

local PORT = 19444
local stats = { info = 0, connects = 0, pings = 0, subs = 0, unsubs = 0, pubs = 0, hpub = 0 }
local connections = {}
local server_errors = {}
local client_errors = {}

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

local function build_headers(headers)
    local out = "NATS/1.0\r\n"
    for key, value in pairs(headers) do
        out = out .. key .. ": " .. tostring(value) .. "\r\n"
    end
    return out .. "\r\n"
end

local function build_msg(subject, sid, reply, payload)
    local head = "MSG " .. subject .. " " .. sid
    if reply and reply ~= "" then
        head = head .. " " .. reply
    end
    return head .. " " .. tostring(#payload) .. "\r\n" .. payload .. "\r\n"
end

local function build_hmsg(subject, sid, reply, header_raw, payload)
    local head = "HMSG " .. subject .. " " .. sid
    if reply and reply ~= "" then
        head = head .. " " .. reply
    end
    head = head .. " " .. tostring(#header_raw) .. " " .. tostring(#header_raw + #payload) .. "\r\n"
    return head .. header_raw .. payload .. "\r\n"
end

local function parse_headers(raw)
    local headers = {}
    local first = true
    for line in string.gmatch(raw, "([^\r\n]+)") do
        if first then
            first = false
        else
            local key, value = string.match(line, "^([^:]+):%s*(.*)$")
            if key then
                headers[key] = value
            end
        end
    end
    return headers
end

local function find_sub(subject)
    for _, state in pairs(connections) do
        for sid, sub in pairs(state.subs) do
            if sub.subject == subject then
                return sid, sub.queue
            end
        end
    end
    return nil
end

local function route_publish(subject, reply, payload, headers)
    stats.pubs = stats.pubs + 1
    local raw = nil
    if type(headers) == "table" and next(headers) ~= nil then
        raw = build_headers(headers)
    end
    for conn, state in pairs(connections) do
        for sid, sub in pairs(state.subs) do
            if subject_matches(sub.subject, subject) then
                if raw then
                    conn:send(build_hmsg(subject, sid, reply, raw, payload))
                else
                    conn:send(build_msg(subject, sid, reply, payload))
                end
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
        state.pending = { subject = subject, reply = reply, size = size, header_size = 0 }
    elseif verb == "HPUB" then
        local subject = tokens[2]
        local reply = nil
        local header_size
        local total
        if #tokens == 5 then
            reply = tokens[3]
            header_size = tonumber(tokens[4])
            total = tonumber(tokens[5])
        elseif #tokens == 4 then
            header_size = tonumber(tokens[3])
            total = tonumber(tokens[4])
        else
            return
        end
        stats.hpub = stats.hpub + 1
        state.mode = "payload"
        state.pending = { subject = subject, reply = reply, size = total, header_size = header_size }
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
            local raw = string.sub(state.buffer, 1, pending.size)
            state.buffer = string.sub(state.buffer, pending.size + 3)
            state.mode = "line"
            state.pending = nil
            local payload = raw
            local headers = nil
            if pending.header_size and pending.header_size > 0 then
                local header_raw = string.sub(raw, 1, pending.header_size)
                payload = string.sub(raw, pending.header_size + 1)
                headers = parse_headers(header_raw)
            end
            if pending.subject == "depth.disconnect" then
                conn:close()
                return
            end
            route_publish(pending.subject, pending.reply, payload, headers)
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
        socket:send('INFO {"max_payload":1048576,"headers":true}\r\n')
        stats.info = stats.info + 1
    end,
    on_error = function(_, err)
        server_errors[#server_errors + 1] = err
    end,
})
assert(listener ~= nil, "nats reconnect mock tcp_listen failed")
selenite.util.sleep(0.05)

local connected = 0
local disconnected = 0
local reconnected = 0
local disconnect_error = nil
local client = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), {
    name = "selenite_e2e_reconnect",
    reconnect = true,
    reconnect_delay_ms = 50,
    reconnect_jitter_ms = 0,
    max_reconnect_attempts = 5,
    on_connect = function()
        connected = connected + 1
    end,
    on_disconnect = function(_, err)
        disconnected = disconnected + 1
        disconnect_error = err
    end,
    on_reconnect = function()
        reconnected = reconnected + 1
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = err
    end,
})
assert(client ~= nil, "selenite.nats.connect returned nil")
assert(pump_until(function()
    return connected >= 1
end, 5.0), "nats connect timed out")
assert(client:is_connected(), "client is not connected")
assert(client:status() == "connected", "client status: " .. tostring(client:status()))

local header_events = {}
local header_sub = client:subscribe("depth.headers", {
    queue = "workers",
    on_message = function(_, msg)
        header_events[#header_events + 1] = {
            subject = msg.subject,
            payload = msg.data,
            reply = msg.reply,
            headers = msg.headers,
            status = msg.status,
        }
    end,
})
assert(header_sub ~= nil, "header subscribe failed")
assert(pump_until(function()
    return stats.subs >= 1
end, 5.0), "server did not record header subscription")
local header_sid, header_queue = find_sub("depth.headers")
assert(header_sid ~= nil and header_queue == "workers", "header subscription queue")

assert(client:publish("depth.headers", "h1", { headers = { ["X-Trace"] = "abc", ["content-type"] = "text/plain" } }) == true, "header publish failed")
assert(pump_until(function()
    return #header_events >= 1
end, 5.0), "header delivery timed out")
assert(header_events[1].payload == "h1", "header payload")
assert(type(header_events[1].headers) == "table" and header_events[1].headers["X-Trace"] == "abc", "header value")
assert(header_events[1].status == 0, "header status")

local bad_name, bad_name_err = client:publish("depth.headers", "x", { headers = { ["bad name"] = "v" } })
assert(bad_name == nil and bad_name_err == "invalid_argument", "invalid header name accepted")
local bad_value, bad_value_err = client:publish("depth.headers", "x", { headers = { ["X-Bad"] = "a\rb" } })
assert(bad_value == nil and bad_value_err == "invalid_argument", "crlf header value accepted")

local legacy_events = {}
local legacy_sub = client:subscribe("depth.legacy", {
    on_message = function(_, msg)
        legacy_events[#legacy_events + 1] = { subject = msg.subject, payload = msg.data }
    end,
})
assert(legacy_sub ~= nil, "legacy subscribe failed")
assert(pump_until(function()
    return stats.subs >= 2
end, 5.0), "server did not record legacy subscription")
assert(client:publish("depth.legacy", "four") == true, "legacy publish failed")
assert(pump_until(function()
    return #legacy_events >= 1
end, 5.0), "legacy delivery timed out")
assert(legacy_events[1].payload == "four", "legacy payload")

local service = client:subscribe("depth.request", {
    on_message = function(_, msg)
        if msg.reply then
            client:publish(msg.reply, "re:" .. msg.data, { headers = { ["X-Reply"] = "yes" } })
        end
    end,
})
assert(service ~= nil, "service subscribe failed")
assert(pump_until(function()
    return stats.subs >= 3
end, 5.0), "server did not record service subscription")

local response, response_err = selenite.util.await(function()
    local request = client:request("depth.request", "ping", { timeout_ms = 2000 })
    assert(request ~= nil, "request returned nil")
    return request:await()
end, 5.0)
assert(response ~= nil, "request response nil: " .. tostring(response_err and response_err.code))
assert(response.data == "re:ping", "request data")
assert(type(response.headers) == "table" and response.headers["X-Reply"] == "yes", "request response headers")

local pending = client:request("depth.none", "lost", { timeout_ms = 5000 })
assert(pending ~= nil, "pending request nil")
assert(client:publish("depth.disconnect", "bye") == true, "disconnect publish failed")
assert(pump_until(function()
    return disconnected >= 1
end, 5.0), "on_disconnect did not fire")
assert(type(disconnect_error) == "table" and disconnect_error.code == "connection_closed", "disconnect error shape")
assert(pump_until(function()
    return reconnected >= 1
end, 5.0), "on_reconnect did not fire")
assert(client:is_connected(), "client did not reconnect")
assert(client:status() == "connected", "status after reconnect")
assert(pump_until(function()
    return stats.subs >= 6
end, 5.0), "subscriptions were not restored")
local restored_sid, restored_queue = find_sub("depth.headers")
assert(restored_sid == header_sid, "subscription sid was not preserved")
assert(restored_queue == "workers", "subscription queue was not preserved")

local await_value, await_err = selenite.util.await(function()
    return pending:await()
end, 5.0)
assert(await_value == nil, "pending request should fail")
assert(type(await_err) == "table" and await_err.code == "connection_closed", "pending request error")

local before_reconnect_publish = #header_events
assert(client:publish("depth.headers", "after", { headers = { ["X-Trace"] = "again" } }) == true, "post reconnect publish failed")
assert(pump_until(function()
    return #header_events > before_reconnect_publish
end, 5.0), "post reconnect delivery timed out")
local last = header_events[#header_events]
assert(last.payload == "after", "post reconnect payload")
assert(last.headers["X-Trace"] == "again", "post reconnect headers")

assert(#server_errors == 0, "server transport errors: " .. tostring(server_errors[1] and server_errors[1].code))
for _, err in ipairs(client_errors) do
    assert(type(err) == "table" and err.code == "connection_closed", "unexpected client error: " .. tostring(err.code))
end

local final_disconnects = disconnected
assert(client:close() == true, "client close failed")
assert(client:status() == "closed", "status after close: " .. tostring(client:status()))
pump_until(function()
    return false
end, 0.2)
assert(disconnected == final_disconnects, "explicit close should not fire on_disconnect")

local plain_disconnected = 0
local plain_reconnected = 0
local plain = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), {
    name = "selenite_e2e_no_reconnect",
    reconnect = false,
    on_disconnect = function()
        plain_disconnected = plain_disconnected + 1
    end,
    on_reconnect = function()
        plain_reconnected = plain_reconnected + 1
    end,
})
assert(plain ~= nil, "second client connect returned nil")
assert(pump_until(function()
    return plain:status() == "connected"
end, 5.0), "second client did not connect")
assert(plain:publish("depth.disconnect", "x") == true, "second disconnect publish failed")
assert(pump_until(function()
    return plain_disconnected >= 1
end, 5.0), "second on_disconnect did not fire")
assert(pump_until(function()
    return plain:status() == "disconnected"
end, 5.0), "second client status did not disconnect")
pump_until(function()
    return false
end, 0.2)
assert(plain_reconnected == 0, "reconnect=false still reconnected")
assert(plain:close() == true, "second client close failed")

local manual_messages = {}
local manual_connect_calls = 0
local manual = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), {
    name = "selenite_e2e_manual",
    reconnect = false,
})
assert(manual ~= nil, "manual nats connect returned nil")
assert(pump_until(function()
    return manual:status() == "connected"
end, 5.0), "manual nats client did not connect")
assert(manual:on_connect(function()
    manual_connect_calls = manual_connect_calls + 1
end) == manual, "manual on_connect returns client")
local manual_subs = stats.subs
local manual_sub = manual:subscribe("depth.manual", {
    on_message = function(_, msg)
        manual_messages[#manual_messages + 1] = msg.data
    end,
})
assert(manual_sub ~= nil, "manual nats subscribe failed")
assert(pump_until(function()
    return stats.subs > manual_subs
end, 5.0), "manual nats subscribe not recorded")
assert(manual:disconnect() == true, "manual nats disconnect failed")
assert(manual:disconnect() == false, "second manual nats disconnect should be false")
assert(manual:status() == "disconnected", "manual nats disconnect status")
local manual_publish, manual_publish_err = manual:publish("depth.manual", "offline")
assert(manual_publish == nil and manual_publish_err == "not_connected", "manual nats publish while disconnected")
local manual_subs_after = stats.subs
assert(manual:connect() == true, "manual nats connect failed")
assert(manual:connect() == false, "second manual nats connect should be false")
assert(pump_until(function()
    return manual:status() == "connected" and stats.subs > manual_subs_after
end, 5.0), "manual nats client did not reconnect")
assert(manual_connect_calls == 1, "manual nats connect callback")
assert(manual:publish("depth.manual", "after") == true, "manual nats publish failed")
assert(pump_until(function()
    return #manual_messages >= 1
end, 5.0), "manual nats delivery timed out")
assert(manual_messages[1] == "after", "manual nats payload")
assert(manual:close() == true, "manual nats close failed")
local manual_closed_connect, manual_closed_connect_err = manual:connect()
assert(manual_closed_connect == nil and manual_closed_connect_err == "closed", "manual nats connect after close")

listener:close()

print("E2E_NATS_RECONNECT_OK")
