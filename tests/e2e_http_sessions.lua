local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function sleep_runtime(seconds)
    local deadline = selenite.util.now() + seconds
    while selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.01)
    end
    selenite.runtime()
end

local runtime_errors = {}
selenite.runtime.on_error(function(err)
    runtime_errors[#runtime_errors + 1] = {
        source = tostring(err.source),
        message = tostring(err.message),
    }
end)

local function find_error(source, fragment)
    for _, entry in ipairs(runtime_errors) do
        if entry.source == source and entry.message:find(fragment, 1, true) ~= nil then
            return true
        end
    end
    return false
end

local function http_request(method, url, options, timeout)
    local opts = {}
    if options then
        for key, value in pairs(options) do
            opts[key] = value
        end
    end
    opts.method = method
    local result = {}
    local request = selenite.http(url, function(response, err)
        result.response = response
        result.error = err
    end, opts)
    assert(request ~= nil, "request returned nil: " .. method .. " " .. url)
    assert(pump_until(function()
        return result.response ~= nil or result.error ~= nil
    end, timeout or 5.0), "request timed out: " .. method .. " " .. url)
    request:close()
    return result.response, result.error
end

local function cookie_value(response, name)
    local header = response.headers["set-cookie"] or ""
    local pair = header:match("^([^;]+)")
    if not pair then
        return nil, header
    end
    local cookie_name, cookie_val = pair:match("^([^=]+)=(.*)$")
    if cookie_name ~= name then
        return nil, header
    end
    return cookie_val, header
end

local function session_cookie_header(name, value, extra)
    local header = name .. "=" .. value
    if extra then
        header = header .. "; " .. extra
    end
    return header
end

if selenite.sodium == nil then
    local middleware, err = selenite.http.sessions({ secret = "sodium-off-secret" })
    assert(middleware == nil, "sessions middleware should be nil without sodium")
    assert(err == "sodium_unavailable", "sessions error should be sodium_unavailable: " .. tostring(err))
    print("sessions sodium unavailable behavior ok")
    print("E2E_HTTP_SESSIONS_OK")
    return
end

do
    local middleware, err = selenite.http.sessions("bad")
    assert(middleware == nil and err == "invalid_argument", "sessions rejects non-table options")
    middleware, err = selenite.http.sessions({ secret = "" })
    assert(middleware == nil and err == "invalid_argument", "sessions rejects empty secret")
    local leaked_secret = "session-secret-do-not-leak"
    middleware, err = selenite.http.sessions({
        secret = leaked_secret,
        cookie = { name = "bad name" },
    })
    assert(middleware == nil and err == "invalid_argument", "sessions rejects invalid cookie name")
    assert(tostring(err):find(leaked_secret, 1, true) == nil, "invalid options leaked secret")
    middleware, err = selenite.http.sessions({
        secret = "secret",
        store = { get = function() end },
    })
    assert(middleware == nil and err == "invalid_argument", "sessions rejects incomplete store")
    middleware, err = selenite.http.sessions({
        secret = "secret",
        idle_timeout_ms = -1,
    })
    assert(middleware == nil and err == "invalid_argument", "sessions rejects negative idle timeout")
    print("session option validation ok")
end

local main = assert(selenite.http.serve({ port = 0 }))
local sessions = assert(selenite.http.sessions({
    secret = "test-session-secret",
    idle_timeout_ms = 60000,
    absolute_timeout_ms = 120000,
    cookie = {
        name = "sid",
        path = "/",
        domain = "localhost",
        http_only = true,
        same_site = "strict",
        max_age = 3600,
    },
}))
assert(main:use(sessions) == main, "server use sessions returned server")

main:get("/secure", function(req, res)
    res:send(req.secure and "true" or "false")
end)

main:get("/create", function(req, res)
    req.session.user = "alice"
    req.session.count = 1
    res:json(req.session)
end)

