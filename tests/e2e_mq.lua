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
assert(type(selenite.mq.connect) == "function", "selenite.mq.connect missing")

local bad_client, bad_err = selenite.mq.connect("not-a-url")
assert(bad_client == nil, "bad url should return nil")
assert(bad_err == "invalid_argument", "bad url error: " .. tostring(bad_err))

local probe, probe_err = selenite.raw.tcp_connect("127.0.0.1", 9, { tls = true })
if probe then
    probe:close()
end
if probe_err == "tls_unavailable" then
    local tls_client, tls_err = selenite.mq.connect("mqtts://127.0.0.1:8883")
    assert(tls_client == nil, "mqtts should fail without TLS support")
    assert(tls_err == "tls_unavailable", "mqtts error: " .. tostring(tls_err))
    print("mqtts tls_unavailable ok")
end

local PORT = 19093
local broker_errors = {}
local broker_stats = {
    connects = 0,
    subscribes = 0,
    unsubscribes = 0,
    publishes = 0,
    pingreqs = 0,
    unsubacks = 0,
    pubrecs = 0,
    pubrels = 0,
    pubcomps = 0,
    v5_connect_props = 0,
    v5_subscribe_props = 0,
    v5_unsubscribe_props = 0,
    v5_publish_props = 0,
    v5_ack_props = 0,
    bad_props = 0,
}
local connections = {}
local next_broker_packet_id = 1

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

local function next_packet_id()
    local value = next_broker_packet_id
    next_broker_packet_id = next_broker_packet_id + 1
    if next_broker_packet_id > 65535 then
        next_broker_packet_id = 1
    end
    return value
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

local function note_ack_props(state, body)
    if state.level == 5 then
        if #body >= 4 and string.byte(body, 3) == 0 and string.byte(body, 4) == 0 then
            broker_stats.v5_ack_props = broker_stats.v5_ack_props + 1
        else
            broker_stats.bad_props = broker_stats.bad_props + 1
        end
    end
end

