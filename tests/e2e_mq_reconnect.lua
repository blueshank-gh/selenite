local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

assert(selenite.mq ~= nil, "selenite.mq missing")

local PORT = 19094
local server_errors = {}
local stats = {
    connects = 0,
    subscribes = 0,
    publishes = 0,
    session_present = 0,
    bad_props = 0,
}
local connections = {}
local sessions = {}

local function enc_packet(first, body)
    local out = selenite.buffer.new()
    out:write_u8(first)
    local len = #body
    repeat
        local digit = len % 128
        len = math.floor(len / 128)
        if len > 0 then
            digit = digit + 128
        end
        out:write_u8(digit)
    until len == 0
    out:write_string(body)
    return out:tostring()
end

local function write_u16_be(buf, value)
    buf:write_u16(value, { endian = "be" })
end

local function write_mq_string(buf, value)
    write_u16_be(buf, #value)
    buf:write_string(value)
end

local function decode_remaining(s, pos)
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

local function read_u16(s, pos)
    if pos + 1 > #s then
        return nil
    end
    return string.byte(s, pos) * 256 + string.byte(s, pos + 1), pos + 2
end

local function read_string(s, pos)
    local len, next_pos = read_u16(s, pos)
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

local function topic_matches(filter, topic)
    local filter_parts = split_topic(filter)
    local topic_parts = split_topic(topic)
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

local function ack_body(state, packet_id)
    local body = selenite.buffer.new()
    write_u16_be(body, packet_id)
    if state.level == 5 then
        body:write_u8(0)
        body:write_u8(0)
    end
    return body:tostring()
end

local function send_publish(conn, state, topic, payload, qos, retain)
    local body = selenite.buffer.new()
    write_mq_string(body, topic)
    local first = 0x30 + qos * 2
    if retain then
        first = first + 1
    end
    if qos > 0 then
        write_u16_be(body, 1)
    end
    if state.level == 5 then
        body:write_u8(0)
    end
    body:write_string(payload)
    conn:send(enc_packet(first, body:tostring()))
end

local function route_publish(topic, payload, qos, retain)
    for conn, state in pairs(connections) do
        if state.connected then
            for filter, sub_qos in pairs(state.subscriptions) do
                if topic_matches(filter, topic) then
                    local deliver_qos = math.min(qos, sub_qos)
                    send_publish(conn, state, topic, payload, deliver_qos, retain)
                end
            end
        end
    end
end

local function note_bad_props(packet_type)
    stats.bad_props = stats.bad_props + 1
    stats.bad_props_packet = stats.bad_props_packet or packet_type
end

local function handle_packet(conn, state, header, body)
    local packet_type = math.floor(header / 16)
    local flags = header % 16
    if packet_type == 1 then
        local pos = 1
        local protocol, next_pos = read_string(body, pos)
        if not protocol then
            return
        end
        local level = string.byte(body, next_pos)
        pos = next_pos + 1
        local connect_flags = string.byte(body, pos) or 0
        pos = pos + 1
        pos = pos + 2
        state.level = level
        if level == 5 then
            local prop_len, prop_pos = decode_remaining(body, pos)
            if not prop_len then
                note_bad_props(packet_type)
                return
            end
            if prop_len ~= 0 then
                note_bad_props(packet_type)
            end
            pos = prop_pos
        end
        local client_id, client_pos = read_string(body, pos)
        if not client_id then
            return
        end
        pos = client_pos
        state.client_id = client_id
        local clean_session = math.floor(connect_flags / 2) % 2 == 1
        local session_present = 0
        if clean_session then
            state.subscriptions = {}
            sessions[client_id] = nil
        elseif sessions[client_id] then
            state.subscriptions = sessions[client_id].subscriptions
            session_present = 1
        else
            state.subscriptions = {}
            sessions[client_id] = { subscriptions = state.subscriptions }
        end
        state.connected = true
        stats.connects = stats.connects + 1
        if session_present == 1 then
            stats.session_present = stats.session_present + 1
        end
        local ack = selenite.buffer.new()
        ack:write_u8(session_present)
        ack:write_u8(0)
        if level == 5 then
            ack:write_u8(0)
        end
        conn:send(enc_packet(0x20, ack:tostring()))
    elseif packet_type == 3 then
        local qos = math.floor(flags / 2) % 4
        local retain = flags % 2
        local pos = 1
        local topic, next_pos = read_string(body, pos)
        if not topic then
            return
        end
        pos = next_pos
        local packet_id = nil
        if qos > 0 then
            packet_id, pos = read_u16(body, pos)
        end
        if state.level == 5 then
            local prop_len, prop_pos = decode_remaining(body, pos)
            if not prop_len then
                note_bad_props(packet_type)
                return
            end
            if prop_len ~= 0 then
                note_bad_props(packet_type)
            end
            pos = prop_pos
        end
        local payload = string.sub(body, pos)
        stats.publishes = stats.publishes + 1
        if topic == "depth/disconnect" or topic == "depth/drop" then
            conn:close()
            return
        end
        if qos == 1 then
            conn:send(enc_packet(0x40, ack_body(state, packet_id)))
        end
        route_publish(topic, payload, qos, retain == 1)
    elseif packet_type == 8 then
        local pos = 1
        local packet_id, next_pos = read_u16(body, pos)
        if not packet_id then
            return
        end
        pos = next_pos
        if state.level == 5 then
            local prop_len, prop_pos = decode_remaining(body, pos)
            if not prop_len then
                note_bad_props(packet_type)
                return
            end
            if prop_len ~= 0 then
                note_bad_props(packet_type)
            end
            pos = prop_pos
        end
        local granted = {}
        while pos <= #body do
            local filter, filter_pos = read_string(body, pos)
            if not filter then
                break
            end
            pos = filter_pos
            local qos = string.byte(body, pos) or 0
            pos = pos + 1
            state.subscriptions[filter] = qos
            granted[#granted + 1] = qos
            stats.subscribes = stats.subscribes + 1
        end
        local ack = selenite.buffer.new()
        write_u16_be(ack, packet_id)
        if state.level == 5 then
            ack:write_u8(0)
        end
        for _, qos in ipairs(granted) do
            ack:write_u8(qos)
        end
        conn:send(enc_packet(0x90, ack:tostring()))
    elseif packet_type == 10 then
        local pos = 1
        local packet_id, next_pos = read_u16(body, pos)
        if not packet_id then
            return
        end
        pos = next_pos
        if state.level == 5 then
            local prop_len, prop_pos = decode_remaining(body, pos)
            if not prop_len then
                note_bad_props(packet_type)
                return
            end
            pos = prop_pos or pos
        end
        while pos <= #body do
            local filter, filter_pos = read_string(body, pos)
            if not filter then
                break
            end
            pos = filter_pos
            state.subscriptions[filter] = nil
        end
        local ack = selenite.buffer.new()
        write_u16_be(ack, packet_id)
        if state.level == 5 then
            ack:write_u8(0)
        end
        conn:send(enc_packet(0xB0, ack:tostring()))
    elseif packet_type == 12 then
        conn:send(enc_packet(0xD0, ""))
    elseif packet_type == 14 then
        conn:close()
    end
end

local function on_data(conn, chunk)
    local state = connections[conn]
    if not state then
        return
    end
    state.buffer = state.buffer .. chunk
    while true do
        if #state.buffer < 2 then
            return
        end
        local first = string.byte(state.buffer, 1)
        local remaining, body_start = decode_remaining(state.buffer, 2)
        if not remaining then
            return
        end
        if #state.buffer < body_start + remaining - 1 then
            return
        end
        local body = string.sub(state.buffer, body_start, body_start + remaining - 1)
        state.buffer = string.sub(state.buffer, body_start + remaining)
        handle_packet(conn, state, first, body)
        if not connections[conn] then
            return
        end
    end
end

local listener = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(_, socket)
        connections[socket] = {
            buffer = "",
            connected = false,
            level = 4,
            client_id = "",
            subscriptions = {},
        }
        socket:on_data(on_data)
        socket:on_close(function(conn)
            connections[conn] = nil
        end)
        socket:on_error(function(_, err)
            server_errors[#server_errors + 1] = err
        end)
    end,
    on_error = function(_, err)
        server_errors[#server_errors + 1] = err
    end,
})
assert(listener ~= nil, "reconnect mock tcp_listen failed")
selenite.util.sleep(0.05)

local messages = {}
local connected = 0
local disconnected = 0
local reconnected = 0
local disconnect_error = nil
local status_at_disconnect = nil
local connected_count = 0
local client_errors = {}
local client
client = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "selenite_e2e_reconnect",
    protocol_version = 5,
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
        status_at_disconnect = client:status()
    end,
    on_reconnect = function()
        reconnected = reconnected + 1
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = err
    end,
})
assert(client ~= nil, "selenite.mq.connect returned nil")
assert(pump_until(function()
    return connected >= 1
end, 5.0), "initial mq connect timed out")
assert(client:is_connected(), "client is not connected")
assert(client:status() == "connected", "initial status: " .. tostring(client:status()))