main:get("/me", function(req, res)
    res:json({
        user = req.session.user,
        count = req.session.count,
        rotated = req.session.rotated,
        cookie_present = req.cookies.sid ~= nil,
        other = req.cookies.other,
        secure = req.secure,
    })
end)

main:get("/update", function(req, res)
    req.session.count = (req.session.count or 0) + 1
    req.session.user = "bob"
    res:send("updated")
end)

main:get("/rotate", function(req, res)
    local old_user = req.session.user
    local ok, rotate_err = req.session:rotate()
    assert(ok == true, "rotate failed: " .. tostring(rotate_err))
    req.session.rotated = true
    res:send("rotated:" .. tostring(old_user))
end)

main:get("/rotate-replace", function(req, res)
    local ok, rotate_err = req.session:rotate({ user = "carol" })
    if not ok then
        res:status(500)
        res:send(tostring(rotate_err and rotate_err.code))
        return
    end
    res:send("replaced:" .. tostring(req.session.user))
end)

main:get("/rotate-bad", function(req, res)
    local ok, rotate_err = req.session:rotate({ bad = function() end })
    assert(ok == nil, "rotate should reject function data")
    assert(type(rotate_err) == "table" and rotate_err.code == "invalid_session_data", "rotate bad error code")
    res:send("rotate-bad")
end)

main:get("/destroy", function(req, res)
    local ok = req.session:destroy()
    assert(ok == true, "destroy failed")
    res:send("destroyed")
end)

main:get("/invalid", function(req, res)
    req.session.user = "should-not-persist"
    req.session.bad = function() end
    res:send("invalid")
end)

main:get("/tag", function(req, res)
    req.session.tag = req.query.tag
    res:send("tag:" .. tostring(req.query.tag))
end)

local main_url = "http://127.0.0.1:" .. tostring(main:port())

local create_response = assert(http_request("GET", main_url .. "/create"))
assert(create_response.status == 200, "create status")
local created = selenite.codecs.json.decode(create_response.body)
assert(created.user == "alice" and created.count == 1, "create json body")
local sid_value, set_cookie = cookie_value(create_response, "sid")
assert(sid_value ~= nil and #sid_value > 0, "create did not set sid cookie")
assert(set_cookie:find("Path=/", 1, true) ~= nil, "cookie path")
assert(set_cookie:find("Domain=localhost", 1, true) ~= nil, "cookie domain")
assert(set_cookie:find("HttpOnly", 1, true) ~= nil, "cookie HttpOnly")
assert(set_cookie:find("SameSite=Strict", 1, true) ~= nil, "cookie SameSite")
assert(set_cookie:find("Max-Age=3600", 1, true) ~= nil, "cookie Max-Age")
assert(set_cookie:find("Secure", 1, true) == nil, "plaintext cookie should not be Secure")
assert(#sid_value == 208, "session cookie token length: " .. tostring(#sid_value))

local me_response = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", sid_value, "other=1") },
}))
local me = selenite.codecs.json.decode(me_response.body)
assert(me.user == "alice" and me.count == 1, "session read")
assert(me.cookie_present == true and me.other == "1", "req.cookies preserved")
assert(me.secure == false, "plaintext req.secure should be false")

local update_response = assert(http_request("GET", main_url .. "/update", {
    headers = { cookie = session_cookie_header("sid", sid_value) },
}))
assert(update_response.status == 200 and update_response.body == "updated", "session update status")
local update_cookie = cookie_value(update_response, "sid")
assert(update_cookie ~= nil and update_cookie ~= sid_value, "update should refresh cookie nonce")
me_response = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", update_cookie) },
}))
me = selenite.codecs.json.decode(me_response.body)
assert(me.user == "bob" and me.count == 2, "session update persisted")
print("session create read update and cookie flags ok")

