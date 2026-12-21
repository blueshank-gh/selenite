local NATS_PORT = tonumber(os.getenv("NATS_PORT") or "19422")
local REDIS_PORT = tonumber(os.getenv("REDIS_PORT") or "19479")
local MQ_PORT = tonumber(os.getenv("MQ_PORT") or "19488")

local function listen_with_retry(port, opts, name)
    opts.nodelay = true
    local last_err = nil
    for attempt = 1, 40 do
        local listener, err = selenite.raw.tcp_listen("127.0.0.1", port, opts)
        if listener then
            return listener
        end
        last_err = err
        selenite.util.sleep(0.05)
    end
    io.stderr:write("mock_broker: failed to bind " .. name .. " port " .. tostring(port) .. " err=" .. tostring(last_err) .. "\n")
    io.stderr:flush()
    os.exit(1)
end

local function tokenize(subject)
    local parts = {}
    for part in string.gmatch(subject, "([^%.]+)") do
        parts[#parts + 1] = part
    end
    return parts
end

local function subject_matches(filter_parts, subject_parts)
    local fi = 1
    local si = 1
    while fi <= #filter_parts do
        local f = filter_parts[fi]
        if f == ">" then
            return true
        end
        if si > #subject_parts then
            return false
        end
        if f ~= "*" and f ~= subject_parts[si] then
            return false
        end
        fi = fi + 1
        si = si + 1
    end
    return si > #subject_parts
end

local nats_connections = {}

local function nats_send_msg(conn, sid, subject, reply, payload)
    local head = "MSG " .. subject .. " " .. sid
    if reply and reply ~= "" then
        head = head .. " " .. reply
    end
    head = head .. " " .. tostring(#payload) .. "\r\n"
    conn:send(head .. payload .. "\r\n")
end

local function nats_route(subject, reply, payload)
    local subject_parts = tokenize(subject)
    for conn, state in pairs(nats_connections) do
        for sid, sub in pairs(state.subs) do
            if subject_matches(sub.parts, subject_parts) then
                nats_send_msg(conn, sid, subject, reply, payload)
                if sub.max then
                    sub.max = sub.max - 1
                    if sub.max <= 0 then
                        state.subs[sid] = nil
                    end
                end
            end
        end
    end
end

local function nats_handle_line(conn, state, line)
    local tokens = {}
    for token in string.gmatch(line, "(%S+)") do
        tokens[#tokens + 1] = token
    end
    local verb = tokens[1]
    if verb == "CONNECT" then
        conn:send("+OK\r\n")
    elseif verb == "PING" then
        conn:send("PONG\r\n")
    elseif verb == "PONG" then
        return
    elseif verb == "SUB" then
        local subject = tokens[2]
        local sid
        if #tokens == 4 then
            sid = tokens[4]
        else
            sid = tokens[3]
        end
        state.subs[sid] = { parts = tokenize(subject) }
    elseif verb == "UNSUB" then
        local sid = tokens[2]
        if tokens[3] then
            local sub = state.subs[sid]
            if sub then
                sub.max = tonumber(tokens[3])
                if sub.max and sub.max <= 0 then
                    state.subs[sid] = nil
                end
            end
        else
            state.subs[sid] = nil
        end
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

local function nats_on_data(conn, chunk)
    local state = nats_connections[conn]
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
            nats_handle_line(conn, state, line)
        else
            local pending = state.pending
            if #state.buffer < pending.size + 2 then
                return
            end
            local payload = string.sub(state.buffer, 1, pending.size)
            state.buffer = string.sub(state.buffer, pending.size + 3)
            state.mode = "line"
            state.pending = nil
            if pending.subject == "bench.svc" and pending.reply and pending.reply ~= "" then
                nats_route(pending.reply, nil, payload)
            else
                nats_route(pending.subject, pending.reply, payload)
            end
        end
    end
end

local nats_listener = listen_with_retry(NATS_PORT, {
    on_accept = function(_, socket)
        nats_connections[socket] = { buffer = "", mode = "line", pending = nil, subs = {} }
        socket:on_data(nats_on_data)
        socket:on_close(function(conn)
            nats_connections[conn] = nil
        end)
        socket:on_error(function() end)
        socket:send('INFO {"server_id":"mock","version":"1.0.0","proto":1,"max_payload":8388608}\r\n')
    end,
    on_error = function(_, err)
        io.stderr:write("nats listen error: " .. tostring(err and err.code or err) .. "\n")
        io.stderr:flush()
    end,
}, "nats")

local redis_kvs = {}
local redis_conns = {}

local function resp_simple(text)
    return "+" .. text .. "\r\n"
end

local function resp_error(text)
    return "-" .. text .. "\r\n"
end

local function resp_int(value)
    return ":" .. tostring(value) .. "\r\n"
end

local function resp_bulk(value)
    if value == nil then
        return "$-1\r\n"
    end
    return "$" .. tostring(#value) .. "\r\n" .. value .. "\r\n"
end

local function resp_array(elements)
    return "*" .. tostring(#elements) .. "\r\n" .. table.concat(elements)
end

local function resp_map(elements)
    return "%" .. tostring(math.floor(#elements / 2)) .. "\r\n" .. table.concat(elements)
end

local function parse_redis_command(s, pos)
    if pos > #s then
        return nil
    end
    if string.byte(s, pos) ~= 42 then
        return nil
    end
    local line_end = string.find(s, "\r\n", pos, true)
    if not line_end then
        return nil
    end
    local count = tonumber(string.sub(s, pos + 1, line_end - 1))
    if not count then
        return nil
    end
    pos = line_end + 2
    local args = {}
    for i = 1, count do
        if pos > #s or string.byte(s, pos) ~= 36 then
            return nil
        end
        local length_end = string.find(s, "\r\n", pos, true)
        if not length_end then
            return nil
        end
        local length = tonumber(string.sub(s, pos + 1, length_end - 1))
        if not length then
            return nil
        end
        pos = length_end + 2
        if pos + length + 1 > #s then
            return nil
        end
        args[i] = string.sub(s, pos, pos + length - 1)
        pos = pos + length + 2
    end
    return args, pos
end

local function redis_handle_command(sock, conn, args)
    local cmd = string.upper(args[1] or "")
    if cmd == "HELLO" then
        local version = tonumber(args[2] or "2") or 2
        conn.protocol = version == 3 and 3 or 2
        if conn.protocol == 3 then
            sock:send(resp_map({ resp_bulk("server"), resp_bulk("mock"), resp_bulk("proto"), resp_int(3) }))
        else
            sock:send(resp_array({ resp_bulk("proto"), resp_int(2) }))
        end
        return
    end
    if cmd == "AUTH" then
        sock:send(resp_simple("OK"))
        return
    end
    if cmd == "CLIENT" then
        sock:send(resp_simple("OK"))
        return
    end
    if cmd == "SELECT" then
        sock:send(resp_simple("OK"))
        return
    end
    if cmd == "PING" then
        if #args >= 2 then
            sock:send(resp_bulk(args[2]))
        else
            sock:send(resp_simple("PONG"))
        end
        return
    end
    if cmd == "ECHO" then
        sock:send(resp_bulk(args[2] or ""))
        return
    end
    if cmd == "SET" then
        redis_kvs[args[2]] = args[3]
        sock:send(resp_simple("OK"))
        return
    end
    if cmd == "GET" then
        sock:send(resp_bulk(redis_kvs[args[2]]))
        return
    end
    if cmd == "DEL" then
        local removed = 0
        for i = 2, #args do
            if redis_kvs[args[i]] ~= nil then
                redis_kvs[args[i]] = nil
                removed = removed + 1
            end
        end
        sock:send(resp_int(removed))
        return
    end
    if cmd == "INCR" then
        local value = tonumber(redis_kvs[args[2]] or "0") + 1
        redis_kvs[args[2]] = tostring(value)
        sock:send(resp_int(value))
        return
    end
    if cmd == "SUBSCRIBE" then
        for i = 2, #args do
            conn.subs[args[i]] = true
            local total = 0
            for _ in pairs(conn.subs) do
                total = total + 1
            end
            sock:send(resp_array({ resp_bulk("subscribe"), resp_bulk(args[i]), resp_int(total) }))
        end
        return
    end
    if cmd == "PUBLISH" then
        local channel = args[2] or ""
        local payload = args[3] or ""
        local delivered = 0
        for other_sock, other in pairs(redis_conns) do
            if other.subs[channel] then
                local elements = { resp_bulk("message"), resp_bulk(channel), resp_bulk(payload) }
                if other.protocol == 3 then
                    other_sock:send(">" .. tostring(#elements) .. "\r\n" .. table.concat(elements))
                else
                    other_sock:send(resp_array(elements))
                end
                delivered = delivered + 1
            end
        end
        sock:send(resp_int(delivered))
        return
    end
    sock:send(resp_error("ERR unknown command '" .. cmd .. "'"))
end

local function redis_on_data(sock, chunk)
    local state = redis_conns[sock]
    if not state then
        return
    end
    state.incoming = state.incoming .. chunk
    local pos = 1
    while true do
        local args, next_pos = parse_redis_command(state.incoming, pos)
        if not args then
            break
        end
        pos = next_pos
        redis_handle_command(sock, state, args)
    end
    if pos > 1 then
        state.incoming = string.sub(state.incoming, pos)
    end
end

local redis_listener = listen_with_retry(REDIS_PORT, {
    on_accept = function(_, socket)
        redis_conns[socket] = { incoming = "", protocol = 2, subs = {} }
        socket:on_data(redis_on_data)
        socket:on_close(function(conn)
            redis_conns[conn] = nil
        end)
        socket:on_error(function() end)
    end,
    on_error = function(_, err)
        io.stderr:write("redis listen error: " .. tostring(err and err.code or err) .. "\n")
        io.stderr:flush()
    end,
}, "redis")

local mq_connections = {}
local mq_next_packet_id = 1

local function mq_enc_remaining(length)
    local parts = {}
    repeat
        local digit = length % 128
        length = math.floor(length / 128)
        if length > 0 then
            digit = digit + 128
        end
        parts[#parts + 1] = string.char(digit)
    until length == 0
    return table.concat(parts)
end

local function mq_enc_packet(first, body)
    return string.char(first) .. mq_enc_remaining(#body) .. body
end

local function mq_u16(value)
    return string.char(math.floor(value / 256) % 256, value % 256)
end

local function mq_decode_remaining(s, pos)
    local multiplier = 1
    local value = 0
    local count = 0
    while true do
        if pos > #s then
            return nil
        end
        local byte = string.byte(s, pos)
        pos = pos + 1
        value = value + (byte % 128) * multiplier
        count = count + 1
        if byte < 128 then
            break
        end
        multiplier = multiplier * 128
        if count >= 4 then
            return nil
        end
    end
    return value, pos
end

local function mq_read_u16(s, pos)
    if pos + 1 > #s then
        return nil
    end
    return string.byte(s, pos) * 256 + string.byte(s, pos + 1), pos + 2
end

local function mq_read_string(s, pos)
    local len, next_pos = mq_read_u16(s, pos)
    if not len then
        return nil
    end
    if next_pos + len - 1 > #s then
        return nil
    end
    return string.sub(s, next_pos, next_pos + len - 1), next_pos + len
end

local function split_topic(value)
    local parts = {}
    local start = 1
    while true do
        local slash = string.find(value, "/", start, true)
        if not slash then
            parts[#parts + 1] = string.sub(value, start)
            return parts
        end
        parts[#parts + 1] = string.sub(value, start, slash - 1)
        start = slash + 1
    end
end

local function topic_matches(filter_parts, topic_parts)
    local index = 1
    while index <= #filter_parts do
        if filter_parts[index] == "#" then
            return true
        end
        if index > #topic_parts then
            return false
        end
        if filter_parts[index] ~= "+" and filter_parts[index] ~= topic_parts[index] then
            return false
        end
        index = index + 1
    end
    return index > #topic_parts
end

local function mq_next_id()
    local value = mq_next_packet_id
    mq_next_packet_id = mq_next_packet_id + 1
    if mq_next_packet_id > 65535 then
        mq_next_packet_id = 1
    end
    return value
end

local function mq_send_publish(conn, state, topic, payload, qos, retain, dup, reused_id)
    local body_parts = { mq_u16(#topic), topic }
    local first = 0x30
    if retain then
        first = first + 1
    end
    if dup then
        first = first + 8
    end
    if qos > 0 then
        first = first + qos * 2
        local packet_id = reused_id or mq_next_id()
        body_parts[#body_parts + 1] = mq_u16(packet_id)
    end
    if state.level == 5 then
        body_parts[#body_parts + 1] = string.char(0)
    end
    body_parts[#body_parts + 1] = payload
    conn:send(mq_enc_packet(first, table.concat(body_parts)))
end

local function mq_route_publish(topic, payload, qos, retain)
    local topic_parts = split_topic(topic)
    for conn, state in pairs(mq_connections) do
        if state.connected then
            for _, sub in pairs(state.subscriptions) do
                if topic_matches(sub.parts, topic_parts) then
                    local deliver_qos = math.min(qos, sub.qos)
                    mq_send_publish(conn, state, topic, payload, deliver_qos, retain, false)
                end
            end
        end
    end
end

local function mq_handle_packet(conn, state, header, body)
    local packet_type = math.floor(header / 16)
    local flags = header % 16
    if packet_type == 1 then
        local protocol, next_pos = mq_read_string(body, 1)
        if not protocol then
            return
        end
        local level = string.byte(body, next_pos) or 4
        state.level = level
        state.connected = false
        state.subscriptions = {}
        local ack = string.char(0, 0)
        if level == 5 then
            ack = ack .. string.char(0)
        end
        state.connected = true
        conn:send(mq_enc_packet(0x20, ack))
    elseif packet_type == 3 then
        local qos = math.floor(flags / 2) % 4
        local retain = flags % 2
        local topic, pos = mq_read_string(body, 1)
        if not topic then
            return
        end
        local packet_id = nil
        if qos > 0 then
            packet_id, pos = mq_read_u16(body, pos)
        end
        if state.level == 5 then
            local _, prop_pos = mq_decode_remaining(body, pos)
            if not prop_pos then
                return
            end
            pos = prop_pos
        end
        local payload = string.sub(body, pos)
        if qos == 1 and packet_id then
            conn:send(mq_enc_packet(0x40, mq_u16(packet_id)))
        end
        mq_route_publish(topic, payload, qos, retain == 1)
    elseif packet_type == 4 then
        return
    elseif packet_type == 8 then
        local packet_id, pos = mq_read_u16(body, 1)
        if not packet_id then
            return
        end
        if state.level == 5 then
            local _, prop_pos = mq_decode_remaining(body, pos)
            if not prop_pos then
                return
            end
            pos = prop_pos
        end
        local granted = {}
        while pos <= #body do
            local filter, filter_pos = mq_read_string(body, pos)
            if not filter then
                break
            end
            pos = filter_pos
            local qos = string.byte(body, pos) or 0
            pos = pos + 1
            state.subscriptions[filter] = { qos = qos, parts = split_topic(filter) }
            granted[#granted + 1] = string.char(qos)
        end
        local ack_body = mq_u16(packet_id)
        if state.level == 5 then
            ack_body = ack_body .. string.char(0)
        end
        conn:send(mq_enc_packet(0x90, ack_body .. table.concat(granted)))
    elseif packet_type == 10 then
        local packet_id, pos = mq_read_u16(body, 1)
        if not packet_id then
            return
        end
        if state.level == 5 then
            local _, prop_pos = mq_decode_remaining(body, pos)
            if not prop_pos then
                return
            end
            pos = prop_pos
        end
        while pos <= #body do
            local filter, filter_pos = mq_read_string(body, pos)
            if not filter then
                break
            end
            pos = filter_pos
            state.subscriptions[filter] = nil
        end
        local ack_body = mq_u16(packet_id)
        if state.level == 5 then
            ack_body = ack_body .. string.char(0)
        end
        conn:send(mq_enc_packet(0xB0, ack_body))
    elseif packet_type == 12 then
        conn:send(mq_enc_packet(0xD0, ""))
    elseif packet_type == 14 then
        conn:close()
        mq_connections[conn] = nil
    end
end

local function mq_on_data(conn, chunk)
    local state = mq_connections[conn]
    if not state then
        return
    end
    state.buffer = state.buffer .. chunk
    while true do
        if #state.buffer < 2 then
            return
        end
        local first = string.byte(state.buffer, 1)
        local remaining, body_start = mq_decode_remaining(state.buffer, 2)
        if not remaining then
            return
        end
        if #state.buffer < body_start + remaining - 1 then
            return
        end
        local body = string.sub(state.buffer, body_start, body_start + remaining - 1)
        state.buffer = string.sub(state.buffer, body_start + remaining)
        mq_handle_packet(conn, state, first, body)
        if not mq_connections[conn] then
            return
        end
    end
end

local mq_listener = listen_with_retry(MQ_PORT, {
    on_accept = function(_, socket)
        mq_connections[socket] = {
            buffer = "",
            connected = false,
            level = 4,
            subscriptions = {},
        }
        socket:on_data(mq_on_data)
        socket:on_close(function(conn)
            mq_connections[conn] = nil
        end)
        socket:on_error(function() end)
    end,
    on_error = function(_, err)
        io.stderr:write("mq listen error: " .. tostring(err and err.code or err) .. "\n")
        io.stderr:flush()
    end,
}, "mq")

local _listeners = { nats_listener, redis_listener, mq_listener }

local function format_error(err)
    if type(err) == "table" then
        return tostring(err.code) .. " message=" .. tostring(err.message) .. " source=" .. tostring(err.source) .. " error=" .. tostring(err.error)
    end
    return tostring(err)
end

print("READY")
io.stdout:flush()

while true do
    selenite.runtime.wait(0.05)
    local _, runtime_errors = selenite.runtime()
    if runtime_errors and #runtime_errors > 0 then
        for i = 1, #runtime_errors do
            io.stderr:write("mock_broker runtime error: " .. format_error(runtime_errors[i]) .. "\n")
        end
        io.stderr:flush()
    end
end
