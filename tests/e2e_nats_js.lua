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
assert(type(selenite.nats.jetstream) == "function", "selenite.nats.jetstream missing")
assert(type(selenite.nats.kv) == "function", "selenite.nats.kv missing")

local PORT = 19333
local stats = { info = 0, connects = 0, pings = 0, subs = 0, unsubs = 0, pubs = 0, acks = 0, api = 0 }
local connections = {}
local streams = {}
local ack_log = {}
local ephemeral_count = 0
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

local function build_headers(headers)
    local out = "NATS/1.0\r\n"
    for key, value in pairs(headers) do
        out = out .. key .. ": " .. tostring(value) .. "\r\n"
    end
    return out .. "\r\n"
end

local function status_headers(status, text)
    return "NATS/1.0 " .. tostring(status) .. " " .. text .. "\r\n\r\n"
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

local function deliver(subject, reply, payload, headers)
    payload = payload or ""
    local raw = nil
    if type(headers) == "string" then
        raw = headers
    elseif type(headers) == "table" and next(headers) ~= nil then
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

local function deliver_direct(inbox, subject, reply, payload, headers)
    payload = payload or ""
    local raw = nil
    if type(headers) == "string" then
        raw = headers
    elseif type(headers) == "table" and next(headers) ~= nil then
        raw = build_headers(headers)
    end
    for conn, state in pairs(connections) do
        for sid, sub in pairs(state.subs) do
            if sub.subject == inbox then
                if raw then
                    conn:send(build_hmsg(subject, sid, reply, raw, payload))
                else
                    conn:send(build_msg(subject, sid, reply, payload))
                end
            end
        end
    end
end

local function respond(reply, value)
    deliver(reply, nil, selenite.codecs.json.encode(value), nil)
end

local function api_error(reply, type_name, code, err_code, description)
    respond(reply, { type = type_name, error = { code = code, err_code = err_code, description = description } })
end

local function stream_state(stream)
    local consumers = 0
    for _ in pairs(stream.consumers) do
        consumers = consumers + 1
    end
    return {
        messages = #stream.messages,
        first_seq = stream.seq > 0 and 1 or 0,
        last_seq = stream.seq,
        consumer_count = consumers,
    }
end

local function find_stream_by_subject(subject)
    for _, stream in pairs(streams) do
        for _, filter in ipairs(stream.config.subjects or {}) do
            if subject_matches(filter, subject) then
                return stream
            end
        end
    end
    return nil
end