local rotate_response = assert(http_request("GET", main_url .. "/rotate", {
    headers = { cookie = session_cookie_header("sid", update_cookie) },
}))
assert(rotate_response.status == 200 and rotate_response.body == "rotated:bob", "rotate response")
local rotated_cookie = cookie_value(rotate_response, "sid")
assert(rotated_cookie ~= nil and rotated_cookie ~= update_cookie, "rotate cookie changed")
local rotated_me = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", rotated_cookie) },
}))
local rotated_data = selenite.codecs.json.decode(rotated_me.body)
assert(rotated_data.user == "bob" and rotated_data.rotated == true, "rotate preserved data")
local old_cookie_me = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", update_cookie) },
}))
local old_cookie_data = selenite.codecs.json.decode(old_cookie_me.body)
assert(old_cookie_data.user == nil and old_cookie_data.count == nil, "old rotated cookie rejected")
local replace_response = assert(http_request("GET", main_url .. "/rotate-replace", {
    headers = { cookie = session_cookie_header("sid", rotated_cookie) },
}))
assert(replace_response.status == 200 and replace_response.body == "replaced:carol", "rotate replace body")
local replaced_cookie = cookie_value(replace_response, "sid")
local replaced_me = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", replaced_cookie) },
}))
local replaced_data = selenite.codecs.json.decode(replaced_me.body)
assert(replaced_data.user == "carol" and replaced_data.count == nil, "rotate replace data")
print("session rotate and regenerate ok")

local destroy_response = assert(http_request("GET", main_url .. "/destroy", {
    headers = { cookie = session_cookie_header("sid", replaced_cookie) },
}))
assert(destroy_response.status == 200 and destroy_response.body == "destroyed", "destroy response")
local clear_cookie, clear_header = cookie_value(destroy_response, "sid")
assert(clear_cookie == "", "destroy should clear cookie value")
assert(clear_header:find("Max-Age=0", 1, true) ~= nil, "destroy Max-Age=0")
assert(clear_header:find("Path=/", 1, true) ~= nil, "destroy path flag")
assert(clear_header:find("HttpOnly", 1, true) ~= nil, "destroy HttpOnly flag")
local destroyed_me = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", replaced_cookie) },
}))
local destroyed_data = selenite.codecs.json.decode(destroyed_me.body)
assert(destroyed_data.user == nil, "destroyed session should not be restored")
print("session destroy ok")

local tampered = sid_value:sub(1, -2) .. (sid_value:sub(-1) == "0" and "1" or "0")
local tamper_response = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", tampered) },
}))
assert(tamper_response.status == 200, "tampered cookie request status")
local tamper_data = selenite.codecs.json.decode(tamper_response.body)
assert(tamper_data.user == nil, "tampered cookie should be fresh session")
local fresh_cookie = cookie_value(tamper_response, "sid")
assert(fresh_cookie ~= nil and fresh_cookie ~= tampered, "tampered cookie replaced")
local unknown_response = assert(http_request("GET", main_url .. "/me", {
    headers = { cookie = session_cookie_header("sid", update_cookie) },
}))
assert(selenite.codecs.json.decode(unknown_response.body).user == nil, "unknown session id fresh")
print("session tamper and unknown cookie rejection ok")

local invalid_response = assert(http_request("GET", main_url .. "/invalid", {
    headers = { cookie = session_cookie_header("sid", replaced_cookie) },
}))
assert(invalid_response.status == 200 and invalid_response.body == "invalid", "invalid data response")
assert(find_error("http session", "JSON-serializable"), "invalid session data error not reported")
local bad_rotate_response = assert(http_request("GET", main_url .. "/rotate-bad", {
    headers = { cookie = session_cookie_header("sid", fresh_cookie) },
}))
assert(bad_rotate_response.status == 200 and bad_rotate_response.body == "rotate-bad", "rotate bad response")
assert(find_error("http session", "JSON-serializable"), "rotate invalid data error missing")
print("session JSON validation ok")

