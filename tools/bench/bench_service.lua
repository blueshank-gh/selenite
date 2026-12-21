local function env_number(name, default)
    local raw = os.getenv(name)
    if raw == nil or raw == "" then
        return default
    end
    local value = tonumber(raw)
    if value == nil or value <= 0 then
        return default
    end
    return value
end

local function env_int(name, default)
    return math.floor(env_number(name, default))
end

local PORTS_FILE = os.getenv("SELENITE_BENCH_PORTS_FILE") or "tools/bench/bench_service_ports.txt"
local DURATION = env_number("SELENITE_BENCH_DURATION", 1.5)
local WARMUP = env_number("SELENITE_BENCH_WARMUP", 0.25)
local MAX_OPS = env_int("SELENITE_BENCH_MAX_OPS", 40000)
local HTTP_WINDOW = env_int("SELENITE_BENCH_HTTP_WINDOW", 8)
local RPC_WINDOW = env_int("SELENITE_BENCH_RPC_WINDOW", 16)
local WS_WINDOW = env_int("SELENITE_BENCH_WS_WINDOW", 16)
local RTC_WINDOW = env_int("SELENITE_BENCH_RTC_WINDOW", 16)
local RTC_CYCLE_MAX = env_int("SELENITE_BENCH_RTC_CYCLE_MAX", 12)

local bench_started = selenite.util.now()
local failures = {}

local function sanitize(text)
    return (tostring(text):gsub("[\r\n]+", " "))
end

local function skip(name, reason)
    print(string.format("SKIP %s reason=%s", name, sanitize(reason)))
end

