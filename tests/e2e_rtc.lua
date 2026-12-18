local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

assert(selenite.rtc ~= nil, "selenite.rtc missing")
assert(type(selenite.rtc.peer) == "function", "selenite.rtc.peer missing")

local bad_peer, bad_peer_err = selenite.rtc.peer({ certificate_type = "bogus" })
assert(bad_peer == nil, "invalid certificate_type should fail")
assert(bad_peer_err == "invalid_argument", "invalid certificate_type error: " .. tostring(bad_peer_err))

local a, a_err = selenite.rtc.peer({ disable_auto_negotiation = true })
assert(a ~= nil, "peer a failed: " .. tostring(a_err))
local b, b_err = selenite.rtc.peer({ disable_auto_negotiation = true })
assert(b ~= nil, "peer b failed: " .. tostring(b_err))

local a_desc = nil
local b_desc = nil
local a_candidates = {}
local b_candidates = {}
local a_remote_applied = false
local b_remote_applied = false
local b_answer_requested = false
local a_connected = false
local b_connected = false
local dc_b = nil
local a_open = false
local b_open = false
local received = nil

b:on_data_channel(function(_, dc)
    dc_b = dc
    dc:on_message(function(_, message)
        received = message
    end)
    dc:on_open(function()
        b_open = true
    end)
end)

a:on_local_description(function(_, sdp, kind)
    a_desc = { sdp = sdp, kind = kind }
end)

b:on_local_description(function(_, sdp, kind)
    b_desc = { sdp = sdp, kind = kind }
end)

a:on_local_candidate(function(_, cand, mid)
    a_candidates[#a_candidates + 1] = { cand = cand, mid = mid }
end)

b:on_local_candidate(function(_, cand, mid)
    b_candidates[#b_candidates + 1] = { cand = cand, mid = mid }
end)

a:on_state(function(_, state)
    if state == "connected" then
        a_connected = true
    end
end)

b:on_state(function(_, state)
    if state == "connected" then
        b_connected = true
    end
end)

local function flush_candidates(target, pending)
    while #pending > 0 do
        local entry = table.remove(pending, 1)
        target:add_remote_candidate(entry.cand, entry.mid ~= "" and entry.mid or nil)
    end
end

local function step()
    if not b_remote_applied and a_desc ~= nil then
        b:set_remote_description(a_desc.sdp, a_desc.kind)
        b_remote_applied = true
        flush_candidates(b, a_candidates)
        if not b_answer_requested then
            b_answer_requested = true
            b:set_local_description("answer")
        end
    end
    if not a_remote_applied and b_desc ~= nil then
        a:set_remote_description(b_desc.sdp, b_desc.kind)
        a_remote_applied = true
        flush_candidates(a, b_candidates)
    end
    if b_remote_applied then
        flush_candidates(b, a_candidates)
    end
    if a_remote_applied then
        flush_candidates(a, b_candidates)
    end
end

local dc_a = a:create_data_channel("e2e", { protocol = "selenite.e2e" })
assert(dc_a ~= nil, "create_data_channel failed")
dc_a:on_open(function()
    a_open = true
end)

assert(a:set_local_description("offer") == true, "set_local_description failed")

assert(pump_until(function()
    step()
    return a_connected and b_connected and dc_b ~= nil and a_open and b_open and dc_a:is_open() and dc_b:is_open()
end, 10.0), "rtc connect timed out: a=" .. tostring(a:state()) .. " b=" .. tostring(b:state()))

assert(dc_a:label() == "e2e", "local label: " .. tostring(dc_a:label()))
assert(dc_b:label() == "e2e", "remote label: " .. tostring(dc_b:label()))
assert(dc_a:protocol() == "selenite.e2e", "local protocol: " .. tostring(dc_a:protocol()))
assert(dc_b:protocol() == "selenite.e2e", "remote protocol: " .. tostring(dc_b:protocol()))
assert(dc_a:stream() >= 0, "local stream missing")
assert(dc_a:max_message_size() > 0, "max_message_size missing")
assert(dc_a:buffered_amount() >= 0, "buffered_amount invalid")

local payload = "selenite-rtc-e2e"
assert(dc_a:send(payload) == true, "send failed")
assert(pump_until(function()
    return received ~= nil
end, 5.0), "message not received")
assert(received == payload, "message payload: " .. tostring(received))

local cleared_messages = 0
assert(dc_b:on_message(function()
    cleared_messages = cleared_messages + 1
end) == dc_b, "rtc on_message set did not return channel")
assert(dc_b:on_message(nil) == dc_b, "rtc on_message clear did not return channel")
assert(dc_a:send("after-clear") == true, "rtc send after clear failed")
pump_until(function()
    return false
end, 0.2)
assert(cleared_messages == 0, "cleared rtc on_message callback fired")
assert(dc_b:on_error(false) == dc_b, "rtc on_error clear did not return channel")
assert(a:on_state(false) == a, "rtc peer on_state clear did not return peer")
print("rtc callback clearing ok")

assert(dc_a:close() == true, "channel close failed")
assert(dc_a:is_closed(), "channel not closed")
assert(a:close() == true, "peer a close failed")
assert(b:close() == true, "peer b close failed")
assert(a:is_closed(), "peer a not closed")
assert(b:is_closed(), "peer b not closed")
pump_until(function()
    return false
end, 0.1)

print("E2E_RTC_OK")