do
    local concurrent_results = {}
    local callbacks = {}
    local concurrent_requests = {}
    for _, tag in ipairs({ "one", "two" }) do
        local request = selenite.http.get(main_url .. "/tag?tag=" .. tag, function(response, err)
            callbacks[#callbacks + 1] = true
            concurrent_results[tag] = { response = response, error = err }
        end, {
            headers = { cookie = session_cookie_header("sid", fresh_cookie) },
        })
        assert(request ~= nil, "concurrent request nil")
        concurrent_requests[#concurrent_requests + 1] = request
    end
    assert(pump_until(function()
        return callbacks[1] ~= nil and callbacks[2] ~= nil
    end, 5.0), "concurrent requests timed out")
    selenite.runtime()
    assert(concurrent_results.one.response and concurrent_results.one.response.status == 200, "concurrent one")
    assert(concurrent_results.two.response and concurrent_results.two.response.status == 200, "concurrent two")
    print("session concurrent requests ok")
end

local idle_server = assert(selenite.http.serve({ port = 0 }))
assert(idle_server:use(assert(selenite.http.sessions({
    secret = "idle-secret",
    idle_timeout_ms = 200,
    absolute_timeout_ms = 5000,
}))))
idle_server:get("/set", function(req, res)
    req.session.user = "idle-user"
    res:send("set")
end)
idle_server:get("/get", function(req, res)
    res:send(tostring(req.session.user or "none"))
end)
local idle_url = "http://127.0.0.1:" .. tostring(idle_server:port())

local idle_set = assert(http_request("GET", idle_url .. "/set"))
local idle_cookie = assert(cookie_value(idle_set, "sid"))
sleep_runtime(0.12)
local idle_keep = assert(http_request("GET", idle_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", idle_cookie) },
}))
assert(idle_keep.body == "idle-user", "idle session should remain valid before timeout")
sleep_runtime(0.12)
local idle_sliding = assert(http_request("GET", idle_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", idle_cookie) },
}))
assert(idle_sliding.body == "idle-user", "idle session sliding refresh failed")
sleep_runtime(0.28)
local idle_expired = assert(http_request("GET", idle_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", idle_cookie) },
}))
assert(idle_expired.body == "none", "idle session should expire")
assert(cookie_value(idle_expired, "sid") ~= idle_cookie, "expired session should issue fresh cookie")
print("session idle expiry ok")

local absolute_server = assert(selenite.http.serve({ port = 0 }))
assert(absolute_server:use(assert(selenite.http.sessions({
    secret = "absolute-secret",
    idle_timeout_ms = 5000,
    absolute_timeout_ms = 250,
}))))
absolute_server:get("/set", function(req, res)
    req.session.user = "absolute-user"
    res:send("set")
end)
absolute_server:get("/get", function(req, res)
    res:send(tostring(req.session.user or "none"))
end)
local absolute_url = "http://127.0.0.1:" .. tostring(absolute_server:port())
local absolute_set = assert(http_request("GET", absolute_url .. "/set"))
local absolute_cookie = assert(cookie_value(absolute_set, "sid"))
sleep_runtime(0.12)
local absolute_keep = assert(http_request("GET", absolute_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", absolute_cookie) },
}))
assert(absolute_keep.body == "absolute-user", "absolute session valid before timeout")
sleep_runtime(0.18)
local absolute_expired = assert(http_request("GET", absolute_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", absolute_cookie) },
}))
assert(absolute_expired.body == "none", "absolute session should expire despite activity")
print("session absolute expiry ok")

local cap_server = assert(selenite.http.serve({ port = 0 }))
assert(cap_server:use(assert(selenite.http.sessions({
    secret = "cap-secret",
    max_entries = 2,
    idle_timeout_ms = 60000,
    absolute_timeout_ms = 120000,
}))))
cap_server:get("/set/:name", function(req, res)
    req.session.name = req.params.name
    res:send(req.params.name)
end)
cap_server:get("/get", function(req, res)
    res:send(tostring(req.session.name or "none"))
end)
local cap_url = "http://127.0.0.1:" .. tostring(cap_server:port())
local cap_a = assert(cookie_value(assert(http_request("GET", cap_url .. "/set/a")), "sid"))
local cap_b = assert(cookie_value(assert(http_request("GET", cap_url .. "/set/b")), "sid"))
local cap_c = assert(cookie_value(assert(http_request("GET", cap_url .. "/set/c")), "sid"))
local cap_b_get = assert(http_request("GET", cap_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", cap_b) },
}))
assert(cap_b_get.body == "b", "cap store kept second session")
local cap_c_get = assert(http_request("GET", cap_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", cap_c) },
}))
assert(cap_c_get.body == "c", "cap store kept newest session")
local cap_a_get = assert(http_request("GET", cap_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", cap_a) },
}))
assert(cap_a_get.body == "none", "cap store should evict oldest session")
print("session memory store cap eviction ok")

