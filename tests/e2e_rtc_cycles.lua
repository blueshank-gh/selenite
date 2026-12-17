local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local cycle_count = tonumber(os.getenv("SELENITE_RTC_CYCLES") or "3")
if cycle_count == nil or cycle_count < 1 then
    cycle_count = 3
end
cycle_count = math.floor(cycle_count)

local function run_cycle(index)
    local a, a_err = selenite.rtc.peer({ disable_auto_negotiation = true })
    assert(a ~= nil, "peer a failed on cycle " .. tostring(index) .. ": " .. tostring(a_err))
    local b, b_err = selenite.rtc.peer({ disable_auto_negotiation = true })
    assert(b ~= nil, "peer b failed on cycle " .. tostring(index) .. ": " .. tostring(b_err))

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

    local label = "cycle-" .. tostring(index)
    local dc_a = a:create_data_channel(label, { protocol = "selenite.e2e" })
    assert(dc_a ~= nil, "create_data_channel failed on cycle " .. tostring(index))
    dc_a:on_open(function()
        a_open = true
    end)

    assert(a:set_local_description("offer") == true, "set_local_description failed on cycle " .. tostring(index))

    assert(pump_until(function()
        step()
        return a_connected and b_connected and dc_b ~= nil and a_open and b_open and dc_a:is_open() and dc_b:is_open()
    end, 10.0), "rtc connect timed out on cycle " .. tostring(index) .. ": a=" .. tostring(a:state()) .. " b=" .. tostring(b:state()))

    assert(dc_a:label() == label, "local label mismatch on cycle " .. tostring(index))
    assert(dc_b:label() == label, "remote label mismatch on cycle " .. tostring(index))
    assert(dc_a:protocol() == "selenite.e2e", "local protocol mismatch on cycle " .. tostring(index))
    assert(dc_b:protocol() == "selenite.e2e", "remote protocol mismatch on cycle " .. tostring(index))

    local payload = "selenite-rtc-cycle-" .. tostring(index)
    assert(dc_a:send(payload) == true, "send failed on cycle " .. tostring(index))
    assert(pump_until(function()
        return received ~= nil
    end, 5.0), "message not received on cycle " .. tostring(index))
    assert(received == payload, "message payload mismatch on cycle " .. tostring(index))

    assert(dc_a:close() == true, "channel close failed on cycle " .. tostring(index))
    assert(dc_a:is_closed(), "channel not closed on cycle " .. tostring(index))
    assert(a:close() == true, "peer a close failed on cycle " .. tostring(index))
    assert(b:close() == true, "peer b close failed on cycle " .. tostring(index))
    assert(a:is_closed(), "peer a not closed on cycle " .. tostring(index))
    assert(b:is_closed(), "peer b not closed on cycle " .. tostring(index))
    pump_until(function()
        return false
    end, 0.05)
end

for index = 1, cycle_count do
    run_cycle(index)
    if jit then
        jit.flush()
    end
    collectgarbage("collect")
    collectgarbage("collect")
    assert(pump_until(function()
        return selenite.runtime().handles == 0
    end, 2.0), "rtc handles did not clear after cycle " .. tostring(index))
    selenite.util.sleep(0.01)
end

print("E2E_RTC_CYCLES_OK")