local subscription = client:subscribe("depth/topic", {
    qos = 1,
    on_message = function(_, topic, payload, message_flags)
        messages[#messages + 1] = { topic = topic, payload = payload, flags = message_flags }
    end,
})
assert(subscription ~= nil, "subscribe failed")
assert(pump_until(function()
    return stats.subscribes >= 1
end, 5.0), "initial subscribe not recorded")

local acked = 0
assert(client:publish("depth/topic", "first", {
    qos = 1,
    on_ack = function()
        acked = acked + 1
    end,
}) == true, "first publish failed")
assert(pump_until(function()
    return acked >= 1 and #messages >= 1
end, 5.0), "first publish timed out: acked=" .. tostring(acked) .. " messages=" .. tostring(#messages) .. " publishes=" .. tostring(stats.publishes))
assert(messages[1].payload == "first", "first payload")

local drop_acked = 0
local drop_error = nil
local subs_before_reconnect = stats.subscribes
assert(client:publish("depth/drop", "lost", {
    qos = 1,
    on_ack = function()
        drop_acked = drop_acked + 1
    end,
    on_error = function(_, err)
        drop_error = err
    end,
}) == true, "drop publish failed")
assert(pump_until(function()
    return disconnected >= 1
end, 5.0), "on_disconnect did not fire")
assert(disconnect_error ~= nil and disconnect_error.code == "connection_closed", "disconnect error code")
assert(status_at_disconnect == "connecting", "status at disconnect: " .. tostring(status_at_disconnect))
assert(pump_until(function()
    return drop_error ~= nil
end, 5.0), "in-flight publish was not failed")
assert(drop_error.code == "connection_closed", "in-flight publish error: " .. tostring(drop_error.code))
assert(drop_acked == 0, "dropped publish should not be acknowledged")
assert(pump_until(function()
    return reconnected >= 1
end, 5.0), "on_reconnect did not fire")
assert(client:is_connected(), "client did not reconnect")
assert(client:status() == "connected", "status after reconnect")
assert(pump_until(function()
    return stats.subscribes >= subs_before_reconnect + 1
end, 5.0), "subscription was not restored")
assert(stats.session_present == 0, "clean session should not report session_present")

local before_after = #messages
assert(client:publish("depth/topic", "after", {
    qos = 1,
    on_ack = function()
        acked = acked + 1
    end,
}) == true, "post-reconnect publish failed")
assert(pump_until(function()
    return #messages > before_after and acked >= 2
end, 5.0), "post-reconnect delivery timed out")
assert(messages[#messages].payload == "after", "post-reconnect payload")
print("mq reconnect and resubscribe ok")

local persist_messages = {}
local persist_connected = 0
local persist_reconnected = 0
local persist_disconnected = 0
local persist = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "selenite_e2e_session",
    protocol_version = 5,
    clean_session = false,
    reconnect = true,
    reconnect_delay_ms = 50,
    reconnect_jitter_ms = 0,
    max_reconnect_attempts = 5,
    on_connect = function()
        persist_connected = persist_connected + 1
    end,
    on_disconnect = function()
        persist_disconnected = persist_disconnected + 1
    end,
    on_reconnect = function()
        persist_reconnected = persist_reconnected + 1
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = err
    end,
})
assert(persist ~= nil, "persistent connect returned nil")
assert(pump_until(function()
    return persist_connected >= 1
end, 5.0), "persistent client connect timed out")
local persist_sub = persist:subscribe("depth/persist", {
    qos = 1,
    on_message = function(_, topic, payload)
        persist_messages[#persist_messages + 1] = { topic = topic, payload = payload }
    end,
})
assert(persist_sub ~= nil, "persistent subscribe failed")
assert(pump_until(function()
    return stats.subscribes >= subs_before_reconnect + 2
end, 5.0), "persistent subscribe not recorded")
local subs_before_persist_reconnect = stats.subscribes
assert(persist:publish("depth/disconnect", "bye") == true, "persistent disconnect publish failed")
assert(pump_until(function()
    return persist_disconnected >= 1
end, 5.0), "persistent on_disconnect did not fire")
assert(pump_until(function()
    return persist_reconnected >= 1
end, 5.0), "persistent on_reconnect did not fire")
assert(stats.session_present >= 1, "session_present was not reported")
pump_until(function()
    return false
end, 0.2)
assert(stats.subscribes == subs_before_persist_reconnect, "session_present triggered resubscribe")
local before_persist = #persist_messages
assert(persist:publish("depth/persist", "persist-after", { qos = 1 }) == true, "persistent publish failed")
assert(pump_until(function()
    return #persist_messages > before_persist
end, 5.0), "persistent delivery after reconnect timed out")
assert(persist_messages[#persist_messages].payload == "persist-after", "persistent payload")
print("mq session_present and resubscribe semantics ok")

local plain_disconnected = 0
local plain_reconnected = 0
local plain = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "selenite_e2e_plain",
    reconnect = false,
    on_disconnect = function()
        plain_disconnected = plain_disconnected + 1
    end,
    on_reconnect = function()
        plain_reconnected = plain_reconnected + 1
    end,
})
assert(plain ~= nil, "plain connect returned nil")
assert(pump_until(function()
    return plain:status() == "connected"
end, 5.0), "plain client did not connect")
assert(plain:publish("depth/disconnect", "x") == true, "plain disconnect publish failed")
assert(pump_until(function()
    return plain_disconnected >= 1
end, 5.0), "plain on_disconnect did not fire")
assert(pump_until(function()
    return plain:status() == "disconnected"
end, 5.0), "plain status did not disconnect")
pump_until(function()
    return false
end, 0.2)
assert(plain_reconnected == 0, "reconnect=false still reconnected")
assert(plain:close() == true, "plain close failed")
print("mq reconnect=false ok")

local manual_messages = {}
local manual_connect_calls = 0
local manual = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "selenite_e2e_manual",
    reconnect = false,
})
assert(manual ~= nil, "manual connect returned nil")
assert(pump_until(function()
    return manual:status() == "connected"
end, 5.0), "manual client did not connect")
assert(manual:on_connect(function()
    manual_connect_calls = manual_connect_calls + 1
end) == manual, "manual on_connect returns client")
local manual_subscribes = stats.subscribes
local manual_sub = manual:subscribe("depth/manual", {
    qos = 0,
    on_message = function(_, topic, payload)
        manual_messages[#manual_messages + 1] = { topic = topic, payload = payload }
    end,
})
assert(manual_sub ~= nil, "manual subscribe failed")
assert(pump_until(function()
    return stats.subscribes > manual_subscribes
end, 5.0), "manual subscribe not recorded")
pump_until(function()
    return false
end, 0.05)
assert(manual:disconnect() == true, "manual disconnect failed")
assert(manual:disconnect() == false, "second manual disconnect should be false")
assert(manual:status() == "disconnected", "manual disconnect status")
local offline_publish, offline_publish_err = manual:publish("depth/manual", "offline")
assert(offline_publish == nil and offline_publish_err == "not_connected", "publish while disconnected")
local manual_subscribes_after = stats.subscribes
assert(manual:connect() == true, "manual connect failed")
assert(manual:connect() == false, "second manual connect should be false")
assert(pump_until(function()
    return manual:status() == "connected" and stats.subscribes > manual_subscribes_after
end, 5.0), "manual client did not reconnect")
assert(manual_connect_calls == 1, "manual mq connect callback")
assert(manual:publish("depth/manual", "after") == true, "manual publish failed")
assert(pump_until(function()
    return #manual_messages >= 1
end, 5.0), "manual delivery after reconnect timed out")
assert(manual_messages[1].topic == "depth/manual" and manual_messages[1].payload == "after", "manual payload")
assert(manual:close() == true, "manual close failed")
local manual_closed_connect, manual_closed_connect_err = manual:connect()
assert(manual_closed_connect == nil and manual_closed_connect_err == "closed", "manual connect after close")

local connects_before_close = stats.connects
assert(client:close() == true, "client close failed")
assert(persist:close() == true, "persistent close failed")
pump_until(function()
    return false
end, 0.3)
assert(stats.connects == connects_before_close, "explicit close reconnected")
assert(stats.bad_props == 0, "broker saw non-empty MQTT5 properties from packet " .. tostring(stats.bad_props_packet))
assert(#server_errors == 0, "server transport errors: " .. tostring(server_errors[1] and server_errors[1].code))

listener:close()

print("E2E_MQ_RECONNECT_OK")