local cleanup_server = assert(selenite.http.serve({ port = 0 }))
assert(cleanup_server:use(assert(selenite.http.sessions({
    secret = "cleanup-secret",
    capacity = 2,
    idle_timeout_ms = 120,
    absolute_timeout_ms = 5000,
}))))
cleanup_server:get("/set/:name", function(req, res)
    req.session.name = req.params.name
    res:send(req.params.name)
end)
cleanup_server:get("/get", function(req, res)
    res:send(tostring(req.session.name or "none"))
end)
local cleanup_url = "http://127.0.0.1:" .. tostring(cleanup_server:port())
local cleanup_a = assert(cookie_value(assert(http_request("GET", cleanup_url .. "/set/a")), "sid"))
sleep_runtime(0.18)
local cleanup_b = assert(cookie_value(assert(http_request("GET", cleanup_url .. "/set/b")), "sid"))
local cleanup_c = assert(cookie_value(assert(http_request("GET", cleanup_url .. "/set/c")), "sid"))
local cleanup_b_get = assert(http_request("GET", cleanup_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", cleanup_b) },
}))
assert(cleanup_b_get.body == "b", "expired entry cleanup should prevent eviction of b")
local cleanup_c_get = assert(http_request("GET", cleanup_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", cleanup_c) },
}))
assert(cleanup_c_get.body == "c", "expired entry cleanup should keep c")
local cleanup_a_get = assert(http_request("GET", cleanup_url .. "/get", {
    headers = { cookie = session_cookie_header("sid", cleanup_a) },
}))
assert(cleanup_a_get.body == "none", "expired session should be gone")
print("session memory store expiry cleanup ok")

do
    local sync_state = {
        records = {},
        gets = 0,
        sets = 0,
        destroys = 0,
        last_record = nil,
    }
    local sync_store = {
        get = function(id)
            sync_state.gets = sync_state.gets + 1
            return sync_state.records[id]
        end,
        set = function(id, record)
            sync_state.sets = sync_state.sets + 1
            sync_state.last_record = record
            sync_state.records[id] = record
        end,
        destroy = function(id)
            sync_state.destroys = sync_state.destroys + 1
            sync_state.records[id] = nil
        end,
    }
    local sync_server = assert(selenite.http.serve({ port = 0 }))
    assert(sync_server:use(assert(selenite.http.sessions({
        secret = "sync-store-secret",
        idle_timeout_ms = 60000,
        absolute_timeout_ms = 120000,
        store = sync_store,
    }))))
    sync_server:get("/set", function(req, res)
        req.session.user = "sync-user"
        res:send("set")
    end)
    sync_server:get("/get", function(req, res)
        res:send(tostring(req.session.user or "none"))
    end)
    sync_server:get("/rotate", function(req, res)
        assert(req.session:rotate() == true, "sync rotate failed")
        res:send("rotate")
    end)
    sync_server:get("/destroy", function(req, res)
        req.session:destroy()
        res:send("destroy")
    end)
    local sync_url = "http://127.0.0.1:" .. tostring(sync_server:port())
    local sync_set = assert(http_request("GET", sync_url .. "/set"))
    local sync_cookie = assert(cookie_value(sync_set, "sid"))
    assert(sync_state.sets >= 1, "sync store set not called")
    local record = sync_state.last_record
    assert(type(record) == "table" and type(record.data) == "table", "sync store record data shape")
    assert(record.data.user == "sync-user", "sync store record data")
    assert(type(record.created_at) == "number" and type(record.last_seen_at) == "number", "sync store timestamps")
    assert(type(record.expires_at) == "number" and type(record.idle_expires_at) == "number", "sync store expiry fields")
    local sync_get = assert(http_request("GET", sync_url .. "/get", {
        headers = { cookie = session_cookie_header("sid", sync_cookie) },
    }))
    assert(sync_get.body == "sync-user", "sync store persisted data")
    assert(sync_state.gets >= 1, "sync store get not called")
    local before_rotate_destroys = sync_state.destroys
    local sync_rotate = assert(http_request("GET", sync_url .. "/rotate", {
        headers = { cookie = session_cookie_header("sid", sync_cookie) },
    }))
    local rotated_cookie = assert(cookie_value(sync_rotate, "sid"))
    assert(sync_state.destroys > before_rotate_destroys, "sync store rotate did not destroy old")
    local before_destroy = sync_state.destroys
    assert(http_request("GET", sync_url .. "/destroy", {
        headers = { cookie = session_cookie_header("sid", rotated_cookie) },
    }))
    assert(sync_state.destroys > before_destroy, "sync store destroy not called")
    local remaining = 0
    for _ in pairs(sync_state.records) do
        remaining = remaining + 1
    end
    assert(remaining == 0, "sync store record not removed on destroy")
    sync_server:close()
    print("session custom synchronous store ok")