local function send_publish(conn, state, topic, payload, qos, retain, dup, reused_id)
    local body = selenite.buffer.new()
    write_mq_string(body, topic)
    local first = 0x30
    if retain then
        first = first + 1
    end
    if dup then
        first = first + 8
    end
    if qos > 0 then
        first = first + qos * 2
        local packet_id = reused_id
        if not packet_id then
            packet_id = next_packet_id()
        end
        write_u16_be(body, packet_id)
        if qos == 2 and not reused_id then
            state.outbound_qos2[packet_id] = {
                topic = topic,
                payload = payload,
                retain = retain,
                resent = false,
            }
        end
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
                    send_publish(conn, state, topic, payload, deliver_qos, retain, false)
                end
            end
        end
    end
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
        state.connected = false
        state.subscriptions = {}
        state.inbound_qos2 = {}
        state.outbound_qos2 = {}
        if level == 5 then
            local prop_len, prop_pos = decode_remaining(body, pos)
            if not prop_len then
                broker_stats.bad_props = broker_stats.bad_props + 1
                return
            end
            if prop_len == 0 then
                broker_stats.v5_connect_props = broker_stats.v5_connect_props + 1
            else
                broker_stats.bad_props = broker_stats.bad_props + 1
            end
            pos = prop_pos
        end
        local client_id, client_pos = read_string(body, pos)
        if not client_id then
            return
        end
        pos = client_pos
        state.client_id = client_id
        broker_stats.connects = broker_stats.connects + 1
        if client_id == "refuse-me" then
            local ack = selenite.buffer.new()
            ack:write_u8(0)
            if level == 5 then
                ack:write_u8(0x87)
                ack:write_u8(0)
            else
                ack:write_u8(5)
            end
            conn:send(enc_packet(0x20, ack:tostring()))
            return
        end
        if connect_flags % 8 >= 4 then
            if level == 5 then
                local will_len, will_pos = decode_remaining(body, pos)
                if not will_len or will_len ~= 0 then
                    broker_stats.bad_props = broker_stats.bad_props + 1
                end
                pos = will_pos or pos
            end
            local will_topic, will_pos = read_string(body, pos)
            if will_topic then
                local will_payload, payload_pos = read_string(body, will_pos)
                pos = payload_pos or will_pos
            end
        end
        if connect_flags >= 128 then
            local user, user_pos = read_string(body, pos)
            if user then
                pos = user_pos
            end
        end
        if connect_flags % 128 >= 64 then
            local password, password_pos = read_string(body, pos)
            if password then
                pos = password_pos
            end
        end
        state.connected = true
        local ack = selenite.buffer.new()
        ack:write_u8(0)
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
                broker_stats.bad_props = broker_stats.bad_props + 1
                return
            end
            if prop_len == 0 then
                broker_stats.v5_publish_props = broker_stats.v5_publish_props + 1
            else
                broker_stats.bad_props = broker_stats.bad_props + 1
            end
            pos = prop_pos
        end
        local payload = string.sub(body, pos)
        broker_stats.publishes = broker_stats.publishes + 1
        if qos == 1 then
            conn:send(enc_packet(0x40, ack_body(state, packet_id)))
            route_publish(topic, payload, qos, retain == 1)
        elseif qos == 2 then
            local first = not state.inbound_qos2[packet_id]
            state.inbound_qos2[packet_id] = true
            conn:send(enc_packet(0x50, ack_body(state, packet_id)))
            if first then
                route_publish(topic, payload, qos, retain == 1)
            end
        else
            route_publish(topic, payload, qos, retain == 1)
        end
    elseif packet_type == 4 then
        local packet_id = read_u16(body, 1)
        if packet_id then
            note_ack_props(state, body)
        end
    elseif packet_type == 5 then
        local packet_id = read_u16(body, 1)
        if not packet_id then
            return
        end
        note_ack_props(state, body)
        broker_stats.pubrecs = broker_stats.pubrecs + 1
        local pending = state.outbound_qos2[packet_id]
        if pending then
            if not pending.resent then
                pending.resent = true
                send_publish(conn, state, pending.topic, pending.payload, 2, pending.retain, true, packet_id)
            end
            conn:send(enc_packet(0x62, ack_body(state, packet_id)))
        end
    elseif packet_type == 6 then
        local packet_id = read_u16(body, 1)
        if not packet_id then
            return
        end
        note_ack_props(state, body)
        broker_stats.pubrels = broker_stats.pubrels + 1
        state.inbound_qos2[packet_id] = nil
        conn:send(enc_packet(0x70, ack_body(state, packet_id)))
    elseif packet_type == 7 then
        local packet_id = read_u16(body, 1)
        if not packet_id then
            return
        end
        note_ack_props(state, body)
        broker_stats.pubcomps = broker_stats.pubcomps + 1
        state.outbound_qos2[packet_id] = nil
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
                broker_stats.bad_props = broker_stats.bad_props + 1
                return
            end
            if prop_len == 0 then
                broker_stats.v5_subscribe_props = broker_stats.v5_subscribe_props + 1
            else
                broker_stats.bad_props = broker_stats.bad_props + 1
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
            broker_stats.subscribes = broker_stats.subscribes + 1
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
                broker_stats.bad_props = broker_stats.bad_props + 1
                return
            end
            if prop_len == 0 then
                broker_stats.v5_unsubscribe_props = broker_stats.v5_unsubscribe_props + 1
            else
                broker_stats.bad_props = broker_stats.bad_props + 1
            end
            pos = prop_pos
        end
        while pos <= #body do
            local filter, filter_pos = read_string(body, pos)
            if not filter then
                break
            end
            pos = filter_pos
            state.subscriptions[filter] = nil
        end
        broker_stats.unsubscribes = broker_stats.unsubscribes + 1
        broker_stats.unsubacks = broker_stats.unsubacks + 1
        local ack = selenite.buffer.new()
        write_u16_be(ack, packet_id)
        if state.level == 5 then
            ack:write_u8(0)
        end
        conn:send(enc_packet(0xB0, ack:tostring()))
    elseif packet_type == 12 then
        broker_stats.pingreqs = broker_stats.pingreqs + 1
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

local broker = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(_, socket)
        connections[socket] = {
            buffer = "",
            connected = false,
            level = 4,
            client_id = "",
            subscriptions = {},
            inbound_qos2 = {},
            outbound_qos2 = {},
        }
        socket:on_data(on_data)
        socket:on_close(function(conn)
            connections[conn] = nil
        end)
        socket:on_error(function(_, err)
            broker_errors[#broker_errors + 1] = err
        end)
    end,
    on_error = function(_, err)
        broker_errors[#broker_errors + 1] = err
    end,
})
assert(broker ~= nil, "broker tcp_listen failed")
selenite.util.sleep(0.05)