local function store_message(stream, subject, payload, headers)
    stream.seq = stream.seq + 1
    local message = {
        subject = subject,
        payload = payload or "",
        headers = headers or {},
        seq = stream.seq,
    }
    stream.messages[#stream.messages + 1] = message
    return message
end

local function consumer_pending(stream, consumer)
    if consumer.pending then
        return consumer.pending
    end
    local filter = consumer.config.filter_subject
    local indices = {}
    for index, message in ipairs(stream.messages) do
        if not filter or subject_matches(filter, message.subject) then
            indices[#indices + 1] = index
        end
    end
    if consumer.config.deliver_policy == "last_per_subject" then
        local latest = {}
        for _, index in ipairs(indices) do
            latest[stream.messages[index].subject] = index
        end
        indices = {}
        for _, index in pairs(latest) do
            indices[#indices + 1] = index
        end
        table.sort(indices)
    end
    consumer.pending = indices
    consumer.offset = 1
    return indices
end

local function decode_request(payload)
    if payload == nil or payload == "" then
        return {}
    end
    local ok, value = pcall(selenite.codecs.json.decode, payload)
    if ok and type(value) == "table" then
        return value
    end
    return {}
end

local function handle_api(subject, reply, payload)
    stats.api = stats.api + 1
    local api = string.sub(subject, 9)
    local request = decode_request(payload)

    local name = string.match(api, "^STREAM%.CREATE%.(.+)$")
    if name then
        if streams[name] then
            api_error(reply, "io.nats.jetstream.api.v1.stream_create_response", 400, 10058, "stream name already in use")
            return
        end
        local config = request
        config.name = name
        if type(config.subjects) ~= "table" or #config.subjects == 0 then
            config.subjects = { name .. ".>" }
        end
        local stream = { config = config, messages = {}, seq = 0, consumers = {} }
        streams[name] = stream
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_create_response",
            config = config,
            created = "2026-01-01T00:00:00Z",
            state = stream_state(stream),
        })
        return
    end

    name = string.match(api, "^STREAM%.INFO%.(.+)$")
    if name then
        local stream = streams[name]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.stream_info_response", 404, 10059, "stream not found")
            return
        end
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_info_response",
            config = stream.config,
            created = "2026-01-01T00:00:00Z",
            state = stream_state(stream),
        })
        return
    end

    name = string.match(api, "^STREAM%.DELETE%.(.+)$")
    if name then
        if not streams[name] then
            api_error(reply, "io.nats.jetstream.api.v1.stream_delete_response", 404, 10059, "stream not found")
            return
        end
        streams[name] = nil
        respond(reply, { type = "io.nats.jetstream.api.v1.stream_delete_response", success = true })
        return
    end

    if api == "STREAM.LIST" then
        local list = {}
        for _, stream in pairs(streams) do
            list[#list + 1] = {
                config = stream.config,
                created = "2026-01-01T00:00:00Z",
                state = stream_state(stream),
            }
        end
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_list_response",
            streams = list,
            total = #list,
            offset = 0,
            limit = 1024,
        })
        return
    end

    name = string.match(api, "^STREAM%.UPDATE%.(.+)$")
    if name then
        local stream = streams[name]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.stream_update_response", 404, 10059, "stream not found")
            return
        end
        local config = request
        config.name = name
        if type(config.subjects) ~= "table" or #config.subjects == 0 then
            config.subjects = stream.config.subjects
        end
        stream.config = config
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_update_response",
            config = config,
            state = stream_state(stream),
        })
        return
    end

    name = string.match(api, "^STREAM%.PURGE%.(.+)$")
    if name then
        local stream = streams[name]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.stream_purge_response", 404, 10059, "stream not found")
            return
        end
        local filter = request.subject
        local kept = {}
        local purged = 0
        for _, message in ipairs(stream.messages) do
            if not filter or subject_matches(filter, message.subject) then
                purged = purged + 1
            else
                kept[#kept + 1] = message
            end
        end
        stream.messages = kept
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_purge_response",
            success = true,
            purged = purged,
        })
        return
    end

    if api == "STREAM.NAMES" then
        local list = {}
        for stream_name in pairs(streams) do
            list[#list + 1] = stream_name
        end
        table.sort(list)
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_names_response",
            streams = list,
            total = #list,
            offset = 0,
            limit = 1024,
        })
        return
    end

    name = string.match(api, "^CONSUMER%.LIST%.(.+)$")
    if name then
        local stream = streams[name]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.consumer_list_response", 404, 10059, "stream not found")
            return
        end
        local list = {}
        for consumer_name, consumer in pairs(stream.consumers) do
            list[#list + 1] = {
                name = consumer_name,
                stream_name = name,
                config = consumer.config,
                created = "2026-01-01T00:00:00Z",
            }
        end
        respond(reply, {
            type = "io.nats.jetstream.api.v1.consumer_list_response",
            consumers = list,
            total = #list,
            offset = 0,
            limit = 1024,
        })
        return
    end

    name = string.match(api, "^STREAM%.MSG%.GET%.(.+)$")
    if name then
        local stream = streams[name]
        local message = nil
        if stream then
            if type(request.seq) == "number" then
                for _, candidate in ipairs(stream.messages) do
                    if candidate.seq == request.seq then
                        message = candidate
                        break
                    end
                end
            elseif request.last_by_subj then
                for _, candidate in ipairs(stream.messages) do
                    if candidate.subject == request.last_by_subj then
                        message = candidate
                    end
                end
            end
        end
        if not message then
            api_error(reply, "io.nats.jetstream.api.v1.stream_msg_get_response", 404, 10037, "message not found")
            return
        end
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_msg_get_response",
            message = {
                subject = message.subject,
                seq = message.seq,
                data = selenite.codecs.base64.encode(message.payload),
                time = "2026-01-01T00:00:00Z",
            },
        })
        return
    end

    name = string.match(api, "^STREAM%.MSG%.DELETE%.(.+)$")
    if name then
        local stream = streams[name]
        local removed = false
        if stream and type(request.seq) == "number" then
            local kept = {}
            for _, message in ipairs(stream.messages) do
                if message.seq == request.seq then
                    removed = true
                else
                    kept[#kept + 1] = message
                end
            end
            stream.messages = kept
        end
        respond(reply, {
            type = "io.nats.jetstream.api.v1.stream_msg_delete_response",
            success = removed,
        })
        return
    end

    local consumer_stream = string.match(api, "^CONSUMER%.NAMES%.(.+)$")
    if consumer_stream then
        local stream = streams[consumer_stream]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.consumer_names_response", 404, 10059, "stream not found")
            return
        end
        local list = {}
        for consumer_name in pairs(stream.consumers) do
            list[#list + 1] = consumer_name
        end
        table.sort(list)
        respond(reply, {
            type = "io.nats.jetstream.api.v1.consumer_names_response",
            consumers = list,
            total = #list,
            offset = 0,
            limit = 1024,
        })
        return
    end

    local rest = string.match(api, "^CONSUMER%.CREATE%.(.+)$")
    if rest then
        local stream_name, consumer_name = string.match(rest, "^([^%.]+)%.(.+)$")
        if not stream_name then
            stream_name = rest
        end
        local stream = streams[stream_name]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.consumer_create_response", 404, 10059, "stream not found")
            return
        end
        local config = request
        if not consumer_name then
            consumer_name = config.name or config.durable_name
        end
        if not consumer_name or consumer_name == "" then
            ephemeral_count = ephemeral_count + 1
            consumer_name = "ephemeral_" .. tostring(ephemeral_count)
        end
        config.name = consumer_name
        stream.consumers[consumer_name] = { name = consumer_name, config = config }
        respond(reply, {
            type = "io.nats.jetstream.api.v1.consumer_create_response",
            name = consumer_name,
            stream_name = stream_name,
            config = config,
            created = "2026-01-01T00:00:00Z",
        })
        return
    end

    rest = string.match(api, "^CONSUMER%.INFO%.([^%.]+)%.(.+)$")
    if rest then
        local stream_name, consumer_name = string.match(api, "^CONSUMER%.INFO%.([^%.]+)%.(.+)$")
        local stream = streams[stream_name]
        local consumer = stream and stream.consumers[consumer_name]
        if not consumer then
            api_error(reply, "io.nats.jetstream.api.v1.consumer_info_response", 404, 10014, "consumer not found")
            return
        end
        respond(reply, {
            type = "io.nats.jetstream.api.v1.consumer_info_response",
            name = consumer.name,
            stream_name = stream_name,
            config = consumer.config,
            created = "2026-01-01T00:00:00Z",
        })
        return
    end

    local stream_name, consumer_name = string.match(api, "^CONSUMER%.DELETE%.([^%.]+)%.(.+)$")
    if stream_name then
        local stream = streams[stream_name]
        if not stream or not stream.consumers[consumer_name] then
            api_error(reply, "io.nats.jetstream.api.v1.consumer_delete_response", 404, 10014, "consumer not found")
            return
        end
        stream.consumers[consumer_name] = nil
        respond(reply, { type = "io.nats.jetstream.api.v1.consumer_delete_response", success = true })
        return
    end

    stream_name, consumer_name = string.match(api, "^CONSUMER%.MSG%.NEXT%.([^%.]+)%.(.+)$")
    if stream_name then
        local stream = streams[stream_name]
        local consumer = stream and stream.consumers[consumer_name]
        if not consumer then
            api_error(reply, "io.nats.jetstream.api.v1.consumer_msg_next_response", 404, 10014, "consumer not found")
            return
        end
        local batch = tonumber(request.batch) or 1
        local pending = consumer_pending(stream, consumer)
        local delivered = 0
        while delivered < batch and consumer.offset <= #pending do
            local message = stream.messages[pending[consumer.offset]]
            consumer.offset = consumer.offset + 1
            local headers = {}
            for key, value in pairs(message.headers) do
                headers[key] = value
            end
            headers["Nats-Stream"] = stream_name
            headers["Nats-Sequence"] = tostring(message.seq)
            headers["Nats-Subject"] = message.subject
            headers["Nats-Time-Stamp"] = "2026-01-01T00:00:00Z"
            local ack_subject = "$JS.ACK." .. stream_name .. "." .. consumer_name .. "." .. tostring(message.seq)
            deliver_direct(reply, message.subject, ack_subject, message.payload, headers)
            delivered = delivered + 1
        end
        if delivered < batch then
            deliver_direct(reply, reply, nil, "", status_headers(408, "Request Timeout"))
        end
        return
    end

    name = string.match(api, "^DIRECT%.GET%.(.+)$")
    if name then
        local stream = streams[name]
        if not stream then
            api_error(reply, "io.nats.jetstream.api.v1.direct_get_response", 404, 10059, "stream not found")
            return
        end
        local subject = request.last_by_subj
        local found = nil
        for _, message in ipairs(stream.messages) do
            if message.subject == subject then
                found = message
            end
        end
        if not found then
            deliver_direct(reply, reply, nil, "", status_headers(404, "No Messages"))
            return
        end
        local headers = {}
        for key, value in pairs(found.headers) do
            headers[key] = value
        end
        headers["Nats-Stream"] = name
        headers["Nats-Sequence"] = tostring(found.seq)
        headers["Nats-Subject"] = found.subject
        headers["Nats-Time-Stamp"] = "2026-01-01T00:00:00Z"
        deliver_direct(reply, found.subject, nil, found.payload, headers)
        return
    end
end

local function handle_publish(subject, reply, payload, headers)
    stats.pubs = stats.pubs + 1
    if string.sub(subject, 1, 8) == "$JS.ACK." then
        stats.acks = stats.acks + 1
        ack_log[#ack_log + 1] = subject
        return
    end
    if string.sub(subject, 1, 8) == "$JS.API." then
        if reply then
            handle_api(subject, reply, payload)
        end
        return
    end
    local stream = find_stream_by_subject(subject)
    if stream then
        if headers and headers["Nats-Expected-Last-Subject-Sequence"] then
            local expected = tonumber(headers["Nats-Expected-Last-Subject-Sequence"])
            local latest = 0
            for _, message in ipairs(stream.messages) do
                if message.subject == subject then
                    latest = message.seq
                end
            end
            if expected ~= latest then
                if reply then
                    api_error(reply, "io.nats.jetstream.api.v1.pub_ack_response", 400, 10071, "wrong last sequence")
                end
                return
            end
        end
        if headers and headers["KV-Operation"] == "PURGE" then
            local kept = {}
            for _, message in ipairs(stream.messages) do
                if message.subject ~= subject then
                    kept[#kept + 1] = message
                end
            end
            stream.messages = kept
        end
        local message = store_message(stream, subject, payload, headers)
        deliver(subject, nil, payload, headers)
        for consumer_name, consumer in pairs(stream.consumers) do
            local deliver_subject = consumer.config.deliver_subject
            local filter = consumer.config.filter_subject
            if deliver_subject and (not filter or subject_matches(filter, subject)) then
                local delivered_headers = {}
                for key, value in pairs(message.headers or {}) do
                    delivered_headers[key] = value
                end
                delivered_headers["Nats-Stream"] = stream.config.name
                delivered_headers["Nats-Sequence"] = tostring(message.seq)
                delivered_headers["Nats-Subject"] = message.subject
                delivered_headers["Nats-Time-Stamp"] = "2026-01-01T00:00:00Z"
                local ack_subject = "$JS.ACK." .. stream.config.name .. "." .. consumer_name .. "." .. tostring(message.seq)
                deliver_direct(deliver_subject, message.subject, ack_subject, message.payload, delivered_headers)
            end
        end
        if reply then
            respond(reply, { stream = stream.config.name, seq = message.seq, duplicate = false })
        end
        return
    end
    deliver(subject, reply, payload, headers)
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
        local sid
        if #tokens == 4 then
            sid = tokens[4]
        else
            sid = tokens[3]
        end
        state.subs[sid] = { subject = subject }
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
            handle_publish(pending.subject, pending.reply, payload, headers)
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
assert(listener ~= nil, "nats js mock tcp_listen failed")
selenite.util.sleep(0.05)

local connected = false
local client = selenite.nats.connect("nats://127.0.0.1:" .. tostring(PORT), {
    name = "selenite_e2e_js",
    on_connect = function()
        connected = true
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = err
    end,
})
assert(client ~= nil, "selenite.nats.connect returned nil")
assert(pump_until(function()
    return connected or #client_errors > 0
end, 5.0), "nats js connect timed out")
assert(#client_errors == 0, "nats js connect error")

assert(selenite.nats.jetstream ~= nil and selenite.nats.kv ~= nil, "jetstream/kv entry points missing")
assert(client:jetstream() ~= nil, "client:jetstream missing")

local watch_events = {}
local watch_sub = nil
local kv_handle = nil
local obj_handle = nil

local function run_workflow()
    local js = selenite.nats.jetstream(client, { timeout_ms = 3000 })
    assert(js ~= nil, "jetstream handle missing")

    local created, create_err = js:stream_create({ name = "JS_TEST", subjects = { "js.test.>" } })
    assert(created ~= nil, "stream_create failed: " .. tostring(create_err and (create_err.code or create_err)))
    assert(created.config.name == "JS_TEST", "stream_create name")

    local info = js:stream_info("JS_TEST")
    assert(info ~= nil, "stream_info failed")
    assert(info.config.name == "JS_TEST", "stream_info name")
    assert(info.state.messages == 0, "stream_info messages")

    local list = js:stream_list()
    assert(list ~= nil, "stream_list failed")
    assert(list.total >= 1, "stream_list total")

    local names = js:stream_names()
    assert(names ~= nil, "stream_names failed")
    local found_name = false
    for _, name in ipairs(names) do
        if name == "JS_TEST" then
            found_name = true
        end
    end
    assert(found_name, "stream_names missing JS_TEST")

    local updated, update_err = js:stream_update({ name = "JS_TEST", subjects = { "js.test.>", "js.extra.>" }, max_msgs = 100 })
    assert(updated ~= nil, "stream_update failed: " .. tostring(update_err and update_err.code))
    assert(updated.config.max_msgs == 100, "stream_update max_msgs")

    local missing, missing_err = js:stream_info("JS_MISSING")
    assert(missing == nil, "missing stream should be nil")
    assert(type(missing_err) == "table" and missing_err.code == "api_error", "api error table")

    local ack = js:publish("js.test.one", "hello", { timeout_ms = 3000 })
    assert(ack ~= nil, "js publish failed")
    assert(ack.stream == "JS_TEST", "puback stream")
    assert(type(ack.seq) == "number" and ack.seq >= 1, "puback seq")
    assert(ack.duplicate == false, "puback duplicate")

    local direct_table = js:request("$JS.API.STREAM.NAMES", {})
    assert(direct_table ~= nil and type(direct_table.streams) == "table", "js request generic failed")

    local fetched = js:stream_get_message("JS_TEST", ack.seq)
    assert(fetched ~= nil and fetched.message ~= nil and fetched.message.seq == ack.seq, "stream_get_message failed")

    local second_ack = js:publish("js.test.two", "second", { timeout_ms = 3000 })
    assert(second_ack ~= nil, "js second publish failed")
    local deleted_message = js:stream_delete_message("JS_TEST", second_ack.seq)
    assert(deleted_message ~= nil and deleted_message.success == true, "stream_delete_message failed")

    local consumer = js:consumer_create("JS_TEST", {
        name = "c1",
        durable_name = "c1",
        ack_policy = "explicit",
        filter_subject = "js.test.>",
    })
    assert(consumer ~= nil, "consumer_create failed")
    assert(consumer.name == "c1", "consumer_create name")

    local consumer_info = js:consumer_info("JS_TEST", "c1")
    assert(consumer_info ~= nil, "consumer_info failed")
    assert(consumer_info.name == "c1", "consumer_info name")

    local consumer_names = js:consumer_names("JS_TEST")
    assert(consumer_names ~= nil, "consumer_names failed")
    local found_consumer = false
    for _, name in ipairs(consumer_names) do
        if name == "c1" then
            found_consumer = true
        end
    end
    assert(found_consumer, "consumer_names missing c1")

    local consumer_list = js:consumer_list("JS_TEST")
    assert(consumer_list ~= nil and consumer_list.total >= 1, "consumer_list failed")

    local durable = js:durable("JS_TEST", "c_durable", { ack_policy = "explicit", filter_subject = "js.durable.>" })
    assert(durable ~= nil and durable.name == "c_durable", "durable helper failed")

    local messages = js:pull("JS_TEST", "c1", { batch = 1, timeout_ms = 3000 })
    assert(messages ~= nil, "pull failed")
    assert(#messages == 1, "pull batch size")
    local message = messages[1]
    assert(message.subject == "js.test.one", "pull subject")
    assert(message.payload == "hello", "pull payload")
    assert(type(message.headers) == "table", "pull headers")
    assert(message.headers["Nats-Sequence"] == "1", "pull sequence header")
    assert(message:ack() == true, "message ack failed")

    local purged = js:stream_purge("JS_TEST")
    assert(purged ~= nil and purged.success == true, "stream_purge failed")
    local purged_info = js:stream_info("JS_TEST")
    assert(purged_info ~= nil and purged_info.state.messages == 0, "stream_purge left messages")

    local consumer_deleted = js:consumer_delete("JS_TEST", "c1")
    assert(consumer_deleted ~= nil and consumer_deleted.success == true, "consumer_delete failed")

    local kv_created = js:stream_create({ name = "KV_test", subjects = { "$KV.test.>" } })
    assert(kv_created ~= nil, "kv stream create failed")

    local kv = selenite.nats.kv(client, "test", { timeout_ms = 3000 })
    assert(kv ~= nil, "kv handle missing")
    assert(kv:bucket() == "test", "kv bucket")
    kv_handle = kv

    watch_sub = kv:watch("*", {
        on_message = function(sub, entry)
            watch_events[#watch_events + 1] = entry
        end,
    })
    assert(watch_sub ~= nil and watch_sub:id() > 0, "kv watch failed")

    local gamma_revision = kv:put("gamma1", "g1")
    assert(type(gamma_revision) == "number", "kv gamma put")

    local put_revision = kv:put("alpha", "one")
    assert(type(put_revision) == "number" and put_revision >= 1, "kv put revision")

    local second_revision = kv:put("alpha", "two")
    assert(type(second_revision) == "number" and second_revision > put_revision, "kv second put revision")

    local latest_revision = kv:revision("alpha")
    assert(latest_revision == second_revision, "kv revision")

    local cas_revision = kv:cas("alpha", "three", second_revision)
    assert(type(cas_revision) == "number" and cas_revision > second_revision, "kv cas revision")

    local conflict, conflict_err = kv:cas("alpha", "four", second_revision)
    assert(conflict == nil, "kv cas conflict should be nil")
    assert(type(conflict_err) == "table" and conflict_err.code == "api_error", "kv cas conflict error")

    local value3, revision3 = kv:get("alpha")
    assert(value3 == "three", "kv cas value: " .. tostring(value3))
    assert(revision3 == cas_revision, "kv cas get revision")

    local history = kv:history("alpha")
    assert(history ~= nil, "kv history failed")
    assert(#history == 3, "kv history size: " .. tostring(#history))
    assert(history[1].value == "one" and history[1].revision == put_revision, "kv history first")
    assert(history[2].value == "two" and history[2].revision == second_revision, "kv history second")
    assert(history[3].value == "three" and history[3].revision == cas_revision, "kv history third")

    local beta_revision = kv:put("beta", "b1")
    assert(type(beta_revision) == "number", "kv beta put")

    local keys = kv:keys()
    assert(keys ~= nil, "kv keys failed")
    local has_alpha = false
    local has_beta = false
    for _, key in ipairs(keys) do
        if key == "alpha" then
            has_alpha = true
        elseif key == "beta" then
            has_beta = true
        end
    end
    assert(has_alpha and has_beta, "kv keys missing alpha/beta")

    local filtered = kv:keys("beta")
    assert(filtered ~= nil and #filtered == 1 and filtered[1] == "beta", "kv keys filter")

    local purge_revision = kv:purge("beta")
    assert(type(purge_revision) == "number" and purge_revision > beta_revision, "kv purge revision")
    local beta_gone, beta_err = kv:get("beta")
    assert(beta_gone == nil, "kv purge should remove value")
    assert(type(beta_err) == "table" and beta_err.code == "not_found", "kv purge error")

    local keys_after_purge = kv:keys()
    assert(keys_after_purge ~= nil, "kv keys after purge failed")
    for _, key in ipairs(keys_after_purge) do
        assert(key ~= "beta", "kv keys still lists purged key")
    end

    local delete_revision = kv:delete("alpha")
    assert(type(delete_revision) == "number" and delete_revision > cas_revision, "kv delete revision")

    local gone, gone_err = kv:get("alpha")
    assert(gone == nil, "kv get after delete should be nil")
    assert(type(gone_err) == "table" and gone_err.code == "not_found", "kv deleted error")

    local keys_after_delete = kv:keys()
    assert(keys_after_delete ~= nil, "kv keys after delete failed")
    for _, key in ipairs(keys_after_delete) do
        assert(key ~= "alpha", "kv keys still lists deleted key")
    end

    local obj = selenite.nats.object_store(client, "objtest", { timeout_ms = 3000, chunk_size = 5 })
    assert(obj ~= nil, "object_store handle missing")
    obj_handle = obj
    assert(obj:bucket() == "objtest", "object_store bucket")
    assert(obj:id() > 0, "object_store id missing")
    local obj_created = obj:create()
    assert(obj_created ~= nil, "object store create failed")

    local obj_info = obj:put("hello.txt", "hello world", {
        description = "greeting",
        headers = { ["X-Test"] = "yes" },
        metadata = { owner = "e2e" },
    })
    assert(obj_info ~= nil, "object store put failed")
    assert(obj_info.name == "hello.txt", "object store name")
    assert(obj_info.size == 11, "object store size")
    assert(obj_info.chunks == 3, "object store chunks")
    assert(type(obj_info.digest) == "string" and string.sub(obj_info.digest, 1, 7) == "SHA-256", "object store digest")
    assert(obj_info.description == "greeting", "object store description")
    assert(type(obj_info.headers) == "table" and type(obj_info.headers["X-Test"]) == "table", "object store headers shape")
    assert(obj_info.headers["X-Test"][1] == "yes", "object store header value")

    local fetched_info = obj:info("hello.txt")
    assert(fetched_info ~= nil and fetched_info.name == "hello.txt", "object store info failed")

    local obj_value, get_info = obj:get("hello.txt")
    assert(obj_value == "hello world", "object store get value: " .. tostring(obj_value))
    assert(get_info ~= nil and get_info.chunks == 3, "object store get info")

    local missing_object, missing_object_err = obj:get("missing")
    assert(missing_object == nil and type(missing_object_err) == "table" and missing_object_err.code == "not_found", "object store missing error")

    local second_info = obj:put("second", "abc")
    assert(second_info ~= nil, "object store second put failed")
    assert(second_info.chunks == 1, "object store second chunks")

    local entries = obj:list()
    assert(entries ~= nil and #entries >= 2, "object store list failed")
    local listed_names = {}
    for _, entry in ipairs(entries) do
        listed_names[entry.name] = true
    end
    assert(listed_names["hello.txt"] and listed_names["second"], "object store list names")

    local deleted_info = obj:delete("hello.txt")
    assert(deleted_info ~= nil and deleted_info.deleted == true, "object store delete failed")
    local deleted_value, deleted_err = obj:get("hello.txt")
    assert(deleted_value == nil and type(deleted_err) == "table" and deleted_err.code == "not_found", "object store deleted get")
    local shown_value, shown_info = obj:get("hello.txt", { show_deleted = true })
    assert(shown_value == "" and type(shown_info) == "table" and shown_info.deleted == true, "object store show_deleted get")
    local bad_ack = js:publish("$O.objtest.M.YmFk", "{\"deleted\":\"yes\"}", { timeout_ms = 3000 })
    assert(bad_ack ~= nil, "object store malformed metadata publish failed")
    local bad_info, bad_info_err = obj:info("bad")
    assert(bad_info == nil and type(bad_info_err) == "table" and bad_info_err.code == "invalid_response", "malformed object metadata was not rejected")
    local after_delete = obj:list()
    assert(after_delete ~= nil, "object store list after delete failed")
    for _, entry in ipairs(after_delete) do
        assert(entry.name ~= "hello.txt", "object store list still has deleted object")
        assert(entry.name ~= "bad", "object store list included malformed metadata")
    end
    print("nats object store ok")

    local push_created = js:stream_create({ name = "JS_PUSH", subjects = { "js.push.>" } })
    assert(push_created ~= nil, "push stream create failed")

    local stream_deleted = js:stream_delete("JS_TEST")
    assert(stream_deleted ~= nil and stream_deleted.success == true, "stream_delete failed")
    return true
end

local ok, workflow_err, traceback = selenite.util.await(run_workflow, 30)
if not ok then
    error(tostring(workflow_err) .. "\n" .. tostring(traceback))
end
print("nats jetstream/kv api ok")

local js = selenite.nats.jetstream(client, { timeout_ms = 3000 })
local push_events = {}
local push_sub, push_err = selenite.util.await(function()
    return js:consume("JS_PUSH", "push_worker", {
        config = { ack_policy = "explicit", filter_subject = "js.push.>" },
        on_message = function(sub, msg)
            push_events[#push_events + 1] = {
                subscription = sub,
                subject = msg.subject,
                payload = msg.payload,
                reply = msg.reply,
                headers = msg.headers,
                message = msg,
            }
        end,
    })
end, 5.0)
assert(push_sub ~= nil, "js consume failed: " .. tostring(push_err and (push_err.code or push_err)))
assert(client:publish("js.push.one", "pushed") == true, "push publish failed")
assert(pump_until(function()
    return #push_events >= 1
end, 5.0), "push message timed out")
assert(push_events[1].subject == "js.push.one", "push subject")
assert(push_events[1].payload == "pushed", "push payload")
assert(type(push_events[1].reply) == "string" and string.sub(push_events[1].reply, 1, 8) == "$JS.ACK.", "push ack reply: " .. tostring(push_events[1].reply))
assert(push_events[1].message:ack() == true, "push message ack failed")
assert(push_sub:close() == true, "push close failed")

local bad_deliver, bad_deliver_err = js:consume("JS_PUSH", "push_bad", { deliver_subject = "bad\r\nPING" })
assert(bad_deliver == nil and bad_deliver_err == "invalid_argument", "invalid deliver_subject accepted")

local short_events = {}
local short_sub, short_err = selenite.util.await(function()
    return js:consume("JS_PUSH", "push_short", {
        deliver_subject = "short",
        config = { ack_policy = "explicit", filter_subject = "js.push.short" },
        on_message = function(sub, msg)
            short_events[#short_events + 1] = { payload = msg.payload, message = msg }
        end,
    })
end, 5.0)
assert(short_sub ~= nil, "short deliver_subject consume failed: " .. tostring(short_err and (short_err.code or short_err)))
assert(client:publish("js.push.short", "short") == true, "short push publish failed")
assert(pump_until(function()
    return #short_events >= 1
end, 5.0), "short push message timed out")
assert(short_events[1].payload == "short", "short push payload")
assert(short_sub:close() == true, "short push close failed")
print("nats jetstream push consume ok")

assert(pump_until(function()
    return #watch_events >= 1
end, 5.0), "kv watch put timed out")
assert(watch_events[1].key == "gamma1", "kv watch key")
assert(watch_events[1].value == "g1", "kv watch value")
assert(watch_events[1].operation == "PUT", "kv watch put operation")
local delete_result, delete_err = selenite.util.await(function()
    return kv_handle:delete("gamma1")
end, 5.0)
assert(delete_result ~= nil, "kv watch delete failed: " .. tostring(delete_err and delete_err.code))
assert(pump_until(function()
    for index = #watch_events, 1, -1 do
        local entry = watch_events[index]
        if entry.key == "gamma1" and entry.operation == "DEL" then
            return true
        end
    end
    return false
end, 5.0), "kv watch delete timed out")
local last_watch = watch_events[#watch_events]
assert(last_watch.key == "gamma1", "kv watch delete key")
assert(last_watch.operation == "DEL", "kv watch delete operation")
assert(watch_sub:close() == true, "kv watch close failed")
print("nats kv watch ok")

local function handle_count()
    local runtime_stats = selenite.runtime()
    return runtime_stats.handles
end
local baseline_handles = handle_count()
for _ = 1, 3 do
    local repeated_value = selenite.util.await(function()
        return obj_handle:get("second")
    end, 5.0)
    assert(repeated_value == "abc", "repeated object get failed")
end
assert(pump_until(function()
    return handle_count() <= baseline_handles
end, 5.0), "object get leaked auxiliary handles")
print("nats aux handles clean")

assert(stats.api >= 8, "mock did not receive jetstream api calls: " .. tostring(stats.api))
assert(stats.acks >= 1, "mock did not receive ack")
assert(#ack_log >= 1, "ack log empty")
assert(#server_errors == 0, "server transport errors")
assert(#client_errors == 0, "client errors")

assert(client:close() == true, "client close failed")
listener:close()
pump_until(function()
    return false
end, 0.1)

print("E2E_NATS_JS_OK")