end

do
    local alias_state = { records = {}, get = 0, save = 0, destroy = 0 }
    local alias_store = {
        load = function(id)
            alias_state.get = alias_state.get + 1
            return alias_state.records[id]
        end,
        save = function(id, record)
            alias_state.save = alias_state.save + 1
            alias_state.records[id] = record
        end,
        destroy = function(id)
            alias_state.destroy = alias_state.destroy + 1
            alias_state.records[id] = nil
        end,
    }
    local alias_server = assert(selenite.http.serve({ port = 0 }))
    assert(alias_server:use(assert(selenite.http.sessions({
        secret = "alias-store-secret",
        store = alias_store,
    }))))
    alias_server:get("/set", function(req, res)
        req.session.user = "alias-user"
        res:send("set")
    end)
    alias_server:get("/get", function(req, res)
        res:send(tostring(req.session.user or "none"))
    end)
    local alias_url = "http://127.0.0.1:" .. tostring(alias_server:port())
    local alias_set = assert(http_request("GET", alias_url .. "/set"))
    local alias_cookie = assert(cookie_value(alias_set, "sid"))
    local alias_get = assert(http_request("GET", alias_url .. "/get", {
        headers = { cookie = session_cookie_header("sid", alias_cookie) },
    }))
    assert(alias_get.body == "alias-user", "alias store persisted data")
    assert(alias_state.get >= 1 and alias_state.save >= 1, "alias store load/save calls")
    alias_server:close()
    print("session custom store load save aliases ok")
end

