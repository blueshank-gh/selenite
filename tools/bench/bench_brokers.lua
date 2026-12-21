local unpack = table.unpack or unpack
local now = selenite.util.now
local runtime = selenite.runtime

local NATS_PORT = tonumber(os.getenv("NATS_PORT") or "19422")
local REDIS_PORT = tonumber(os.getenv("REDIS_PORT") or "19479")
local MQ_PORT = tonumber(os.getenv("MQ_PORT") or "19488")

local mq_client_counter = 0

local function pump_until(predicate, timeout)
    local deadline = now() + timeout
    while true do
        if predicate() then
            return true
        end
        if now() >= deadline then
            return false
        end
        runtime()
    end
end

local function percentile(sorted, p)
    local count = #sorted
    if count == 0 then
        return 0
    end
    local index = math.ceil(p * count)
    if index < 1 then
        index = 1
    elseif index > count then
        index = count
    end
    return sorted[index]
end

local function emit_result(name, ops, elapsed, samples, extra)
    local sorted = {}
    for i = 1, #samples do
        sorted[i] = samples[i]
    end
    table.sort(sorted)
    local p50 = percentile(sorted, 0.5)
    local p99 = percentile(sorted, 0.99)
    local p999 = percentile(sorted, 0.999)
    local rate = ops / elapsed
    local line = string.format(
        "%s ops=%d ops/s=%.0f p50_us=%.1f p99_us=%.1f p999_us=%.1f mode=mock_loopback wall_ms=%.1f",
        name,
        ops,
        rate,
        p50,
        p99,
        p999,
        elapsed * 1000.0
    )
    if extra and #extra > 0 then
        line = line .. " " .. extra
    end
    print(line)
    io.stdout:flush()
end