local function safe_run(name, fn)
    local ok, err = pcall(fn)
    if not ok then
        local message = sanitize(err)
        failures[#failures + 1] = name .. ": " .. message
        print(string.format("FAIL %s error=%s", name, message))
    end
    return ok
end

local function percentile(sorted, q)
    if #sorted == 0 then
        return 0
    end
    local index = math.ceil(#sorted * q)
    if index < 1 then
        index = 1
    end
    if index > #sorted then
        index = #sorted
    end
    return sorted[index]
end

local function report(name, ops, elapsed, samples, payload_bytes, window, mode, extra)
    table.sort(samples)
    local p50 = percentile(samples, 0.50)
    local p99 = percentile(samples, 0.99)
    local p999 = percentile(samples, 0.999)
    local max_us = #samples > 0 and samples[#samples] or 0
    local rate = ops / math.max(elapsed, 1e-9)
    local line = string.format(
        "%s ops=%d ops/s=%.1f p50_us=%.1f p99_us=%.1f p999_us=%.1f max_us=%.1f payload_bytes=%d window=%d mode=%s elapsed_s=%.3f",
        name, ops, rate, p50, p99, p999, max_us, payload_bytes, window, mode, elapsed)
    if extra ~= nil and extra ~= "" then
        line = line .. " " .. extra
    end
    print(line)
end

local function read_ports()
    local file = io.open(PORTS_FILE, "r")
    if file == nil then
        return nil
    end
    local data = file:read("*a")
    file:close()
    local http_port = tonumber(data:match("http=(%d+)"))
    local rpc_port = tonumber(data:match("rpc=(%d+)"))
    local ws_port = tonumber(data:match("ws=(%d+)"))
    if http_port == nil or rpc_port == nil or ws_port == nil then
        return nil
    end
    return { http = http_port, rpc = rpc_port, ws = ws_port }
end

local function wait_for_ports(timeout)
    local deadline = selenite.util.now() + timeout
    while true do
        local ports = read_ports()
        if ports ~= nil then
            return ports
        end
        if selenite.util.now() >= deadline then
            return nil
        end
        selenite.util.sleep(0.02)
    end
end

local function run_windowed(spec)
    local state = {
        inflight = 0,
        sent = 0,
        completed = 0,
        accepting = true,
        recording = false,
        samples = {},
        error = nil,
        handles = {},
    }

    local function fail(message)
        if state.error == nil then
            state.error = message
        end
        state.accepting = false
    end

    local function issue()
        if state.error ~= nil or not state.accepting then
            return
        end
        if state.sent >= MAX_OPS then
            return
        end
        local slot = state.sent + 1
        local started = selenite.util.now()
        local request, request_err = spec.submit(function(value, err)
            local now = selenite.util.now()
            state.handles[slot] = nil
            state.inflight = state.inflight - 1
            if err ~= nil then
                local code = type(err) == "table" and err.code or err
                local message = type(err) == "table" and err.message or ""
                fail("error:" .. tostring(code) .. ":" .. tostring(message))
                return
            end
            local ok, reason = spec.validate(value)
            if not ok then
                fail("validate:" .. tostring(reason))
                return
            end
            if state.recording then
                state.samples[#state.samples + 1] = (now - started) * 1e6
            end
            state.completed = state.completed + 1
            if state.accepting then
                issue()
            end
        end)
        if request == nil then
            fail("submit:" .. tostring(request_err))
            return
        end
        state.handles[slot] = request
        state.sent = state.sent + 1
        state.inflight = state.inflight + 1
    end

    local function phase(duration, recording)
        state.inflight = 0
        state.sent = 0
        state.completed = 0
        state.accepting = true
        state.recording = recording
        state.samples = {}
        state.error = nil
        state.handles = {}
        for _ = 1, spec.window do
            if state.sent >= MAX_OPS then
                break
            end
            issue()
        end
        local started = selenite.util.now()
        local deadline = started + duration
        while true do
            selenite.runtime()
            local now = selenite.util.now()
            if state.error ~= nil then
                state.accepting = false
            elseif state.accepting and (now >= deadline or state.sent >= MAX_OPS) then
                state.accepting = false
            end
            if not state.accepting and state.inflight <= 0 then
                break
            end
            if now >= started + duration + 5.0 then
                if state.error == nil then
                    state.error = "phase_timeout"
                end
                break
            end
        end
        local elapsed = selenite.util.now() - started
        if state.error ~= nil then
            for _, handle in pairs(state.handles) do
                if type(handle) == "userdata" and handle.close ~= nil then
                    pcall(handle.close, handle)
                end
            end
            state.handles = {}
            error(state.error)
        end
        if state.completed < 1 then
            error("no completions")
        end
        return state.completed, elapsed, state.samples
    end

    phase(WARMUP, false)
    local ops, elapsed, samples = phase(DURATION, true)
    report(spec.name, ops, elapsed, samples, spec.payload_bytes, spec.window, spec.mode or "separate", spec.extra)
end

local GET_1K = string.rep("A", 1024)
local GET_256K = string.rep("L", 262144)
local POST_PREFIX = "0123456789abcdef"
local POST_BODY = string.rep(POST_PREFIX, 4096)

local function validate_exact_get(expected)
    return function(response)
        if response.status ~= 200 then
            return false, "status:" .. tostring(response.status)
        end
        if response.body ~= expected then
            return false, "body_len:" .. tostring(response.body and #response.body)
        end
        return true
    end
end

local function validate_large_get(expected)
    local prefix = expected:sub(1, 16)
    local suffix = expected:sub(-16)
    return function(response)
        if response.status ~= 200 then
            return false, "status:" .. tostring(response.status)
        end
        local body = response.body or ""
        if #body ~= #expected or body:sub(1, 16) ~= prefix or body:sub(-16) ~= suffix then
            return false, "body_len:" .. tostring(#body)
        end
        return true
    end
end

local function validate_post_64k(response)
    if response.status ~= 200 then
        return false, "status:" .. tostring(response.status)
    end
    local expected = "ok:" .. tostring(#POST_BODY)
    if response.body ~= expected then
        return false, "body:" .. tostring(response.body)
    end
    return true
end

local function run_http_cases(ports)
    local base = "http://127.0.0.1:" .. tostring(ports.http)
    local get1k_url = base .. "/get1k"
    local get256k_url = base .. "/get256k"
    local post64k_url = base .. "/post64k"
    local post_options = { body = POST_BODY }
    local get1k_validator = validate_exact_get(GET_1K)
    local get256k_validator = validate_large_get(GET_256K)

    local function make_get1k(name, window)
        return {
            name = name,
            window = window,
            payload_bytes = #GET_1K,
            mode = "separate",
            submit = function(callback)
                return selenite.http.get(get1k_url, callback)
            end,
            validate = get1k_validator,
        }
    end

    local function make_post64k(name, window)
        return {
            name = name,
            window = window,
            payload_bytes = #POST_BODY,
            mode = "separate",
            submit = function(callback)
                return selenite.http.post(post64k_url, callback, post_options)
            end,
            validate = validate_post_64k,
        }
    end

    local get256k_spec = {
        name = "http_get_256k",
        window = 1,
        payload_bytes = #GET_256K,
        mode = "separate",
        submit = function(callback)
            return selenite.http.get(get256k_url, callback)
        end,
        validate = get256k_validator,
    }

    safe_run("http_get_1k", function()
        run_windowed(make_get1k("http_get_1k", 1))
    end)
    safe_run("http_get_1k_concurrent", function()
        run_windowed(make_get1k("http_get_1k_concurrent", HTTP_WINDOW))
    end)
    safe_run("http_post_64k", function()
        run_windowed(make_post64k("http_post_64k", 1))
    end)
    safe_run("http_post_64k_concurrent", function()
        run_windowed(make_post64k("http_post_64k_concurrent", HTTP_WINDOW))
    end)
    safe_run("http_get_256k", function()
        run_windowed(get256k_spec)
    end)
end

local function json_bytes(value)
    if type(selenite.codecs) ~= "table" or type(selenite.codecs.json) ~= "table"
        or type(selenite.codecs.json.encode) ~= "function" then
        return 0
    end
    local ok, encoded = pcall(selenite.codecs.json.encode, value)
    if ok and type(encoded) == "string" then
        return #encoded
    end
    return 0
end

local function rpc_sync_call(client, method, params)
    local done = false
    local result = nil
    local result_err = nil
    local call, call_err = client:call(method, params)
    if call == nil then
        error("rpc call failed: " .. tostring(call_err))
    end
    call:on_response(function(value, err)
        result = value
        result_err = err
        done = true
    end)
    local deadline = selenite.util.now() + 5.0
    while not done and selenite.util.now() < deadline do
        selenite.runtime()
    end
    if not done then
        error("rpc sync timeout")
    end
    if result_err ~= nil then
        error("rpc sync error: " .. tostring(result_err.code) .. " " .. tostring(result_err.message))
    end
    return result
end

local function run_rpc_notify(client, name, payload_bytes)
    selenite.runtime()
    local base_handles = selenite.runtime().handles or 0

    local function phase(duration, recording)
        local samples = {}
        local completed = 0
        local sent_total = 0
        local next_started = nil
        local started = selenite.util.now()
        local deadline = started + duration

        local function start_one()
            local at = selenite.util.now()
            local ok, err = client:notify("bench.note", { n = 1 })
            if ok ~= true then
                error("notify_submit:" .. tostring(err))
            end
            next_started = at
            sent_total = sent_total + 1
        end

        start_one()
        while true do
            local stats = selenite.runtime()
            local now = selenite.util.now()
            local handles = stats and stats.handles or 0
            if next_started ~= nil and handles <= base_handles then
                if recording then
                    samples[#samples + 1] = (now - next_started) * 1e6
                end
                completed = completed + 1
                next_started = nil
                if sent_total < MAX_OPS and now < deadline then
                    start_one()
                end
            end
            if next_started == nil then
                break
            end
            if now >= started + duration + 5.0 then
                error("notify_timeout")
            end
        end

        local elapsed = selenite.util.now() - started
        if completed < 1 then
            error("notify no completions")
        end
        return completed, elapsed, samples
    end

    local warm_ops = phase(WARMUP, false)
    local ops, elapsed, samples = phase(DURATION, true)
    local expected = warm_ops + ops
    local actual = rpc_sync_call(client, "bench.count", {})
    if actual ~= expected then
        error("notify_count_mismatch:expected=" .. tostring(expected) .. ":actual=" .. tostring(actual))
    end
    report(name, ops, elapsed, samples, payload_bytes, 1, "separate", "notified=" .. tostring(actual))
end

local function run_rpc_cases(ports)
    local base = "http://127.0.0.1:" .. tostring(ports.rpc) .. "/rpc"
    local client, client_err = selenite.rpc.client(base, { timeout_ms = 5000 })
    if client == nil then
        skip("rpc", "client_create:" .. tostring(client_err))
        return
    end

    local ok, err = pcall(function()
        local params = { 1 }
        local small_bytes = json_bytes({ jsonrpc = "2.0", id = 1, method = "bench.noop", params = params })

        local function validate_small(value)
            if value ~= 1 then
                return false, "value:" .. tostring(value)
            end
            return true
        end

        local function make_call_spec(name, window)
            return {
                name = name,
                window = window,
                payload_bytes = small_bytes,
                mode = "separate",
                submit = function(callback)
                    local call, call_err = client:call("bench.noop", params)
                    if call == nil then
                        return nil, call_err
                    end
                    call:on_response(callback)
                    return call
                end,
                validate = validate_small,
            }
        end

        safe_run("rpc_call_small", function()
            run_windowed(make_call_spec("rpc_call_small", 1))
        end)
        safe_run("rpc_call_small_concurrent", function()
            run_windowed(make_call_spec("rpc_call_small_concurrent", RPC_WINDOW))
        end)

        local batch_requests = {}
        local batch_sample = {}
        for i = 1, 10 do
            batch_requests[i] = { method = "bench.noop", params = { 1 } }
            batch_sample[i] = { jsonrpc = "2.0", id = i, method = "bench.noop", params = { 1 } }
        end
        local batch_bytes = json_bytes(batch_sample)
        local batch_spec = {
            name = "rpc_batch10",
            window = 1,
            payload_bytes = batch_bytes,
            mode = "separate",
            extra = "batch=10",
            submit = function(callback)
                local call, call_err = client:batch(batch_requests)
                if call == nil then
                    return nil, call_err
                end
                call:on_response(callback)
                return call
            end,
            validate = function(responses)
                if type(responses) ~= "table" then
                    return false, "type:" .. type(responses)
                end
                if #responses ~= 10 then
                    return false, "count:" .. tostring(#responses)
                end
                for i = 1, 10 do
                    local item = responses[i]
                    if type(item) ~= "table" or item.result ~= 1 or item.error ~= nil then
                        return false, "item:" .. tostring(i)
                    end
                end
                return true
            end,
        }
        safe_run("rpc_batch10", function()
            run_windowed(batch_spec)
        end)

        safe_run("rpc_notify", function()
            local notify_bytes = json_bytes({ jsonrpc = "2.0", method = "bench.note", params = { n = 1 } })
            run_rpc_notify(client, "rpc_notify", notify_bytes)
        end)
    end)

    client:close()
    selenite.runtime()
    if not ok then
        error(err)
    end
end

local function run_ws_cases(ports)
    local ws_state = {
        payload = nil,
        expect_binary = false,
        opened = false,
        accepting = false,
        recording = false,
        sent = 0,
        completed = 0,
        inflight = 0,
        fifo = {},
        head = 1,
        tail = 0,
        samples = {},
        error = nil,
    }
    local ws_client
    local ws_issue

    local function ws_phase(payload, expect_binary, window, duration, recording)
        ws_state.payload = payload
        ws_state.expect_binary = expect_binary
        ws_state.accepting = true
        ws_state.recording = recording
        ws_state.sent = 0
        ws_state.completed = 0
        ws_state.inflight = 0
        ws_state.fifo = {}
        ws_state.head = 1
        ws_state.tail = 0
        ws_state.samples = {}
        ws_state.error = nil
        for _ = 1, window do
            if ws_state.sent >= MAX_OPS then
                break
            end
            ws_issue()
        end
        local started = selenite.util.now()
        local deadline = started + duration
        while true do
            selenite.runtime()
            local now = selenite.util.now()
            if ws_state.error ~= nil then
                ws_state.accepting = false
            elseif ws_state.accepting and (now >= deadline or ws_state.sent >= MAX_OPS) then
                ws_state.accepting = false
            end
            if not ws_state.accepting and ws_state.inflight <= 0 then
                break
            end
            if now >= started + duration + 5.0 then
                if ws_state.error == nil then
                    ws_state.error = "ws_phase_timeout"
                end
                break
            end
        end
        local elapsed = selenite.util.now() - started
        if ws_state.error ~= nil then
            error(ws_state.error)
        end
        if ws_state.completed < 1 then
            error("ws no completions")
        end
        return ws_state.completed, elapsed, ws_state.samples
    end

    ws_issue = function()
        if ws_state.error ~= nil or not ws_state.accepting then
            return
        end
        if ws_state.sent >= MAX_OPS then
            return
        end
        local started = selenite.util.now()
        local ok, err
        if ws_state.expect_binary then
            ok, err = ws_client:send_binary(ws_state.payload)
        else
            ok, err = ws_client:send(ws_state.payload)
        end
        if ok ~= true then
            ws_state.error = "ws_send:" .. tostring(err)
            ws_state.accepting = false
            return
        end
        ws_state.sent = ws_state.sent + 1
        ws_state.inflight = ws_state.inflight + 1
        ws_state.tail = ws_state.tail + 1
        ws_state.fifo[ws_state.tail] = started
    end

    local url = "ws://127.0.0.1:" .. tostring(ports.ws) .. "/echo"
    ws_client = selenite.ws.connect(url, {
        send_queue_capacity = 4096,
        on_open = function()
            ws_state.opened = true
        end,
        on_message = function(_, message, binary)
            if ws_state.error ~= nil then
                return
            end
            if binary ~= ws_state.expect_binary then
                ws_state.error = "ws_binary:" .. tostring(binary)
                ws_state.accepting = false
                return
            end
            if message ~= ws_state.payload then
                ws_state.error = "ws_payload:" .. tostring(#message)
                ws_state.accepting = false
                return
            end
            local now = selenite.util.now()
            local started = ws_state.fifo[ws_state.head]
            ws_state.fifo[ws_state.head] = nil
            ws_state.head = ws_state.head + 1
            ws_state.inflight = ws_state.inflight - 1
            if ws_state.recording then
                ws_state.samples[#ws_state.samples + 1] = (now - started) * 1e6
            end
            ws_state.completed = ws_state.completed + 1
            if ws_state.accepting then
                ws_issue()
            end
        end,
        on_error = function(_, err)
            ws_state.error = "ws_error:" .. tostring(err.code) .. ":" .. tostring(err.message)
            ws_state.accepting = false
        end,
    })
    if ws_client == nil then
        skip("ws", "connect_nil")
        return
    end

    local open_deadline = selenite.util.now() + 5.0
    while not ws_state.opened and ws_state.error == nil and selenite.util.now() < open_deadline do
        selenite.runtime()
    end
    if not ws_state.opened then
        pcall(ws_client.close, ws_client)
        skip("ws", "connect_failed:" .. tostring(ws_state.error))
        return
    end
    ws_state.error = nil

    local text_64 = string.rep("T", 64)
    local binary_64 = string.rep("B", 64)
    local text_4k = string.rep("W", 4096)

    local ok, err = pcall(function()
        safe_run("ws_echo_text_64", function()
            ws_phase(text_64, false, WS_WINDOW, WARMUP, false)
            local ops, elapsed, samples = ws_phase(text_64, false, WS_WINDOW, DURATION, true)
            report("ws_echo_text_64", ops, elapsed, samples, #text_64, WS_WINDOW, "separate")
        end)
        safe_run("ws_echo_binary_64", function()
            ws_phase(binary_64, true, WS_WINDOW, WARMUP, false)
            local ops, elapsed, samples = ws_phase(binary_64, true, WS_WINDOW, DURATION, true)
            report("ws_echo_binary_64", ops, elapsed, samples, #binary_64, WS_WINDOW, "separate")
        end)
        safe_run("ws_echo_text_4k", function()
            ws_phase(text_4k, false, WS_WINDOW, WARMUP, false)
            local ops, elapsed, samples = ws_phase(text_4k, false, WS_WINDOW, DURATION, true)
            report("ws_echo_text_4k", ops, elapsed, samples, #text_4k, WS_WINDOW, "separate")
        end)
    end)

    pcall(ws_client.close, ws_client)
    for _ = 1, 20 do
        selenite.runtime()
    end
    if not ok then
        error(err)
    end
end

local function rtc_drain_handles(timeout)
    local deadline = selenite.util.now() + timeout
    local last_handles = 0
    while true do
        selenite.runtime()
        if jit and jit.flush then
            pcall(jit.flush)
        end
        collectgarbage("collect")
        collectgarbage("collect")
        local stats = selenite.runtime()
        last_handles = stats and stats.handles or 0
        if last_handles == 0 then
            return true
        end
        if selenite.util.now() >= deadline then
            return false, last_handles
        end
        selenite.util.sleep(0.005)
    end
end

local function rtc_close_pair(pair)
    if pair == nil then
        return
    end
    if pair.dc_a ~= nil then
        pcall(pair.dc_a.close, pair.dc_a)
    end
    if pair.a ~= nil then
        pcall(pair.a.close, pair.a)
    end
    if pair.b ~= nil then
        pcall(pair.b.close, pair.b)
    end
end

local function rtc_clear_pair_refs(pair)
    if pair == nil then
        return
    end
    pair.a = nil
    pair.b = nil
    pair.dc_a = nil
    pair.dc_b = nil
    pair.received = nil
end

local function rtc_connect_pair(label, protocol, on_remote_message)
    local connect_started = selenite.util.now()
    local a, a_err = selenite.rtc.peer({ disable_auto_negotiation = true, bind_address = "127.0.0.1" })
    if a == nil then
        return nil, "peer_a:" .. tostring(a_err)
    end
    local b, b_err = selenite.rtc.peer({ disable_auto_negotiation = true, bind_address = "127.0.0.1" })
    if b == nil then
        pcall(a.close, a)
        a = nil
        rtc_drain_handles(1.0)
        return nil, "peer_b:" .. tostring(b_err)
    end

    local pair = {
        a = a,
        b = b,
        a_desc = nil,
        b_desc = nil,
        a_candidates = {},
        b_candidates = {},
        a_remote_applied = false,
        b_remote_applied = false,
        b_answer_requested = false,
        a_connected = false,
        b_connected = false,
        dc_a = nil,
        dc_b = nil,
        a_open = false,
        b_open = false,
        error = nil,
        received = nil,
    }

    b:on_data_channel(function(_, dc)
        pair.dc_b = dc
        if on_remote_message ~= nil then
            dc:on_message(function(_, message)
                local channel = pair.dc_b
                if channel == nil then
                    return
                end
                local ok, err = on_remote_message(pair, channel, message)
                if ok == false then
                    pair.error = err
                end
            end)
        end
        dc:on_open(function()
            pair.b_open = true
        end)
        dc:on_error(function(_, err)
            pair.error = "dc_b:" .. tostring(err.code) .. ":" .. tostring(err.message)
        end)
    end)
    a:on_local_description(function(_, sdp, kind)
        pair.a_desc = { sdp = sdp, kind = kind }
    end)
    b:on_local_description(function(_, sdp, kind)
        pair.b_desc = { sdp = sdp, kind = kind }
    end)
    a:on_local_candidate(function(_, cand, mid)
        pair.a_candidates[#pair.a_candidates + 1] = { cand = cand, mid = mid }
    end)
    b:on_local_candidate(function(_, cand, mid)
        pair.b_candidates[#pair.b_candidates + 1] = { cand = cand, mid = mid }
    end)
    a:on_state(function(_, state)
        if state == "connected" then
            pair.a_connected = true
        end
    end)
    b:on_state(function(_, state)
        if state == "connected" then
            pair.b_connected = true
        end
    end)

    local function flush_candidates(target, pending)
        while #pending > 0 do
            local entry = table.remove(pending, 1)
            target:add_remote_candidate(entry.cand, entry.mid ~= "" and entry.mid or nil)
        end
    end

    local function step()
        if not pair.b_remote_applied and pair.a_desc ~= nil then
            b:set_remote_description(pair.a_desc.sdp, pair.a_desc.kind)
            pair.b_remote_applied = true
            flush_candidates(b, pair.a_candidates)
            if not pair.b_answer_requested then
                pair.b_answer_requested = true
                b:set_local_description("answer")
            end
        end
        if not pair.a_remote_applied and pair.b_desc ~= nil then
            a:set_remote_description(pair.b_desc.sdp, pair.b_desc.kind)
            pair.a_remote_applied = true
            flush_candidates(a, pair.b_candidates)
        end
        if pair.b_remote_applied then
            flush_candidates(b, pair.a_candidates)
        end
        if pair.a_remote_applied then
            flush_candidates(a, pair.b_candidates)
        end
    end

    local dc_a = a:create_data_channel(label, { protocol = protocol })
    if dc_a == nil then
        rtc_close_pair(pair)
        rtc_clear_pair_refs(pair)
        a = nil
        b = nil
        pair = nil
        rtc_drain_handles(1.0)
        return nil, "create_data_channel"
    end
    pair.dc_a = dc_a
    dc_a:on_open(function()
        pair.a_open = true
    end)
    dc_a:on_error(function(_, err)
        pair.error = "dc_a:" .. tostring(err.code) .. ":" .. tostring(err.message)
    end)

    local desc_ok, desc_err = a:set_local_description("offer")
    if desc_ok ~= true then
        rtc_close_pair(pair)
        rtc_clear_pair_refs(pair)
        dc_a = nil
        a = nil
        b = nil
        pair = nil
        rtc_drain_handles(1.0)
        return nil, "offer:" .. tostring(desc_err)
    end

    local deadline = selenite.util.now() + 10.0
    while true do
        step()
        if pair.a_connected and pair.b_connected and pair.dc_b ~= nil and pair.a_open and pair.b_open
            and pair.dc_a:is_open() and pair.dc_b:is_open() then
            break
        end
        if pair.error ~= nil then
            local reason = pair.error
            rtc_close_pair(pair)
            rtc_clear_pair_refs(pair)
            dc_a = nil
            a = nil
            b = nil
            pair = nil
            rtc_drain_handles(1.0)
            return nil, reason
        end
        if selenite.util.now() >= deadline then
            local reason = "connect_timeout:" .. tostring(a:state()) .. ":" .. tostring(b:state())
            rtc_close_pair(pair)
            rtc_clear_pair_refs(pair)
            dc_a = nil
            a = nil
            b = nil
            pair = nil
            rtc_drain_handles(1.0)
            return nil, reason
        end
        selenite.runtime()
    end
    pair.connect_us = (selenite.util.now() - connect_started) * 1e6
    return pair, nil
end

local function rtc_remote_echo(_, dc, message)
    local ok, err = dc:send(message)
    if ok ~= true then
        return false, "rtc_echo_send:" .. tostring(err)
    end
    return true
end

local function with_rtc_pair(label, protocol, on_remote_message, fn)
    local pair, err = rtc_connect_pair(label, protocol, on_remote_message)
    if pair == nil then
        error(tostring(err))
    end
    local ok, result = pcall(fn, pair)
    rtc_close_pair(pair)
    rtc_clear_pair_refs(pair)
    pair = nil
    local drained, remaining = rtc_drain_handles(2.0)
    if not ok then
        error(result)
    end
    if not drained then
        error("rtc_handles_did_not_clear remaining=" .. tostring(remaining))
    end
    return result
end

local function run_rtc_cases()
    safe_run("rtc_echo_1k", function()
        with_rtc_pair("bench-echo", "selenite.bench", rtc_remote_echo, function(pair)
            local payload = string.rep("R", 1024)
            local state = {
                payload = payload,
                accepting = false,
                recording = false,
                sent = 0,
                completed = 0,
                inflight = 0,
                fifo = {},
                head = 1,
                tail = 0,
                samples = {},
                error = nil,
            }

            local function issue()
                if state.error ~= nil or not state.accepting then
                    return
                end
                if state.sent >= MAX_OPS then
                    return
                end
                local started = selenite.util.now()
                local ok, err = pair.dc_a:send(state.payload)
                if ok ~= true then
                    state.error = "rtc_send:" .. tostring(err)
                    state.accepting = false
                    return
                end
                state.sent = state.sent + 1
                state.inflight = state.inflight + 1
                state.tail = state.tail + 1
                state.fifo[state.tail] = started
            end

            pair.dc_a:on_message(function(_, message)
                if state.error ~= nil then
                    return
                end
                if message ~= state.payload then
                    state.error = "rtc_payload:" .. tostring(#message)
                    state.accepting = false
                    return
                end
                local now = selenite.util.now()
                local started = state.fifo[state.head]
                state.fifo[state.head] = nil
                state.head = state.head + 1
                state.inflight = state.inflight - 1
                if state.recording then
                    state.samples[#state.samples + 1] = (now - started) * 1e6
                end
                state.completed = state.completed + 1
                if state.accepting then
                    issue()
                end
            end)

            local function phase(duration, recording)
                state.accepting = true
                state.recording = recording
                state.sent = 0
                state.completed = 0
                state.inflight = 0
                state.fifo = {}
                state.head = 1
                state.tail = 0
                state.samples = {}
                state.error = nil
                for _ = 1, RTC_WINDOW do
                    if state.sent >= MAX_OPS then
                        break
                    end
                    issue()
                end
                local started = selenite.util.now()
                local deadline = started + duration
                while true do
                    selenite.runtime()
                    local now = selenite.util.now()
                    if state.error == nil and pair.error ~= nil then
                        state.error = pair.error
                    end
                    if state.error ~= nil then
                        state.accepting = false
                    elseif state.accepting and (now >= deadline or state.sent >= MAX_OPS) then
                        state.accepting = false
                    end
                    if not state.accepting and state.inflight <= 0 then
                        break
                    end
                    if now >= started + duration + 5.0 then
                        if state.error == nil then
                            state.error = "rtc_phase_timeout"
                        end
                        break
                    end
                end
                local elapsed = selenite.util.now() - started
                if state.error ~= nil then
                    error(state.error)
                end
                if state.completed < 1 then
                    error("rtc no completions")
                end
                return state.completed, elapsed, state.samples
            end

            phase(WARMUP, false)
            local ops, elapsed, samples = phase(DURATION, true)
            report("rtc_echo_1k", ops, elapsed, samples, #payload, RTC_WINDOW, "in_process", "shared_lua_runtime=1")
        end)
    end)

    safe_run("rtc_cycle", function()
        local function cycle_remote_message(pair, _, message)
            pair.received = message
            return true
        end

        local function run_cycle(index)
            local started = selenite.util.now()
            local label = "cycle-" .. tostring(index)
            local pair, err = rtc_connect_pair(label, "selenite.bench", cycle_remote_message)
            if pair == nil then
                error(err)
            end
            local connect_us = pair.connect_us or 0
            local ok, fn_err = pcall(function()
                local payload = "selenite-bench-cycle"
                local sent, send_err = pair.dc_a:send(payload)
                assert(sent == true, "cycle send: " .. tostring(send_err))
                local deadline = selenite.util.now() + 5.0
                while pair.received ~= payload and selenite.util.now() < deadline do
                    selenite.runtime()
                end
                assert(pair.received == payload, "cycle echo mismatch")
                assert(pair.dc_a:label() == label, "cycle label")
                assert(pair.dc_b:label() == label, "cycle remote label")
            end)
            rtc_close_pair(pair)
            rtc_clear_pair_refs(pair)
            pair = nil
            local drained, remaining = rtc_drain_handles(2.0)
            local elapsed = selenite.util.now() - started
            if not ok then
                error(fn_err)
            end
            if not drained then
                error("cycle_handles_did_not_clear remaining=" .. tostring(remaining))
            end
            return elapsed * 1e6, connect_us
        end

        local warm_us, warm_connect_us = run_cycle(0)
        if warm_us > 2000000 then
            skip("rtc_cycle", string.format("slow_warmup_us=%.1f", warm_us))
            return
        end

        local samples = {}
        local connect_samples = {}
        local total_started = selenite.util.now()
        for index = 1, RTC_CYCLE_MAX do
            local elapsed_us, connect_us = run_cycle(index)
            samples[#samples + 1] = elapsed_us
            connect_samples[#connect_samples + 1] = connect_us
            local elapsed = selenite.util.now() - total_started
            if elapsed >= DURATION and #samples >= 3 then
                break
            end
            if elapsed >= 8.0 then
                break
            end
        end
        local elapsed = selenite.util.now() - total_started
        local connect_total = 0
        local elapsed_total = 0
        for index = 1, #samples do
            elapsed_total = elapsed_total + samples[index]
            connect_total = connect_total + (connect_samples[index] or 0)
        end
        local connect_avg = #samples > 0 and connect_total / #samples or 0
        local teardown_avg = #samples > 0 and (elapsed_total - connect_total) / #samples or 0
        report("rtc_cycle", #samples, elapsed, samples, #("selenite-bench-cycle"), 1, "in_process",
            string.format("connect_avg_us=%.1f teardown_avg_us=%.1f warmup_connect_us=%.1f",
                connect_avg, teardown_avg, warm_connect_us))
    end)
end

local function shutdown_remote(ports)
    if ports == nil then
        return
    end
    local done = false
    local status = nil
    local request = selenite.http.get("http://127.0.0.1:" .. tostring(ports.http) .. "/__shutdown",
        function(response, err)
            if response ~= nil then
                status = response.status
            elseif err ~= nil then
                status = err.code
            end
            done = true
        end)
    if request == nil then
        print("SHUTDOWN request_failed")
        return
    end
    local deadline = selenite.util.now() + 2.0
    while not done and selenite.util.now() < deadline do
        selenite.runtime()
    end
    print(string.format("SHUTDOWN sent ok=%s status=%s", tostring(done), tostring(status)))
end

local ports = wait_for_ports(5.0)
if ports == nil then
    skip("remote", "ports_file_missing:" .. PORTS_FILE)
else
    print(string.format("SERVICES http=%d rpc=%d ws=%d", ports.http, ports.rpc, ports.ws))
end

if type(selenite.http) ~= "table" or type(selenite.http.get) ~= "function"
    or type(selenite.http.post) ~= "function" then
    skip("http", "unavailable")
elseif ports == nil then
    skip("http", "no_server")
else
    safe_run("http_section", function()
        run_http_cases(ports)
    end)
end

if type(selenite.rpc) ~= "table" or type(selenite.rpc.client) ~= "function" then
    skip("rpc", "unavailable")
elseif ports == nil then
    skip("rpc", "no_server")
else
    safe_run("rpc_section", function()
        run_rpc_cases(ports)
    end)
end

if type(selenite.ws) ~= "table" or type(selenite.ws.connect) ~= "function" then
    skip("ws", "unavailable")
elseif ports == nil then
    skip("ws", "no_server")
else
    safe_run("ws_section", function()
        run_ws_cases(ports)
    end)
end

if type(selenite.rtc) ~= "table" or type(selenite.rtc.peer) ~= "function" then
    skip("rtc", "unavailable")
else
    safe_run("rtc_section", run_rtc_cases)
end

if ports ~= nil and type(selenite.http) == "table" and type(selenite.http.get) == "function" then
    safe_run("shutdown", function()
        shutdown_remote(ports)
    end)
end

local total_elapsed = selenite.util.now() - bench_started
print(string.format("SUMMARY total_s=%.2f failures=%d", total_elapsed, #failures))
if #failures > 0 then
    print("FAILURES " .. table.concat(failures, " | "))
end
print("BENCH_DONE")