do
    local async_state = {
        records = {},
        gets = 0,
        sets = 0,
        destroys = 0,
        set_finished = false,
        get_finished = false,
        destroy_finished = false,
    }
    local async_store = {
        get = function(id)
            async_state.gets = async_state.gets + 1
            return selenite.util.promise(function()
                selenite.util.sleep(0.02)
                async_state.get_finished = true
                return async_state.records[id]
            end)
        end,
        set = function(id, record)
            async_state.sets = async_state.sets + 1
            return selenite.util.promise(function()
                selenite.util.sleep(0.02)
                async_state.records[id] = record
                async_state.set_finished = true
                return true
            end)
        end,
        destroy = function(id)
            async_state.destroys = async_state.destroys + 1
            return selenite.util.promise(function()
                selenite.util.sleep(0.01)
                async_state.records[id] = nil
                async_state.destroy_finished = true
                return true
            end)
        end,
    }
    local async_server = assert(selenite.http.serve({ port = 0 }))
    assert(async_server:use(assert(selenite.http.sessions({
        secret = "async-store-secret",
        store = async_store,
    }))))
    async_server:get("/set", function(req, res)
        req.session.user = "async-user"
        res:send("set")
    end)
    async_server:get("/get", function(req, res)
        res:send(tostring(req.session.user or "none"))
    end)
    async_server:get("/rotate", function(req, res)
        assert(req.session:rotate() == true, "async rotate failed")
        res:send("rotate")
    end)
    async_server:get("/destroy", function(req, res)
        req.session:destroy()
        res:send("destroy")
    end)
    local async_url = "http://127.0.0.1:" .. tostring(async_server:port())
    local async_set = assert(http_request("GET", async_url .. "/set"))
    assert(async_state.set_finished, "async store set was not awaited before response")
    local async_cookie = assert(cookie_value(async_set, "sid"))
    async_state.get_finished = false
    local async_get = assert(http_request("GET", async_url .. "/get", {
        headers = { cookie = session_cookie_header("sid", async_cookie) },
    }))
    assert(async_get.body == "async-user", "async store persisted data")
    assert(async_state.get_finished, "async store get was not awaited")
    async_state.set_finished = false
    local async_rotate = assert(http_request("GET", async_url .. "/rotate", {
        headers = { cookie = session_cookie_header("sid", async_cookie) },
    }))
    local async_rotated_cookie = assert(cookie_value(async_rotate, "sid"))
    assert(async_state.destroy_finished, "async store rotate destroy was not awaited")
    async_state.destroy_finished = false
    assert(http_request("GET", async_url .. "/destroy", {
        headers = { cookie = session_cookie_header("sid", async_rotated_cookie) },
    }))
    assert(async_state.destroy_finished, "async store destroy was not awaited")
    async_server:close()
    print("session custom asynchronous promise store ok")
end

do
    local pending_state = { gets = 0, created = false }
    local pending_store = {
        get = function(id)
            pending_state.gets = pending_state.gets + 1
            pending_state.created = true
            return {
                await = function()
                    coroutine.yield(function() end)
                end,
            }
        end,
        set = function(id, record)
            return true
        end,
        destroy = function(id)
            return true
        end,
    }
    local bootstrap = assert(selenite.http.serve({ port = 0 }))
    assert(bootstrap:use(assert(selenite.http.sessions({ secret = "suspended-secret" }))))
    bootstrap:get("/set", function(req, res)
        req.session.user = "bootstrap"
        res:send("set")
    end)
    local bootstrap_url = "http://127.0.0.1:" .. tostring(bootstrap:port())
    local bootstrap_cookie = assert(cookie_value(assert(http_request("GET", bootstrap_url .. "/set")), "sid"))
    bootstrap:close()

    local suspended_server = assert(selenite.http.serve({ port = 0 }))
    assert(suspended_server:use(assert(selenite.http.sessions({
        secret = "suspended-secret",
        store = pending_store,
    }))))

    local disconnect_socket = assert(selenite.raw.tcp_connect("127.0.0.1", suspended_server:port(), {
        on_connect = function(self)
            self:send("GET /never HTTP/1.1\r\nHost: x\r\nCookie: sid=" .. bootstrap_cookie .. "\r\n\r\n")
        end,
    }))
    assert(pump_until(function() return pending_state.gets >= 1 end, 2.0), "pending store get not reached")
    disconnect_socket:close()
    sleep_runtime(0.1)

    local pending_request = selenite.http.get("http://127.0.0.1:" .. tostring(suspended_server:port()) .. "/never", function()
    end, {
        headers = { cookie = "sid=" .. bootstrap_cookie },
    })
    assert(pending_request ~= nil, "pending request nil")
    assert(pump_until(function() return pending_state.gets >= 2 end, 2.0), "pending store get not reached for request")
    assert(suspended_server:close() == true, "suspended server close returned false")
    sleep_runtime(0.1)
    pending_request:close()
    local timeout_server = assert(selenite.http.serve({ port = 0, handler_timeout_ms = 100 }))
    assert(timeout_server:use(assert(selenite.http.sessions({
        secret = "suspended-secret",
        store = pending_store,
    }))))
    local timeout_response = assert(http_request("GET",
        "http://127.0.0.1:" .. tostring(timeout_server:port()) .. "/never", {
            headers = { cookie = "sid=" .. bootstrap_cookie },
        }, 3.0))
    assert(timeout_response.status == 504, "session store await timeout status: " .. tostring(timeout_response.status) .. " body: " .. tostring(timeout_response.body))
    timeout_server:close()
    print("session client disconnect, shutdown, and timeout during awaited store ok")
