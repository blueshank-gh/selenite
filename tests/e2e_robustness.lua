local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function perform(method, url, options)
    local request
    if method == "POST" then
        request = selenite.http.post(url, options)
    else
        request = selenite.http.get(url, options)
    end
    assert(request ~= nil, "request returned nil")
    local response, error = selenite.util.await(function()
        local value, err = request:await()
        return value, err
    end, 5.0)
    request:close()
    return response, error
end

local target_b = assert(selenite.http.serve("127.0.0.1", 0, {
    on_request = function(_, res)
        res:status(200)
        res:send("target-b")
    end,
}))
local port_b = target_b:port()

local server = assert(selenite.http.serve("127.0.0.1", 0, {
    on_request = function(req, res)
        if req.path == "/same" then
            res:redirect("/target")
        elseif req.path == "/target" then
            res:status(200)
            res:send("target-a")
        elseif req.path == "/cross" then
            res:redirect("http://127.0.0.1:" .. tostring(port_b) .. "/target", 307)
        elseif req.path == "/loop" then
            res:redirect("/loop", 307)
        else
            res:status(404)
            res:send("missing")
        end
    end,
}))
local base = "http://127.0.0.1:" .. tostring(server:port())

local same, same_error = perform("GET", base .. "/same", {
    follow_redirects = true,
    redirect_policy = "safe",
    max_redirects = 3,
})
assert(same ~= nil and same_error == nil, "same-host redirect failed")
assert(same.body == "target-a", "same-host redirect body: " .. tostring(same.body))
print("redirect same-host ok")

local cross_get, cross_get_error = perform("GET", base .. "/cross", {
    follow_redirects = true,
    redirect_policy = "safe",
})
assert(cross_get ~= nil and cross_get_error == nil, "cross-host GET redirect failed")
assert(cross_get.body == "target-b", "cross-host GET body: " .. tostring(cross_get.body))
print("redirect cross-host GET allowed")

local cross_post, cross_post_error = perform("POST", base .. "/cross", {
    follow_redirects = true,
    redirect_policy = "safe",
    body = "secret",
})
assert(cross_post == nil, "cross-host POST redirect should be refused")
assert(type(cross_post_error) == "table" and cross_post_error.code == "redirect_cross_host",
    "cross-host POST code: " .. tostring(cross_post_error and cross_post_error.code))
print("redirect cross-host POST refused")

local all_post, all_post_error = perform("POST", base .. "/cross", {
    follow_redirects = true,
    redirect_policy = "all",
    body = "secret",
})
assert(all_post ~= nil and all_post_error == nil, "redirect_policy=all did not follow")
assert(all_post.body == "target-b", "redirect_policy=all body: " .. tostring(all_post.body))
print("redirect policy all follows")

local looped, looped_error = perform("GET", base .. "/loop", {
    follow_redirects = true,
    redirect_policy = "safe",
    max_redirects = 2,
})
assert(looped == nil, "redirect loop should fail")
assert(type(looped_error) == "table" and looped_error.code == "too_many_redirects",
    "redirect loop code: " .. tostring(looped_error and looped_error.code))
print("redirect max count enforced")

local bad_request, bad_error = selenite.http.get(base .. "/target", { redirect_policy = "bogus" })
assert(bad_request == nil and bad_error == "invalid_argument", "invalid redirect policy accepted")
print("redirect policy validation ok")

local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
end

local cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local key_path = os.getenv("SELENITE_TEST_TLS_KEY")
local cert = cert_path and cert_path ~= "" and read_pem(cert_path) or nil
local key = key_path and key_path ~= "" and read_pem(key_path) or nil
if cert and key and cert ~= "" and key ~= "" then
    local tls, tls_error = selenite.http.serve("127.0.0.1", 0, {
        tls = true,
    cert_pem = cert,
    key_pem = key,
        on_request = function(_, res)
            res:redirect("http://127.0.0.1:" .. tostring(port_b) .. "/target", 302)
        end,
    })
    if tls ~= nil then
        local tls_base = "https://127.0.0.1:" .. tostring(tls:port())
        local downgraded, downgrade_error = perform("GET", tls_base .. "/", {
            follow_redirects = true,
            redirect_policy = "safe",
            verify_tls = false,
        })
        assert(downgraded == nil, "https to http downgrade should be refused")
        assert(type(downgrade_error) == "table" and downgrade_error.code == "redirect_downgrade",
            "downgrade code: " .. tostring(downgrade_error and downgrade_error.code))
        tls:close()
        print("redirect downgrade refused")
    else
        assert(tls_error == "tls_unavailable", "tls server error: " .. tostring(tls_error))
        print("redirect downgrade skipped: tls unavailable")
    end