local function nats_connect()
    local errors = {}
    local connected = false
    local client, err = selenite.nats.connect("nats://127.0.0.1:" .. tostring(NATS_PORT), {
        name = "selenite_bench",
        on_connect = function()
            connected = true
        end,
        on_error = function(_, e)
            errors[#errors + 1] = e
        end,
    })
    if not client then
        error("nats connect returned nil: " .. tostring(err))
    end
    if not pump_until(function() return connected or #errors > 0 end, 5.0) then
        error("nats connect timeout")
    end
    if #errors > 0 then
        error("nats connect error: " .. tostring(errors[1] and errors[1].code))
    end
    return client, errors
end

local function nats_flush_wait(client)
    local done = false
    local flush_err = nil
    local flush, ferr = client:flush({
        on_response = function()
            done = true
        end,
        on_error = function(e)
            flush_err = e
            done = true
        end,
    })
    if not flush then
        error("nats flush returned nil: " .. tostring(ferr))
    end
    if not pump_until(function() return done end, 10.0) then
        error("nats flush timeout")
    end
    if flush_err then
        error("nats flush error: " .. tostring(flush_err.code))
    end
end

local function redis_connect()
    local errors = {}
    local connected = false
    local client, err = selenite.redis.connect("redis://127.0.0.1:" .. tostring(REDIS_PORT), {
        on_connect = function()
            connected = true
        end,
        on_error = function(_, e)
            errors[#errors + 1] = e
        end,
    })
    if not client then
        error("redis connect returned nil: " .. tostring(err))
    end
    if not pump_until(function() return connected or #errors > 0 end, 5.0) then
        error("redis connect timeout")
    end
    if #errors > 0 then
        error("redis connect error: " .. tostring(errors[1] and errors[1].code))
    end
    return client, errors
end

local function redis_call_wait(client, ...)
    local call_args = { ... }
    local done = false
    local result = nil
    local call_err = nil
    call_args[#call_args + 1] = {
        on_response = function(value)
            result = value
            done = true
        end,
        on_error = function(e)
            call_err = e
            done = true
        end,
    }
    local request, cerr = client:call(unpack(call_args))
    if not request then
        error("redis call returned nil: " .. tostring(cerr))
    end
    if not pump_until(function() return done end, 5.0) then
        error("redis call timeout: " .. tostring(call_args[1]))
    end
    if call_err then
        error("redis call error: " .. tostring(call_err.code))
    end
    return result
end

local function mq_connect()
    mq_client_counter = mq_client_counter + 1
    local errors = {}
    local connected = false
    local client, err = selenite.mq.connect("mqtt://127.0.0.1:" .. tostring(MQ_PORT), {
        client_id = "selenite_bench_" .. tostring(mq_client_counter),
        on_connect = function()
            connected = true
        end,
        on_error = function(_, e)
            errors[#errors + 1] = e
        end,
    })
    if not client then
        error("mq connect returned nil: " .. tostring(err))
    end
    if not pump_until(function() return connected or #errors > 0 end, 5.0) then
        error("mq connect timeout")
    end
    if #errors > 0 then
        error("mq connect error: " .. tostring(errors[1] and errors[1].code))
    end
    return client, errors
end

local function bench_nats_publish(name, payload_size, window, total, warmup)
    local client, errors = nats_connect()
    local payload = string.rep("n", payload_size)
    local function run_batch(count)
        local started = now()
        for i = 1, count do
            local ok, perr = client:publish("bench.pub", payload)
            if not ok then
                error("nats publish failed: " .. tostring(perr))
            end
        end
        nats_flush_wait(client)
        return now() - started
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        samples[#samples + 1] = run_batch(count) * 1e6
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #errors > 0 then
        error("nats client errors: " .. tostring(errors[1] and errors[1].code))
    end
    client:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " samples=batch")
end

local function bench_nats_request(name, payload_size, window, total, warmup)
    local client, errors = nats_connect()
    local payload = string.rep("r", payload_size)
    local function run_batch(count)
        local done = 0
        local bad = 0
        local samples_local = {}
        local requests = {}
        for i = 1, count do
            local started = now()
            local request, rerr = client:request("bench.svc", payload, { timeout_ms = 5000 })
            if not request then
                error("nats request failed: " .. tostring(rerr))
            end
            requests[#requests + 1] = request
            request:on_response(function(response)
                if not response or response.data ~= payload then
                    bad = bad + 1
                end
                samples_local[#samples_local + 1] = (now() - started) * 1e6
                done = done + 1
            end)
            request:on_error(function(err)
                bad = bad + 1
                samples_local[#samples_local + 1] = (now() - started) * 1e6
                done = done + 1
            end)
        end
        if not pump_until(function() return done >= count end, 10.0) then
            error("nats request timeout done=" .. tostring(done))
        end
        if done ~= count then
            error("nats request completion mismatch done=" .. tostring(done))
        end
        if bad > 0 then
            error("nats request validation errors=" .. tostring(bad))
        end
        return samples_local
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        local batch_samples = run_batch(count)
        for i = 1, #batch_samples do
            samples[#samples + 1] = batch_samples[i]
        end
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #errors > 0 then
        error("nats client errors: " .. tostring(errors[1] and errors[1].code))
    end
    client:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " samples=op")
end

local function bench_nats_fanout(name, payload_size, fanout, window, total, warmup)
    local pub, pub_errors = nats_connect()
    local sub, sub_errors = nats_connect()
    local payload = string.rep("f", payload_size)
    local delivered = 0
    local bad = 0
    local subscriptions = {}
    for i = 1, fanout do
        local subscription, serr = sub:subscribe("bench.fan", {
            on_message = function(_, msg)
                if msg.data ~= payload then
                    bad = bad + 1
                end
                delivered = delivered + 1
            end,
        })
        if not subscription then
            error("nats fanout subscribe failed: " .. tostring(serr))
        end
        subscriptions[#subscriptions + 1] = subscription
    end
    nats_flush_wait(sub)
    local function run_batch(count)
        local target = delivered + count * fanout
        local started = now()
        for i = 1, count do
            local ok, perr = pub:publish("bench.fan", payload)
            if not ok then
                error("nats fanout publish failed: " .. tostring(perr))
            end
        end
        nats_flush_wait(pub)
        if not pump_until(function() return delivered >= target end, 10.0) then
            error("nats fanout timeout delivered=" .. tostring(delivered) .. " target=" .. tostring(target))
        end
        if delivered ~= target then
            error("nats fanout mismatch delivered=" .. tostring(delivered) .. " target=" .. tostring(target))
        end
        if bad > 0 then
            error("nats fanout validation errors=" .. tostring(bad))
        end
        return now() - started
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        samples[#samples + 1] = run_batch(count) * 1e6
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #pub_errors > 0 then
        error("nats publisher errors: " .. tostring(pub_errors[1] and pub_errors[1].code))
    end
    if #sub_errors > 0 then
        error("nats subscriber errors: " .. tostring(sub_errors[1] and sub_errors[1].code))
    end
    pub:close()
    sub:close()
    emit_result(
        name,
        ops * fanout,
        elapsed,
        samples,
        "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " fanout=" .. tostring(fanout) .. " samples=batch"
    )
end

local function bench_redis_cmd(name, cmd, payload_size, depth, total, warmup)
    local client, errors = redis_connect()
    local value = string.rep("v", payload_size)
    local expected
    if cmd == "PING" then
        expected = "PONG"
    elseif cmd == "SET" then
        expected = "OK"
    else
        expected = value
        local set_result = redis_call_wait(client, "SET", "bench:key", value)
        if set_result ~= "OK" then
            error("redis setup SET failed: " .. tostring(set_result))
        end
    end
    local function issue(on_response, on_error)
        local options = { on_response = on_response, on_error = on_error }
        local request, cerr
        if cmd == "PING" then
            request, cerr = client:call("PING", options)
        elseif cmd == "SET" then
            request, cerr = client:call("SET", "bench:key", value, options)
        else
            request, cerr = client:call("GET", "bench:key", options)
        end
        if not request then
            error("redis " .. cmd .. " call failed: " .. tostring(cerr))
        end
        return request
    end
    local function run_batch(count)
        local starts = {}
        local head = 0
        local done = 0
        local bad = 0
        local samples_local = {}
        local requests = {}
        local function on_response(reply)
            head = head + 1
            if reply ~= expected then
                bad = bad + 1
            end
            samples_local[#samples_local + 1] = (now() - starts[head]) * 1e6
            done = done + 1
        end
        local function on_error(err)
            head = head + 1
            bad = bad + 1
            samples_local[#samples_local + 1] = (now() - starts[head]) * 1e6
            done = done + 1
        end
        for i = 1, count do
            starts[i] = now()
            requests[#requests + 1] = issue(on_response, on_error)
        end
        if not pump_until(function() return done >= count end, 10.0) then
            error("redis " .. cmd .. " timeout done=" .. tostring(done))
        end
        if done ~= count then
            error("redis " .. cmd .. " completion mismatch done=" .. tostring(done))
        end
        if bad > 0 then
            error("redis " .. cmd .. " validation errors=" .. tostring(bad))
        end
        return samples_local
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(depth, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(depth, total - ops)
        local batch_samples = run_batch(count)
        for i = 1, #batch_samples do
            samples[#samples + 1] = batch_samples[i]
        end
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #errors > 0 then
        error("redis client errors: " .. tostring(errors[1] and errors[1].code))
    end
    client:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(depth) .. " samples=op")
end

local function bench_redis_pubsub(name, payload_size, window, total, warmup)
    local pub, pub_errors = redis_connect()
    local sub, sub_errors = redis_connect()
    local channel = "bench:ch"
    local payload = string.rep("p", payload_size)
    local received = 0
    local bad = 0
    local recording = false
    local batch_starts = nil
    local batch_head = 0
    local batch_samples = nil
    local subscription, serr = sub:subscribe(channel, {
        on_message = function(_, ch, data, meta)
            if ch ~= channel or data ~= payload or meta.pattern ~= nil then
                bad = bad + 1
            end
            if recording then
                batch_head = batch_head + 1
                local started = batch_starts[batch_head]
                if started then
                    batch_samples[#batch_samples + 1] = (now() - started) * 1e6
                end
            end
            received = received + 1
        end,
    })
    if not subscription then
        error("redis subscribe failed: " .. tostring(serr))
    end
    local active = false
    local deadline = now() + 5.0
    while not active and now() < deadline do
        local delivered = redis_call_wait(pub, "PUBLISH", channel, payload)
        if delivered == 1 then
            active = pump_until(function() return received >= 1 end, 0.5)
        end
        if not active then
            runtime()
        end
    end
    if not active then
        error("redis pubsub subscription not active")
    end
    received = 0
    bad = 0
    local function run_batch(count)
        local target = received + count
        local starts = {}
        local head = 0
        local done = 0
        local local_bad = 0
        local publish_requests = {}
        batch_starts = starts
        batch_head = 0
        batch_samples = {}
        recording = true
        for i = 1, count do
            starts[i] = now()
            local request, cerr = pub:call("PUBLISH", channel, payload, {
                on_response = function(reply)
                    head = head + 1
                    if reply ~= 1 then
                        local_bad = local_bad + 1
                    end
                    done = done + 1
                end,
                on_error = function(err)
                    local_bad = local_bad + 1
                    done = done + 1
                end,
            })
            if not request then
                error("redis publish failed: " .. tostring(cerr))
            end
            publish_requests[#publish_requests + 1] = request
        end
        if not pump_until(function() return done >= count and received >= target end, 10.0) then
            error("redis pubsub timeout done=" .. tostring(done) .. " received=" .. tostring(received))
        end
        recording = false
        if done ~= count or received ~= target then
            error("redis pubsub mismatch done=" .. tostring(done) .. " received=" .. tostring(received) .. " target=" .. tostring(target))
        end
        if local_bad > 0 then
            error("redis publish validation errors=" .. tostring(local_bad))
        end
        return batch_samples
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    if bad > 0 then
        error("redis pubsub validation errors=" .. tostring(bad))
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        local batch_samples = run_batch(count)
        for i = 1, #batch_samples do
            samples[#samples + 1] = batch_samples[i]
        end
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if bad > 0 then
        error("redis pubsub validation errors=" .. tostring(bad))
    end
    if #pub_errors > 0 then
        error("redis publisher errors: " .. tostring(pub_errors[1] and pub_errors[1].code))
    end
    if #sub_errors > 0 then
        error("redis subscriber errors: " .. tostring(sub_errors[1] and sub_errors[1].code))
    end
    pub:close()
    sub:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " samples=op")
end

local function bench_mq_publish_qos0(name, payload_size, window, total, warmup)
    local client, errors = mq_connect()
    local payload = string.rep("q", payload_size)
    local function run_batch(count)
        local started = now()
        for i = 1, count do
            local ok, perr = client:publish("bench/pub", payload, { qos = 0 })
            if not ok then
                error("mq publish failed: " .. tostring(perr))
            end
        end
        local acked = false
        local ack_err = nil
        local ok, perr = client:publish("bench/barrier", "z", {
            qos = 1,
            on_ack = function()
                acked = true
            end,
            on_error = function(_, err)
                ack_err = err
                acked = true
            end,
        })
        if not ok then
            error("mq barrier publish failed: " .. tostring(perr))
        end
        if not pump_until(function() return acked end, 10.0) then
            error("mq barrier timeout")
        end
        if ack_err then
            error("mq barrier error: " .. tostring(ack_err.code))
        end
        return now() - started
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        samples[#samples + 1] = run_batch(count) * 1e6
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #errors > 0 then
        error("mq client errors: " .. tostring(errors[1] and errors[1].code))
    end
    client:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " samples=batch")
end

local function bench_mq_publish_qos1(name, payload_size, window, total, warmup)
    local client, errors = mq_connect()
    local payload = string.rep("m", payload_size)
    local function run_batch(count)
        local starts = {}
        local head = 0
        local done = 0
        local bad = 0
        local samples_local = {}
        local function on_ack()
            head = head + 1
            samples_local[#samples_local + 1] = (now() - starts[head]) * 1e6
            done = done + 1
        end
        local function on_error(_, err)
            head = head + 1
            bad = bad + 1
            samples_local[#samples_local + 1] = (now() - starts[head]) * 1e6
            done = done + 1
        end
        for i = 1, count do
            starts[i] = now()
            local ok, perr = client:publish("bench/pub", payload, {
                qos = 1,
                on_ack = on_ack,
                on_error = on_error,
            })
            if not ok then
                error("mq qos1 publish failed: " .. tostring(perr))
            end
        end
        if not pump_until(function() return done >= count end, 10.0) then
            error("mq qos1 timeout done=" .. tostring(done))
        end
        if done ~= count then
            error("mq qos1 completion mismatch done=" .. tostring(done))
        end
        if bad > 0 then
            error("mq qos1 errors=" .. tostring(bad))
        end
        return samples_local
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        local batch_samples = run_batch(count)
        for i = 1, #batch_samples do
            samples[#samples + 1] = batch_samples[i]
        end
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #errors > 0 then
        error("mq client errors: " .. tostring(errors[1] and errors[1].code))
    end
    client:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " samples=op")
end

local function bench_mq_sub_deliver(name, payload_size, window, total, warmup)
    local client, errors = mq_connect()
    local topic = "bench/sub"
    local payload = string.rep("s", payload_size)
    local received = 0
    local bad = 0
    local recording = false
    local batch_starts = nil
    local batch_head = 0
    local batch_samples = nil
    local subscription, serr = client:subscribe(topic, {
        qos = 0,
        on_message = function(_, msg_topic, data, flags)
            if msg_topic ~= topic or data ~= payload or flags.qos ~= 0 then
                bad = bad + 1
            end
            if recording then
                batch_head = batch_head + 1
                local started = batch_starts[batch_head]
                if started then
                    batch_samples[#batch_samples + 1] = (now() - started) * 1e6
                end
            end
            received = received + 1
        end,
    })
    if not subscription then
        error("mq subscribe failed: " .. tostring(serr))
    end
    local acked = false
    local ack_err = nil
    local ok, perr = client:publish("bench/barrier", "z", {
        qos = 1,
        on_ack = function()
            acked = true
        end,
        on_error = function(_, err)
            ack_err = err
            acked = true
        end,
    })
    if not ok then
        error("mq subscribe barrier failed: " .. tostring(perr))
    end
    if not pump_until(function() return acked end, 10.0) then
        error("mq subscribe barrier timeout")
    end
    if ack_err then
        error("mq subscribe barrier error: " .. tostring(ack_err.code))
    end
    local function run_batch(count)
        local target = received + count
        local starts = {}
        batch_starts = starts
        batch_head = 0
        batch_samples = {}
        recording = true
        for i = 1, count do
            starts[i] = now()
            local pub_ok, pub_err = client:publish(topic, payload, { qos = 0 })
            if not pub_ok then
                error("mq delivery publish failed: " .. tostring(pub_err))
            end
        end
        if not pump_until(function() return received >= target end, 10.0) then
            error("mq delivery timeout received=" .. tostring(received) .. " target=" .. tostring(target))
        end
        recording = false
        if received ~= target then
            error("mq delivery mismatch received=" .. tostring(received) .. " target=" .. tostring(target))
        end
        if bad > 0 then
            error("mq delivery validation errors=" .. tostring(bad))
        end
        return batch_samples
    end
    local remaining = warmup
    while remaining > 0 do
        local count = math.min(window, remaining)
        run_batch(count)
        remaining = remaining - count
    end
    local samples = {}
    local ops = 0
    local timed_start = now()
    while ops < total do
        local count = math.min(window, total - ops)
        local batch_samples = run_batch(count)
        for i = 1, #batch_samples do
            samples[#samples + 1] = batch_samples[i]
        end
        ops = ops + count
    end
    local elapsed = now() - timed_start
    if #errors > 0 then
        error("mq client errors: " .. tostring(errors[1] and errors[1].code))
    end
    client:close()
    emit_result(name, ops, elapsed, samples, "bytes=" .. tostring(payload_size) .. " window=" .. tostring(window) .. " samples=op")
end

local passed = 0
local failed = 0

local function run_case(name, fn)
    local ok, err = pcall(fn)
    if ok then
        passed = passed + 1
    else
        failed = failed + 1
        print(string.format("FAIL name=%s error=%s", name, tostring(err)))
        io.stdout:flush()
    end
end

local started = now()

run_case("nats_publish_64", function()
    bench_nats_publish("nats_publish_64", 64, 256, 32768, 4096)
end)
run_case("nats_publish_4096", function()
    bench_nats_publish("nats_publish_4096", 4096, 64, 8192, 1024)
end)
run_case("nats_publish_65536", function()
    bench_nats_publish("nats_publish_65536", 65536, 16, 1024, 128)
end)
run_case("nats_request_64", function()
    bench_nats_request("nats_request_64", 64, 32, 4096, 512)
end)
run_case("nats_request_64_w1", function()
    bench_nats_request("nats_request_64_w1", 64, 1, 1024, 128)
end)
run_case("nats_fanout_64", function()
    bench_nats_fanout("nats_fanout_64", 64, 4, 64, 8192, 1024)
end)

run_case("redis_ping", function()
    bench_redis_cmd("redis_ping", "PING", 0, 1, 3000, 300)
end)
run_case("redis_set_64_d1", function()
    bench_redis_cmd("redis_set_64_d1", "SET", 64, 1, 2000, 200)
end)
run_case("redis_set_64_d16", function()
    bench_redis_cmd("redis_set_64_d16", "SET", 64, 16, 8192, 1024)
end)
run_case("redis_set_64_d32", function()
    bench_redis_cmd("redis_set_64_d32", "SET", 64, 32, 8192, 1024)
end)
run_case("redis_get_64_d1", function()
    bench_redis_cmd("redis_get_64_d1", "GET", 64, 1, 2000, 200)
end)
run_case("redis_get_64_d16", function()
    bench_redis_cmd("redis_get_64_d16", "GET", 64, 16, 8192, 1024)
end)
run_case("redis_get_64_d32", function()
    bench_redis_cmd("redis_get_64_d32", "GET", 64, 32, 8192, 1024)
end)
run_case("redis_pubsub_64", function()
    bench_redis_pubsub("redis_pubsub_64", 64, 32, 8192, 1024)
end)

run_case("mq_publish_qos0_64", function()
    bench_mq_publish_qos0("mq_publish_qos0_64", 64, 128, 32768, 4096)
end)
run_case("mq_publish_qos1_64", function()
    bench_mq_publish_qos1("mq_publish_qos1_64", 64, 64, 16384, 2048)
end)
run_case("mq_sub_deliver_64", function()
    bench_mq_sub_deliver("mq_sub_deliver_64", 64, 64, 16384, 2048)
end)

local total_elapsed = now() - started
print(string.format("BENCH_DONE passed=%d failed=%d total_ms=%.1f", passed, failed, total_elapsed * 1000.0))
io.stdout:flush()
if failed > 0 then
    os.exit(1)
end