end

do
local function read_pem(path)
    local file = assert(io.open(path, "rb"))
    local data = file:read("*a")
    file:close()
    return data
end

local tls_cert_path = os.getenv("SELENITE_TEST_TLS_CERT")
local tls_key_path = os.getenv("SELENITE_TEST_TLS_KEY")
local tls_cert = tls_cert_path and tls_cert_path ~= "" and read_pem(tls_cert_path) or nil
local tls_key = tls_key_path and tls_key_path ~= "" and read_pem(tls_key_path) or nil
    if not tls_cert or tls_cert == "" or not tls_key or tls_key == "" then
        print("session TLS secure default skipped: no fixture path")
    else
        local tls_server, tls_error = selenite.http.serve("127.0.0.1", 0, {
            tls = true,
    cert_pem = tls_cert,
    key_pem = tls_key,
        })
        if not tls_server then
            print("session TLS secure default skipped: " .. tostring(tls_error))
        else
            assert(tls_server:use(assert(selenite.http.sessions({
                secret = "tls-session-secret",
            }))))
            tls_server:get("/secure", function(req, res)
                req.session.user = "tls-user"
                res:send(req.secure and "secure" or "insecure")
            end)
            tls_server:get("/me", function(req, res)
                res:send(tostring(req.session.user or "none") .. ":" .. (req.secure and "secure" or "insecure"))
            end)
            local tls_url = "https://127.0.0.1:" .. tostring(tls_server:port())
            local tls_response, tls_request_error = http_request("GET", tls_url .. "/secure", {
                verify_tls = false,
                http_version = "1.1",
            })
            if not tls_response then
                print("session TLS secure default skipped: " .. tostring(tls_request_error and tls_request_error.code))
            else
                assert(tls_response.status == 200 and tls_response.body == "secure", "TLS req.secure should be true")
                local tls_cookie, tls_header = cookie_value(tls_response, "sid")
                assert(tls_cookie ~= nil, "TLS session cookie missing")
                assert(tls_header:find("Secure", 1, true) ~= nil, "TLS session cookie should be Secure: " .. tls_header)
                local tls_me = assert(http_request("GET", tls_url .. "/me", {
                    verify_tls = false,
                    http_version = "1.1",
                    headers = { cookie = session_cookie_header("sid", tls_cookie) },
                }))
                assert(tls_me.body == "tls-user:secure", "TLS session persistence")
                local h2_response, h2_error = http_request("GET", tls_url .. "/secure", {
                    verify_tls = false,
                    http_version = "2",
                })
                if h2_response then
                    assert(h2_response.status == 200 and h2_response.body == "secure", "HTTP/2 TLS req.secure should be true")
                    local h2_cookie, h2_header = cookie_value(h2_response, "sid")
                    assert(h2_cookie ~= nil and h2_header:find("Secure", 1, true) ~= nil,
                        "HTTP/2 TLS session cookie should be Secure: " .. tostring(h2_header))
                    print("session TLS secure default H1 and H2 ok")
                else
                    print("session TLS HTTP/2 secure default skipped: " .. tostring(h2_error and h2_error.code))
                end
            end
            tls_server:close()
        end
    end
end

idle_server:close()
absolute_server:close()
cap_server:close()
cleanup_server:close()
main:close()
print("E2E_HTTP_SESSIONS_OK")