else
    print("redirect downgrade skipped: no fixture path")
end

server:close()
target_b:close()
pump_until(function() return false end, 0.1)

local function bind_listener(base_port)
    for offset = 0, 30 do
        local state = { failed = false }
        local port = base_port + offset
        local listener = assert(selenite.raw.tcp_listen("127.0.0.1", port, {
            on_accept = function(_, socket)
                state.accepted = socket
            end,
            on_error = function(_, err)
                if err ~= nil and err.code == "bind_error" then
                    state.failed = true
                end
            end,
        }))
        local deadline = selenite.util.now() + 0.05
        while selenite.util.now() < deadline and not state.failed do
            selenite.runtime()
            selenite.util.sleep(0.002)
        end
        selenite.runtime()
        if not state.failed then
            return listener, port, state
        end
        listener:close()
        selenite.runtime()
        selenite.util.sleep(0.002)
    end
    error("could not bind tcp listener at base port " .. tostring(base_port))
end

local function overflow_case(mode, capacity, port)
    local connected = false
    local events = 0
    local connect_error = nil
    local listener, bound_port, state = bind_listener(port)
    local client = assert(selenite.raw.tcp_connect("127.0.0.1", bound_port, {
        on_connect = function()
            connected = true
        end,
        on_data = function()
            events = events + 1
        end,
        on_error = function(_, err)
            connect_error = err
        end,
    }))
    assert(pump_until(function() return connected and state.accepted ~= nil end, 5.0),
        "raw pair did not connect: " .. tostring(connect_error and connect_error.code))
    local accepted = state.accepted

    local configured = selenite.runtime.configure({ capacity = capacity, overflow = mode })
    assert(configured ~= nil, "runtime configure returned nil")
    assert(configured.capacity == capacity, "runtime capacity: " .. tostring(configured.capacity))
    assert(configured.overflow == mode, "runtime overflow: " .. tostring(configured.overflow))
    local before = selenite.runtime.stats()

    for _ = 1, 400 do
        assert(accepted:send(string.rep("z", 1024)) == true, "raw send failed")
    end
    selenite.util.sleep(0.35)

    local stats = selenite.runtime.stats()
    assert(stats.queued <= capacity, "queue exceeded capacity: " .. tostring(stats.queued))
    assert(stats.dropped > before.dropped, "dropped counter did not advance")
    if mode == "error" then
        assert(stats.last_error == "queue_full", "error mode did not report queue_full")
    end

    client:close()
    listener:close()
    accepted:close()
    pump_until(function() return false end, 0.2)
    return stats
end

local dropped = overflow_case("drop", 2, 47970)
assert(dropped.dropped > 0, "drop mode did not count drops")
print("runtime overflow drop ok: dropped " .. tostring(dropped.dropped))

local errored = overflow_case("error", 2, 47971)
assert(errored.last_error == "queue_full", "error mode last_error missing")
print("runtime overflow error ok: dropped " .. tostring(errored.dropped))

local bad_capacity, bad_capacity_error = selenite.runtime.configure({ capacity = 0 })
assert(bad_capacity == nil and bad_capacity_error == "invalid_argument", "invalid capacity accepted")
local bad_overflow, bad_overflow_error = selenite.runtime.configure({ overflow = "sideways" })
assert(bad_overflow == nil and bad_overflow_error == "invalid_argument", "invalid overflow accepted")
local restored = selenite.runtime.configure({ capacity = 4096, overflow = "drop" })
assert(restored ~= nil and restored.capacity == 4096 and restored.overflow == "drop", "runtime restore failed")
print("runtime configure validation ok")

print("E2E_ROBUSTNESS_OK")
