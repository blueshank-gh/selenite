local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    selenite.runtime()
    return predicate()
end

local function parse_worker_list()
    local text = os.getenv("SELENITE_IO_THREADS") or "0,1,2,4"
    local out = {}
    for item in string.gmatch(text, "([^,]+)") do
        local value = tonumber(item)
        if value ~= nil and value >= 0 then
            out[#out + 1] = math.floor(value)
        end
    end
    if #out == 0 then
        out = { 0, 1, 2, 4 }
    end
    return out
end

local function check_stats(stats, workers, label)
    assert(type(stats) == "table", label .. ": stats is not a table")
    assert(stats.io_workers == workers, label .. ": io_workers=" .. tostring(stats.io_workers) .. " expected=" .. tostring(workers))
    assert(type(stats.cpu_budget) == "number" and stats.cpu_budget >= 1, label .. ": cpu_budget missing")
    assert(type(stats.cpu_workers) == "number" and stats.cpu_workers >= 0, label .. ": cpu_workers missing")
    assert(type(stats.cpu_workers_requested) == "number" and stats.cpu_workers_requested >= 0,
        label .. ": cpu_workers_requested missing")
    assert(type(stats.cpu_force) == "boolean", label .. ": cpu_force missing")
    assert(type(stats.cpu_pool_submissions) == "number", label .. ": cpu_pool_submissions missing")
    assert(type(stats.cpu_inline_fallbacks) == "number", label .. ": cpu_inline_fallbacks missing")
    assert(type(stats.cpu_queue_waits) == "number", label .. ": cpu_queue_waits missing")
    assert(type(stats.cpu_cancellations) == "number", label .. ": cpu_cancellations missing")
    assert(type(stats.cpu_rejected_jobs) == "number", label .. ": cpu_rejected_jobs missing")
    assert(stats.capacity == 4096, label .. ": capacity changed")
    assert(stats.overflow == "drop", label .. ": overflow changed")
    assert(type(stats.queued) == "number" and type(stats.completions) == "number" and type(stats.dropped) == "number",
        label .. ": existing counters missing")
end

local function expect_invalid_io_threads(value, label)
    local configured, code = selenite.runtime.configure({ io_threads = value })
    assert(configured == nil and code == "invalid_argument", label .. ": expected invalid_argument, got " .. tostring(code))
end

local baseline = selenite.runtime.stats()
assert(type(baseline.cpu_budget) == "number" and baseline.cpu_budget >= 1, "baseline cpu_budget missing")
assert(baseline.io_workers == 1, "default io_workers should be 1, got " .. tostring(baseline.io_workers))
assert(baseline.cpu_workers == 0, "default cpu_workers should be 0, got " .. tostring(baseline.cpu_workers))
assert(baseline.max_events == 512 and baseline.max_tasks == 128,
    "default pump limits mismatch: max_events=" .. tostring(baseline.max_events)
    .. " max_tasks=" .. tostring(baseline.max_tasks))
print("runtime io default: workers=" .. tostring(baseline.io_workers) .. " cpu_budget=" .. tostring(baseline.cpu_budget))

local pump_configured = selenite.runtime.configure({ max_events = 256, max_tasks = 64 })
assert(pump_configured ~= nil, "configure pump limits returned nil")
assert(pump_configured.max_events == 256 and pump_configured.max_tasks == 64,
    "configured pump limits mismatch: max_events=" .. tostring(pump_configured.max_events)
    .. " max_tasks=" .. tostring(pump_configured.max_tasks))
local pump_override = selenite.runtime({ max_events = 8, max_tasks = 4 })
assert(pump_override.max_events == 256 and pump_override.max_tasks == 64,
    "per-call pump override changed configured defaults")
assert(selenite.runtime.stats().max_events == 256 and selenite.runtime.stats().max_tasks == 64,
    "runtime stats missing configured pump limits")
local invalid_max_events, invalid_max_events_code = selenite.runtime.configure({ max_events = 0 })
assert(invalid_max_events == nil and invalid_max_events_code == "invalid_argument", "invalid max_events accepted")
local invalid_max_tasks, invalid_max_tasks_code = selenite.runtime.configure({ max_tasks = 1.5 })
assert(invalid_max_tasks == nil and invalid_max_tasks_code == "invalid_argument", "invalid max_tasks accepted")
local restored_pump = selenite.runtime.configure({ max_events = 512, max_tasks = 128 })
assert(restored_pump ~= nil and restored_pump.max_events == 512 and restored_pump.max_tasks == 128,
    "restore pump limits failed")
print("runtime pump configure ok")

for _, workers in ipairs(parse_worker_list()) do
    local configured = selenite.runtime.configure({ io_threads = workers })
    assert(configured ~= nil, "configure io_threads=" .. tostring(workers) .. " returned nil")
    check_stats(configured, workers, "configure io_threads=" .. tostring(workers))
    check_stats(selenite.runtime.stats(), workers, "stats io_threads=" .. tostring(workers))

    expect_invalid_io_threads(-1, "negative")
    expect_invalid_io_threads(1.5, "fractional")
    expect_invalid_io_threads(65, "too large")
    expect_invalid_io_threads("bogus", "bad string")
    expect_invalid_io_threads(true, "boolean")
    check_stats(selenite.runtime.stats(), workers, "stats after invalid overrides")

    local auto_config = selenite.runtime.configure({ io_threads = "auto" })
    assert(auto_config ~= nil, "configure io_threads=auto returned nil")
    assert(type(auto_config.io_workers) == "number" and auto_config.io_workers >= 0, "auto io_workers invalid")
    assert(auto_config.io_workers <= auto_config.cpu_budget, "auto io_workers exceeds cpu_budget")
    if auto_config.cpu_budget <= 1 then
        assert(auto_config.io_workers == 0, "auto should use inline mode on one-core budget")
    elseif auto_config.cpu_budget <= 2 then
        assert(auto_config.io_workers == 1, "auto should use one worker on two-core budget")
    end
    check_stats(selenite.runtime.stats(), auto_config.io_workers, "stats after auto")

    local restored = selenite.runtime.configure({ io_threads = workers })
    assert(restored ~= nil, "restore io_threads=" .. tostring(workers) .. " returned nil")
    check_stats(restored, workers, "restored io_threads=" .. tostring(workers))
end

local handle = selenite.raw.tcp_connect("127.0.0.1", 1, {})
assert(handle ~= nil, "raw connect returned nil")
local busy, busy_code, busy_message = selenite.runtime.configure({ io_threads = 4 })
assert(busy == nil and busy_code == "busy" and type(busy_message) == "string" and #busy_message > 0,
    "io_threads resize with active handle should fail busy: " .. tostring(busy_code))
handle:close()
handle = nil
collectgarbage("collect")
collectgarbage("collect")
assert(pump_until(function() return selenite.runtime().handles == 0 end, 5.0), "active handle did not clear after close")
local after_close = selenite.runtime.configure({ io_threads = 4 })
assert(after_close ~= nil and after_close.io_workers == 4, "io_threads resize after close failed")
check_stats(selenite.runtime.stats(), 4, "stats after close resize")
print("runtime io configure ok")

local cpu_two = selenite.runtime.configure({ cpu_threads = 2 })
assert(cpu_two ~= nil, "configure cpu_threads=2 failed")
local expected_two = math.min(2, math.max(0, cpu_two.cpu_budget - cpu_two.io_workers - 1))
assert(cpu_two.cpu_workers == expected_two and cpu_two.cpu_workers_requested == 2,
    "cpu_threads=2 clamp mismatch: workers=" .. tostring(cpu_two.cpu_workers) .. " requested="
    .. tostring(cpu_two.cpu_workers_requested) .. " expected=" .. tostring(expected_two))
check_stats(selenite.runtime.stats(), 4, "stats after cpu_threads=2")
local cpu_forced = selenite.runtime.configure({ cpu_threads = 2, cpu_force = true })
assert(cpu_forced ~= nil and cpu_forced.cpu_workers == 2 and cpu_forced.cpu_force == true,
    "cpu_threads=2 with cpu_force should bypass clamp")
local cpu_unforced = selenite.runtime.configure({ cpu_force = false })
assert(cpu_unforced ~= nil and cpu_unforced.cpu_workers == expected_two and cpu_unforced.cpu_force == false,
    "cpu_force=false should reapply budget clamp")
local cpu_auto = selenite.runtime.configure({ cpu_threads = "auto" })
assert(cpu_auto ~= nil, "configure cpu_threads=auto returned nil")
local expected_auto_cpu = 0
if cpu_auto.cpu_budget >= 4 and cpu_auto.io_workers * 2 < cpu_auto.cpu_budget then
    expected_auto_cpu = math.min(4, math.floor(cpu_auto.cpu_budget / 2),
        cpu_auto.cpu_budget - cpu_auto.io_workers - 1)
end
assert(cpu_auto.cpu_workers == expected_auto_cpu,
    "auto cpu_workers=" .. tostring(cpu_auto.cpu_workers) .. " expected=" .. tostring(expected_auto_cpu))
local function expect_invalid_cpu_threads(value, label)
    local configured, code = selenite.runtime.configure({ cpu_threads = value })
    assert(configured == nil and code == "invalid_argument", label .. ": expected invalid_argument, got " .. tostring(code))
end
expect_invalid_cpu_threads(-1, "cpu negative")
expect_invalid_cpu_threads(1.5, "cpu fractional")
expect_invalid_cpu_threads(9, "cpu too large")
expect_invalid_cpu_threads("bogus", "cpu bad string")
expect_invalid_cpu_threads(true, "cpu boolean")
local cpu_off = selenite.runtime.configure({ cpu_threads = "off" })
assert(cpu_off ~= nil and cpu_off.cpu_workers == 0, "configure cpu_threads=off failed")
check_stats(selenite.runtime.stats(), 4, "stats after cpu_threads=off")
print("runtime cpu configure ok")
print("E2E_RUNTIME_IO_OK")