local client_errors = {}
local connected = false
local disconnected = false
local client = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "selenite_e2e",
    keep_alive = 1,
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
assert(client ~= nil, "selenite.mq.connect returned nil")
assert(pump_until(function()
    return connected or #client_errors > 0
end, 5.0), "mq connect timed out")
assert(#client_errors == 0, "mq connect error: " .. tostring(client_errors[1] and client_errors[1].code))
assert(client:is_connected(), "client is not connected")
assert(client:status() == "connected", "client status: " .. tostring(client:status()))
print("mq connect ok")

local messages = {}
local subscription, sub_err = client:subscribe("test/topic", {
    qos = 2,
    on_message = function(sub, topic, payload, message_flags)
        messages[#messages + 1] = {
            subscription = sub,
            topic = topic,
            payload = payload,
            flags = message_flags,
        }
    end,
})
assert(subscription ~= nil, "subscribe failed: " .. tostring(sub_err))
assert(subscription:id() > 0, "subscription id missing")
assert(pump_until(function()
    return broker_stats.subscribes >= 1
end, 5.0), "broker did not record the subscription")
print("mq subscribe ok")

assert(client:publish("test/topic", "hello-qos0", { qos = 0 }) == true, "qos0 publish failed")
assert(pump_until(function()
    return #messages >= 1
end, 5.0), "qos0 delivery timed out")
assert(messages[1].topic == "test/topic", "qos0 topic: " .. tostring(messages[1].topic))
assert(messages[1].payload == "hello-qos0", "qos0 payload: " .. tostring(messages[1].payload))
assert(messages[1].flags.qos == 0, "qos0 flag: " .. tostring(messages[1].flags.qos))
assert(messages[1].flags.retain == false, "qos0 retain flag")
print("mq qos0 delivery ok")

local acked = 0
assert(client:publish("test/topic", "hello-qos1", {
    qos = 1,
    retain = true,
    on_ack = function()
        acked = acked + 1
    end,
}) == true, "qos1 publish failed")
assert(pump_until(function()
    return #messages >= 2 and acked >= 1
end, 5.0), "qos1 delivery or PUBACK timed out: acked=" .. tostring(acked) .. " messages=" .. tostring(#messages) .. " publishes=" .. tostring(broker_stats.publishes) .. " status=" .. tostring(client:status()) .. " errors=" .. tostring(#client_errors))
assert(messages[2].payload == "hello-qos1", "qos1 payload: " .. tostring(messages[2].payload))
assert(messages[2].flags.qos == 1, "qos1 flag: " .. tostring(messages[2].flags.qos))
assert(messages[2].flags.retain == true, "qos1 retain flag")
assert(acked >= 1, "PUBACK not observed")
print("mq qos1 delivery and PUBACK ok")

local qos2_acked = 0
assert(client:publish("test/topic", "hello-qos2", {
    qos = 2,
    on_ack = function()
        qos2_acked = qos2_acked + 1
    end,
}) == true, "qos2 publish failed")
assert(pump_until(function()
    return qos2_acked >= 1
end, 5.0), "qos2 PUBCOMP timed out")
assert(pump_until(function()
    for _, entry in ipairs(messages) do
        if entry.payload == "hello-qos2" then
            return true
        end
    end
    return false
end, 5.0), "qos2 inbound delivery timed out")
assert(pump_until(function()
    return broker_stats.pubrecs >= 1
end, 5.0), "broker did not send PUBREC")
assert(pump_until(function()
    return broker_stats.pubrels >= 1
end, 5.0), "client did not send PUBREL")
assert(pump_until(function()
    return broker_stats.pubcomps >= 1
end, 5.0), "client did not send PUBCOMP")
print("mq qos2 outbound handshake ok")

local qos2_messages = 0
for _, entry in ipairs(messages) do
    if entry.payload == "hello-qos2" then
        qos2_messages = qos2_messages + 1
    end
end
assert(qos2_messages == 1, "qos2 inbound message delivered " .. tostring(qos2_messages) .. " times")
local qos2_delivery = nil
for _, entry in ipairs(messages) do
    if entry.payload == "hello-qos2" then
        qos2_delivery = entry
    end
end
assert(qos2_delivery ~= nil and qos2_delivery.flags.qos == 2, "qos2 inbound qos flag")
print("mq qos2 inbound dedup ok")

assert(subscription:unsubscribe() == true, "subscription unsubscribe failed")
assert(pump_until(function()
    return broker_stats.unsubacks >= 1
end, 5.0), "UNSUBACK not observed")
local before_unsub = #messages
assert(client:publish("test/topic", "after-unsubscribe", { qos = 0 }) == true, "post-unsubscribe publish failed")
pump_until(function()
    return false
end, 0.3)
assert(#messages == before_unsub, "message delivered after unsubscribe")
print("mq unsubscribe ok")

assert(pump_until(function()
    return broker_stats.pingreqs >= 1
end, 3.0), "PINGREQ not observed")
print("mq keepalive ok")

local v5_messages = {}
local v5_connected = false
local v5 = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "selenite_e2e_v5",
    protocol_version = 5,
    on_connect = function()
        v5_connected = true
    end,
    on_error = function(_, err)
        client_errors[#client_errors + 1] = err
    end,
})
assert(v5 ~= nil, "mqtt5 connect returned nil")
assert(pump_until(function()
    return v5_connected
end, 5.0), "mqtt5 connect timed out")
assert(v5:is_connected(), "mqtt5 client is not connected")
local v5_sub, v5_sub_err = v5:subscribe("v5/topic", {
    qos = 2,
    on_message = function(_, topic, payload, message_flags)
        v5_messages[#v5_messages + 1] = { topic = topic, payload = payload, flags = message_flags }
    end,
})
assert(v5_sub ~= nil, "mqtt5 subscribe failed: " .. tostring(v5_sub_err))
assert(pump_until(function()
    return broker_stats.v5_subscribe_props >= 1
end, 5.0), "mqtt5 SUBSCRIBE property block not observed")
local v5_acked = 0
assert(v5:publish("v5/topic", "v5-qos2", {
    qos = 2,
    on_ack = function()
        v5_acked = v5_acked + 1
    end,
}) == true, "mqtt5 qos2 publish failed")
assert(pump_until(function()
    return v5_acked >= 1 and #v5_messages >= 1
end, 5.0), "mqtt5 qos2 publish or delivery timed out")
assert(v5_messages[1].payload == "v5-qos2", "mqtt5 delivery payload")
assert(v5_messages[1].flags.qos == 2, "mqtt5 delivery qos")
pump_until(function()
    return false
end, 0.1)
assert(#v5_messages == 1, "mqtt5 qos2 duplicate delivered")
assert(v5_sub:unsubscribe() == true, "mqtt5 unsubscribe failed")
assert(pump_until(function()
    return broker_stats.v5_unsubscribe_props >= 1
end, 5.0), "mqtt5 UNSUBSCRIBE property block not observed")
assert(broker_stats.v5_connect_props >= 1, "mqtt5 CONNECT property block not observed")
assert(broker_stats.v5_publish_props >= 1, "mqtt5 PUBLISH property block not observed")
assert(broker_stats.v5_ack_props >= 1, "mqtt5 ack property block not observed")
assert(broker_stats.bad_props == 0, "broker saw non-empty MQTT5 properties")
assert(v5:close() == true, "mqtt5 close failed")
print("mq mqtt5 framing ok")

local refused_error = nil
local refused_status = nil
local refused = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(PORT), {
    client_id = "refuse-me",
    protocol_version = 5,
    on_error = function(_, err)
        refused_error = err
    end,
})
assert(refused ~= nil, "refused connect returned nil")
assert(pump_until(function()
    return refused_error ~= nil
end, 5.0), "mqtt5 refusal timed out")
assert(refused_error.code == "mqtt_refused", "refusal code: " .. tostring(refused_error.code))
assert(refused_error.mqtt_code == 0x87, "refusal mqtt code: " .. tostring(refused_error.mqtt_code))
assert(refused_error.reason_code == 0x87, "refusal reason code: " .. tostring(refused_error.reason_code))
refused_status = refused:status()
assert(refused_status == "disconnected", "refused status: " .. tostring(refused_status))
assert(refused:close() == true, "refused close failed")
print("mq mqtt5 reason codes ok")

assert(client:close() == true, "client close failed")
broker:close()
pump_until(function()
    return false
end, 0.1)
assert(disconnected == false, "user close should not fire on_disconnect")
assert(#broker_errors == 0, "broker transport errors: " .. tostring(broker_errors[1] and broker_errors[1].code))

print("E2E_MQ_OK")
