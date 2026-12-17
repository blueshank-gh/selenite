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

    local stream_deleted = js:stream_delete("JS_TEST")
    assert(stream_deleted ~= nil and stream_deleted.success == true, "stream_delete failed")
    return true
end

local ok, workflow_err, traceback = selenite.util.await(run_workflow, 30)
if not ok then
    error(tostring(workflow_err) .. "\n" .. tostring(traceback))
end
print("nats jetstream/kv api ok")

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
