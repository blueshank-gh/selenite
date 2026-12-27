local unpack = table.unpack or unpack

local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function await_call(client, ...)
    local args = { ... }
    local argc = select("#", ...)
    return selenite.util.await(function()
        local request = client:call(unpack(args, 1, argc))
        assert(request ~= nil, "redis call returned nil")
        return request:await()
    end, 5.0)
end

assert(selenite.redis ~= nil, "selenite.redis missing")
assert(type(selenite.redis.connect) == "function", "selenite.redis.connect missing")

local bad_client, bad_err = selenite.redis.connect("not-a-url")
assert(bad_client == nil, "bad url should return nil")
assert(bad_err == "invalid_argument", "bad url error: " .. tostring(bad_err))

local bad_path, bad_path_err = selenite.redis.connect("redis://127.0.0.1:6379/notadb")
assert(bad_path == nil, "bad db path should return nil")
assert(bad_path_err == "invalid_argument", "bad db path error: " .. tostring(bad_path_err))

local PORT = 19779
local probe, probe_err = selenite.raw.tcp_connect("127.0.0.1", 9, { tls = true })
if probe then
    probe:close()
end
if probe_err == "tls_unavailable" then
    local tls_client, tls_err = selenite.redis.connect("rediss://127.0.0.1:" .. tostring(PORT))
    assert(tls_client == nil, "rediss should fail without TLS support")
    assert(tls_err == "tls_unavailable", "rediss error: " .. tostring(tls_err))
    print("redis tls_unavailable ok")
end

local BIN = string.char(98, 105, 110, 0, 97, 114, 121)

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

local function resp_array_elements(elements)
    return "*" .. tostring(#elements) .. "\r\n" .. table.concat(elements)
end

local function resp_push_elements(elements)
    return ">" .. tostring(#elements) .. "\r\n" .. table.concat(elements)
end

local function resp_map_elements(elements)
    return "%" .. tostring(math.floor(#elements / 2)) .. "\r\n" .. table.concat(elements)
end

local function count_keys(t)
    local count = 0
    for _ in pairs(t or {}) do
        count = count + 1
    end
    return count
end

local function glob_match(pattern, value)
    local out = "^"
    for i = 1, #pattern do
        local c = string.sub(pattern, i, i)
        if c == "*" then
            out = out .. ".*"
        elseif c == "?" then
            out = out .. "."
        elseif string.find("+-.()[]^$%", c, 1, true) then
            out = out .. "%" .. c
        else
            out = out .. c
        end
    end
    out = out .. "$"
    return string.match(value, out) ~= nil
end

local server = {
    kvs = {},
    hash = { f1 = "v1", f2 = "v2" },
    conns = {},
    require_auth = false,
    expected_user = "user",
    expected_pass = "pass",
    reject_hello = false,
    last_db = 0,
    last_client_name = "",
    stats = {
        connects = 0,
        auths = 0,
        selects = 0,
        subscribes = 0,
        publishes = 0,
        messages = 0,
        protocol2 = 0,
        protocol3 = 0,
        nodereplies = 0,
    },
}

local function parse_command(s, pos)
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

local function send_confirmation(sock, conn, kind, channel, count)
    local elements = { resp_bulk(kind), resp_bulk(channel), resp_int(count) }
    if conn.protocol == 3 then
        sock:send(resp_push_elements(elements))
    else
        sock:send(resp_array_elements(elements))
    end
end

local function route_publish(channel, payload)
    local delivered = 0
    for sock, conn in pairs(server.conns) do
        if conn.subs and conn.subs[channel] then
            local elements = { resp_bulk("message"), resp_bulk(channel), resp_bulk(payload) }
            if conn.protocol == 3 then
                sock:send(resp_push_elements(elements))
            else
                sock:send(resp_array_elements(elements))
            end
            delivered = delivered + 1
        end
        for pattern in pairs(conn.patterns or {}) do
            if glob_match(pattern, channel) then
                local elements = { resp_bulk("pmessage"), resp_bulk(pattern), resp_bulk(channel), resp_bulk(payload) }
                if conn.protocol == 3 then
                    sock:send(resp_push_elements(elements))
                else
                    sock:send(resp_array_elements(elements))
                end
                delivered = delivered + 1
            end
        end
    end
    server.stats.publishes = server.stats.publishes + 1
    server.stats.messages = server.stats.messages + delivered
    return delivered
end

local function handle_command(sock, conn, args)
    local cmd = string.upper(args[1] or "")
    if cmd == "HELLO" then
        if server.reject_hello then
            sock:send(resp_error("NOPROTO unsupported protocol version"))
            return
        end
        local version = tonumber(args[2] or "2") or 2
        local auth_user = nil
        local auth_pass = nil
        local name = nil
        local i = 3
        while i <= #args do
            local option = string.upper(args[i])
            if option == "AUTH" and i + 2 <= #args then
                auth_user = args[i + 1]
                auth_pass = args[i + 2]
                i = i + 3
            elseif option == "SETNAME" and i + 1 <= #args then
                name = args[i + 1]
                i = i + 2
            else
                sock:send(resp_error("ERR syntax error"))
                return
            end
        end
        if auth_pass ~= nil then
            if auth_pass ~= server.expected_pass or auth_user ~= server.expected_user then
                sock:send(resp_error("WRONGPASS invalid username-password pair"))
                return
            end
            conn.authed = true
            server.stats.auths = server.stats.auths + 1
        end
        if name ~= nil then
            conn.client_name = name
            server.last_client_name = name
        end
        conn.protocol = version == 3 and 3 or 2
        if conn.protocol == 3 then
            server.stats.protocol3 = server.stats.protocol3 + 1
            sock:send(resp_map_elements({ resp_bulk("server"), resp_bulk("mock"), resp_bulk("proto"), resp_int(3) }))
        else
            server.stats.protocol2 = server.stats.protocol2 + 1
            sock:send(resp_array_elements({ resp_bulk("proto"), resp_int(2) }))
        end
        return
    end
    if cmd == "AUTH" then
        local user = "default"
        local pass = args[2] or ""
        if #args >= 3 then
            user = args[2]
            pass = args[3]
        end
        if pass == server.expected_pass and user == server.expected_user then
            conn.authed = true
            server.stats.auths = server.stats.auths + 1
            sock:send(resp_simple("OK"))
        else
            sock:send(resp_error("WRONGPASS invalid username-password pair"))
        end
        return
    end
    if server.require_auth and not conn.authed then
        sock:send(resp_error("NOAUTH Authentication required"))
        return
    end
    if cmd == "CLIENT" and #args >= 3 and string.upper(args[2]) == "SETNAME" then
        conn.client_name = args[3]
        server.last_client_name = args[3]
        sock:send(resp_simple("OK"))
        return
    end
    if cmd == "SELECT" then
        conn.db = tonumber(args[2] or "0") or 0
        server.last_db = conn.db
        server.stats.selects = server.stats.selects + 1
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
        server.kvs[args[2]] = args[3]
        sock:send(resp_simple("OK"))
        return
    end
    if cmd == "GET" then
        sock:send(resp_bulk(server.kvs[args[2]]))
        return
    end
    if cmd == "MGET" then
        local elements = {}
        for i = 2, #args do
            elements[#elements + 1] = resp_bulk(server.kvs[args[i]])
        end
        sock:send(resp_array_elements(elements))
        return
    end
    if cmd == "DEL" then
        local removed = 0
        for i = 2, #args do
            if server.kvs[args[i]] ~= nil then
                server.kvs[args[i]] = nil
                removed = removed + 1
            end
        end
        sock:send(resp_int(removed))
        return
    end
    if cmd == "INCR" then
        local value = tonumber(server.kvs[args[2]] or "0") + 1
        server.kvs[args[2]] = tostring(value)
        sock:send(resp_int(value))
        return
    end
    if cmd == "HGETALL" then
        if conn.protocol == 3 then
            local elements = {}
            local keys = {}
            for key in pairs(server.hash) do
                keys[#keys + 1] = key
            end
            table.sort(keys)
            for i = 1, #keys do
                elements[#elements + 1] = resp_bulk(keys[i])
                elements[#elements + 1] = resp_bulk(server.hash[keys[i]])
            end
            sock:send(resp_map_elements(elements))
        else
            local elements = {}
            local keys = {}
            for key in pairs(server.hash) do
                keys[#keys + 1] = key
            end
            table.sort(keys)
            for i = 1, #keys do
                elements[#elements + 1] = resp_bulk(keys[i])
                elements[#elements + 1] = resp_bulk(server.hash[keys[i]])
            end
            sock:send(resp_array_elements(elements))
        end
        return
    end
    if cmd == "BIGINT" then
        sock:send(":9007199254740993\r\n")
        return
    end
    if cmd == "BINARY" then
        sock:send(resp_bulk(BIN))
        return
    end
    if cmd == "ERROR" then
        sock:send(resp_error("WRONGTYPE Operation against a key holding the wrong kind of value"))
        return
    end
    if cmd == "TYPES" then
        local elements = {
            "+ok\r\n",
            resp_int(42),
            resp_bulk(BIN),
            "_\r\n",
            "#t\r\n",
            "#f\r\n",
            ",1.5\r\n",
            "(123456789012345678901234567890\r\n",
            "~2\r\n" .. resp_int(1) .. resp_int(2),
            resp_map_elements({ resp_bulk("k"), resp_bulk("v") }),
            "=15\r\ntxt:hello world\r\n",
            "!9\r\nERR nope!\r\n",
            "|1\r\n" .. resp_bulk("meta") .. resp_bulk("attr") .. "+after\r\n",
        }
        sock:send(resp_array_elements(elements))
        return
    end
    if cmd == "LARGEBULK" then
        sock:send("$100\r\n" .. string.rep("x", 100) .. "\r\n")
        return
    end
    if cmd == "BADREPLY" then
        sock:send("?broken\r\n")
        return
    end
    if cmd == "NODEREPLY" then
        server.stats.nodereplies = server.stats.nodereplies + 1
        return
    end
    if cmd == "SUBSCRIBE" or cmd == "PSUBSCRIBE" then
        local is_pattern = cmd == "PSUBSCRIBE"
        if is_pattern and not conn.patterns then
            conn.patterns = {}
        end
        if not is_pattern and not conn.subs then
            conn.subs = {}
        end
        for i = 2, #args do
            local target = is_pattern and conn.patterns or conn.subs
            target[args[i]] = true
            server.stats.subscribes = server.stats.subscribes + 1
            local total = count_keys(conn.subs) + count_keys(conn.patterns)
            send_confirmation(sock, conn, string.lower(cmd), args[i], total)
        end
        return
    end
    if cmd == "PUBLISH" then
        local delivered = route_publish(args[2] or "", args[3] or "")
        sock:send(resp_int(delivered))
        return
    end
    sock:send(resp_error("ERR unknown command '" .. cmd .. "'"))
end

local function cleanup_connection(sock)
    local conn = server.conns[sock]
    if conn then
        server.conns[sock] = nil
    end
end

local listener = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(self, sock)
        local state = { incoming = "", protocol = 2, authed = false, subs = {}, patterns = {} }
        server.conns[sock] = state
        server.stats.connects = server.stats.connects + 1
        sock:on_data(function(conn, chunk)
            state.incoming = state.incoming .. chunk
            local pos = 1
            while true do
                local args, next_pos = parse_command(state.incoming, pos)
                if not args then
                    break
                end
                pos = next_pos
                handle_command(conn, state, args)
            end
            if pos > 1 then
                state.incoming = string.sub(state.incoming, pos)
            end
        end)
        sock:on_close(function()
            cleanup_connection(sock)
        end)
        sock:on_error(function()
            cleanup_connection(sock)
        end)
    end,
})
assert(listener ~= nil, "mock redis listener failed")

local function drop_all_connections()
    local sockets = {}
    for sock in pairs(server.conns) do
        sockets[#sockets + 1] = sock
    end
    for i = 1, #sockets do
        sockets[i]:close()
    end
end

local connected = false
local disconnected_errors = {}
local reconnected_count = 0
local error_events = {}
local client = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    on_connect = function()
        connected = true
    end,
    on_disconnect = function(_, err)
        disconnected_errors[#disconnected_errors + 1] = err
    end,
    on_reconnect = function()
        reconnected_count = reconnected_count + 1
    end,
    on_error = function(_, err)
        error_events[#error_events + 1] = err
    end,
})
assert(client ~= nil, "connect returned nil")
assert(client:id() > 0, "client id missing")
assert(pump_until(function()
    return connected
end, 5.0), "client did not connect")
assert(client:is_connected() == true, "client not connected")
assert(client:status() == "connected", "client status: " .. tostring(client:status()))

local pong, pong_err = await_call(client, "PING")
assert(pong == "PONG" and pong_err == nil, "PING failed: " .. tostring(pong))
print("redis resp2 connect/ping ok")

local set_result, set_err = await_call(client, "SET", "alpha", "beta")
assert(set_result == "OK" and set_err == nil, "SET failed: " .. tostring(set_err and set_err.code))
local got, got_err = await_call(client, "GET", "alpha")
assert(got == "beta" and got_err == nil, "GET failed: " .. tostring(got))
local missing, missing_err = await_call(client, "GET", "nope")
assert(missing == nil and missing_err == nil, "GET missing failed")
local binary, binary_err = await_call(client, "BINARY")
assert(binary == BIN and binary_err == nil, "BINARY mismatch")
local deleted, deleted_err = await_call(client, "DEL", "alpha", "missing")
assert(deleted == 1 and deleted_err == nil, "DEL failed")
assert(await_call(client, "SET", "counter", "41") == "OK", "counter set failed")
local incremented, incr_err = await_call(client, "INCR", "counter")
assert(incremented == 42 and incr_err == nil, "INCR failed")
local bigint, bigint_err = await_call(client, "BIGINT")
assert(bigint == "9007199254740993" and bigint_err == nil, "BIGINT failed: " .. tostring(bigint))

local hash2, hash2_err = await_call(client, "HGETALL", "h")
assert(hash2_err == nil and type(hash2) == "table", "HGETALL resp2 failed")
assert(hash2[1] == "f1" and hash2[2] == "v1" and hash2[3] == "f2" and hash2[4] == "v2", "HGETALL resp2 shape")

local mget, mget_err = await_call(client, "MGET", "counter", "nope", "counter")
assert(mget_err == nil and mget[1] == "42" and mget[2] == nil and mget[3] == "42", "MGET failed")

local error_value, error_table = await_call(client, "ERROR")
assert(error_value == nil, "ERROR should return nil")
assert(type(error_table) == "table" and error_table.code == "redis_error", "ERROR code")
assert(error_table.redis_code == "WRONGTYPE", "ERROR redis_code: " .. tostring(error_table.redis_code))
assert(type(error_table.message) == "string" and string.find(error_table.message, "wrong kind", 1, true), "ERROR message")
print("redis resp2 commands ok")

local cb_value = nil
local cb_request = client:call("PING", {
    on_response = function(value)
        cb_value = value
    end,
})
assert(cb_request ~= nil and cb_request:id() > 0, "callback request missing")
assert(pump_until(function()
    return cb_value == "PONG"
end, 5.0), "on_response callback did not fire")
local clear_request = client:call("PING", {
    on_response = function() end,
})
assert(clear_request ~= nil, "clear callback request missing")
assert(clear_request:on_response(nil) == clear_request, "on_response clear failed")

local cb_error = nil
local cb_error_request = client:call("ERROR", {
    on_error = function(err)
        cb_error = err
    end,
})
assert(cb_error_request ~= nil, "error callback request missing")
assert(pump_until(function()
    return cb_error ~= nil
end, 5.0), "on_error callback did not fire")
assert(cb_error.code == "redis_error" and cb_error.redis_code == "WRONGTYPE", "on_error callback shape")
print("redis request callbacks ok")

local pipeline_ok, pipeline_err = selenite.util.await(function()
    local first = client:call("PING")
    local second = client:call("ECHO", "one")
    local third = client:call("ECHO", "two")
    local a, a_err = first:await()
    assert(a_err == nil, "pipeline first err")
    local b, b_err = second:await()
    assert(b_err == nil, "pipeline second err")
    local c, c_err = third:await()
    assert(c_err == nil, "pipeline third err")
    return a .. ":" .. b .. ":" .. c
end, 5.0)
assert(pipeline_ok == "PONG:one:two" and pipeline_err == nil, "pipeline order failed: " .. tostring(pipeline_ok))
print("redis pipeline ok")

local client3_connected = false
local client3_errors = {}
local client3 = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    protocol = 3,
    client_name = "e2e3",
    on_connect = function()
        client3_connected = true
    end,
    on_error = function(_, err)
        client3_errors[#client3_errors + 1] = err
    end,
})
assert(client3 ~= nil, "resp3 connect returned nil")
assert(pump_until(function()
    return client3_connected
end, 5.0), "resp3 client did not connect")
assert(server.stats.protocol3 >= 1, "server did not see resp3 hello")
assert(server.last_client_name == "e2e3", "HELLO SETNAME missing")
local hash3, hash3_err = await_call(client3, "HGETALL", "h")
assert(hash3_err == nil and type(hash3) == "table" and hash3.f1 == "v1" and hash3.f2 == "v2", "HGETALL resp3 map")

local types, types_err = await_call(client3, "TYPES")
assert(types_err == nil and type(types) == "table", "TYPES failed: " .. tostring(types_err and types_err.message))
assert(types[1] == "ok", "TYPES simple string")
assert(types[2] == 42, "TYPES integer")
assert(types[3] == BIN, "TYPES bulk binary")
assert(types[4] == nil, "TYPES null")
assert(types[5] == true and types[6] == false, "TYPES booleans")
assert(types[7] == 1.5, "TYPES double")
assert(types[8] == "123456789012345678901234567890", "TYPES big number")
assert(type(types[9]) == "table" and types[9][1] == 1 and types[9][2] == 2, "TYPES set")
assert(type(types[10]) == "table" and types[10].k == "v", "TYPES map")
assert(types[11] == "hello world", "TYPES verbatim")
assert(type(types[12]) == "table" and types[12].redis_code == "ERR", "TYPES blob error")
assert(types[13] == "after", "TYPES attribute")
print("redis resp3 types ok")
assert(client3:close() == true, "client3 close failed")
assert(client3:close() == false, "client3 second close should be false")
assert(client3:status() == "closed", "client3 status after close")

server.reject_hello = true
local proto3_connected = false
local proto3_error = nil
local proto3_fail = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    protocol = 3,
    on_connect = function()
        proto3_connected = true
    end,
    on_error = function(_, err)
        proto3_error = err
    end,
})
assert(proto3_fail ~= nil, "proto3 fail client missing")
assert(pump_until(function()
    return proto3_error ~= nil
end, 5.0), "explicit resp3 failure did not report error")
assert(not proto3_connected, "explicit resp3 should not connect")
assert(proto3_error.code == "protocol_error", "explicit resp3 error code: " .. tostring(proto3_error.code))
proto3_fail:close()

local auto_connected = false
local auto_errors = {}
local auto_client = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    protocol = "auto",
    on_connect = function()
        auto_connected = true
    end,
    on_error = function(_, err)
        auto_errors[#auto_errors + 1] = err
    end,
})
assert(auto_client ~= nil, "auto client missing")
assert(pump_until(function()
    return auto_connected
end, 5.0), "auto client did not fall back")
local auto_ping, auto_ping_err = await_call(auto_client, "PING")
assert(auto_ping == "PONG" and auto_ping_err == nil, "auto fallback PING failed")
local auto_hash, auto_hash_err = await_call(auto_client, "HGETALL", "h")
assert(auto_hash_err == nil and auto_hash[1] == "f1" and auto_hash[2] == "v1", "auto fallback should be resp2")
auto_client:close()
server.reject_hello = false
print("redis protocol negotiation ok")

server.require_auth = true
local auth_connected = false
local auth_errors = {}
local auth_before = server.stats.auths
local auth_client = selenite.redis.connect("redis://user:pass@127.0.0.1:" .. tostring(PORT) .. "/3", {
    client_name = "authc",
    on_connect = function()
        auth_connected = true
    end,
    on_error = function(_, err)
        auth_errors[#auth_errors + 1] = err
    end,
})
assert(auth_client ~= nil, "auth client missing")
assert(pump_until(function()
    return auth_connected
end, 5.0), "auth client did not connect")
assert(server.stats.auths > auth_before, "AUTH not recorded")
assert(server.last_db == 3, "SELECT db not recorded: " .. tostring(server.last_db))
assert(server.last_client_name == "authc", "CLIENT SETNAME not recorded")
local auth_ping, auth_ping_err = await_call(auth_client, "PING")
assert(auth_ping == "PONG" and auth_ping_err == nil, "auth PING failed")
auth_client:close()

local auth3_connected = false
local auth3_client = selenite.redis.connect("redis://user:pass@127.0.0.1:" .. tostring(PORT), {
    protocol = 3,
    on_connect = function()
        auth3_connected = true
    end,
    on_error = function() end,
})
assert(auth3_client ~= nil, "resp3 auth client missing")
assert(pump_until(function()
    return auth3_connected
end, 5.0), "resp3 auth client did not connect")
local auth3_ping, auth3_ping_err = await_call(auth3_client, "PING")
assert(auth3_ping == "PONG" and auth3_ping_err == nil, "resp3 auth PING failed")
auth3_client:close()

local bad_auth_connected = false
local bad_auth_error = nil
local bad_auth_client = selenite.redis.connect("redis://user:wrong@127.0.0.1:" .. tostring(PORT), {
    on_connect = function()
        bad_auth_connected = true
    end,
    on_error = function(_, err)
        bad_auth_error = err
    end,
})
assert(bad_auth_client ~= nil, "bad auth client missing")
assert(pump_until(function()
    return bad_auth_error ~= nil
end, 5.0), "bad auth did not report error")
assert(not bad_auth_connected, "bad auth should not connect")
assert(bad_auth_error.code == "auth_error", "bad auth error code: " .. tostring(bad_auth_error.code))
bad_auth_client:close()
server.require_auth = false
print("redis auth and db ok")

local received = {}
local subscribe_before = server.stats.subscribes
local subscription = client:subscribe("news.tech", {
    on_message = function(_, channel, payload, meta)
        received[#received + 1] = { channel = channel, payload = payload, pattern = meta.pattern }
    end,
})
assert(subscription ~= nil, "subscribe returned nil")
assert(subscription:id() > 0, "subscription id missing")
assert(pump_until(function()
    return server.stats.subscribes > subscribe_before
end, 5.0), "server did not record subscription")
local published, publish_err = await_call(client, "PUBLISH", "news.tech", "hello")
assert(published == 1 and publish_err == nil, "PUBLISH failed: " .. tostring(published))
assert(pump_until(function()
    return #received >= 1
end, 5.0), "subscription message not delivered")
assert(received[1].channel == "news.tech" and received[1].payload == "hello" and received[1].pattern == nil, "message shape")
local subscribed = subscription:on_message(function() end)
assert(subscribed == subscription, "subscription on_message set failed")
assert(subscription:on_message(nil) == subscription, "subscription on_message clear failed")
local sub_subscribes = server.stats.subscribes
assert(subscription:disconnect() == true, "subscription disconnect failed")
assert(subscription:disconnect() == false, "second subscription disconnect should be false")
assert(subscription:status() == "disconnected", "subscription disconnect status")
assert(subscription:connect() == true, "subscription connect failed")
assert(subscription:connect() == false, "second subscription connect should be false")
assert(pump_until(function()
    return subscription:status() == "connected" and server.stats.subscribes > sub_subscribes
end, 5.0), "subscription did not reconnect")
assert(subscription:unsubscribe() == true, "unsubscribe failed")
assert(subscription:unsubscribe() == false, "second unsubscribe should be false")

local pattern_received = {}
local pattern_before = server.stats.subscribes
local pattern_sub = client:psubscribe("news.*", {
    on_message = function(_, channel, payload, meta)
        pattern_received[#pattern_received + 1] = { channel = channel, payload = payload, pattern = meta.pattern }
    end,
})
assert(pattern_sub ~= nil, "psubscribe returned nil")
assert(pump_until(function()
    return server.stats.subscribes > pattern_before
end, 5.0), "server did not record pattern subscription")
local published_pattern, pattern_publish_err = await_call(client, "PUBLISH", "news.sports", "goal")
assert(published_pattern == 1 and pattern_publish_err == nil, "pattern PUBLISH failed")
assert(pump_until(function()
    return #pattern_received >= 1
end, 5.0), "pattern message not delivered")
assert(pattern_received[1].pattern == "news.*" and pattern_received[1].channel == "news.sports" and pattern_received[1].payload == "goal", "pattern message shape")
pattern_sub:unsubscribe()
print("redis pubsub resp2 ok")

local sub3_received = {}
local sub3_before = server.stats.subscribes
local client_sub3 = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    protocol = 3,
    on_connect = function() end,
})
assert(pump_until(function()
    return client_sub3:is_connected()
end, 5.0), "resp3 pubsub client did not connect")
local sub3 = client_sub3:subscribe("events", {
    on_message = function(_, channel, payload, meta)
        sub3_received[#sub3_received + 1] = { channel = channel, payload = payload, pattern = meta.pattern }
    end,
})
assert(sub3 ~= nil, "resp3 subscribe returned nil")
assert(pump_until(function()
    return server.stats.subscribes > sub3_before
end, 5.0), "resp3 server did not record subscription")
local published3, publish3_err = await_call(client_sub3, "PUBLISH", "events", "three")
assert(published3 == 1 and publish3_err == nil, "resp3 PUBLISH failed")
assert(pump_until(function()
    return #sub3_received >= 1
end, 5.0), "resp3 push message not delivered")
assert(sub3_received[1].channel == "events" and sub3_received[1].payload == "three", "resp3 message shape")
client_sub3:close()
print("redis pubsub resp3 ok")

local disconnected_before = #disconnected_errors
drop_all_connections()
assert(pump_until(function()
    return reconnected_count >= 1 and client:is_connected()
end, 5.0), "client did not reconnect after drop")
assert(#disconnected_errors > disconnected_before, "disconnect callback missing")
local after_reconnect, after_reconnect_err = await_call(client, "PING")
assert(after_reconnect == "PONG" and after_reconnect_err == nil, "PING after reconnect failed")
print("redis reconnect ok")

local pending_before = server.stats.nodereplies
local inflight = client:call("NODEREPLY", { timeout_ms = 5000 })
assert(inflight ~= nil, "in-flight request missing")
assert(pump_until(function()
    return server.stats.nodereplies > pending_before
end, 5.0), "server did not receive NODEREPLY")
local reconnected_before = reconnected_count
drop_all_connections()
local inflight_result, inflight_err = selenite.util.await(function()
    return inflight:await()
end, 5.0)
assert(inflight_result == nil and type(inflight_err) == "table" and inflight_err.code == "connection_closed", "in-flight failure: " .. tostring(inflight_err and inflight_err.code))
assert(pump_until(function()
    return reconnected_count > reconnected_before and client:is_connected()
end, 5.0), "client did not reconnect after in-flight drop")
print("redis in-flight failure ok")

local timeout_error = nil
local timeout_request = client:call("NODEREPLY", { timeout_ms = 60 })
assert(timeout_request ~= nil, "timeout request missing")
local timeout_result, timeout_err = selenite.util.await(function()
    return timeout_request:await()
end, 5.0)
assert(timeout_result == nil and type(timeout_err) == "table" and timeout_err.code == "timeout", "timeout error: " .. tostring(timeout_err and timeout_err.code))
local reconnected_after_timeout = reconnected_count
assert(pump_until(function()
    return reconnected_count > reconnected_after_timeout and client:is_connected()
end, 5.0), "client did not reconnect after timeout")
local after_timeout, after_timeout_err = await_call(client, "PING")
assert(after_timeout == "PONG" and after_timeout_err == nil, "PING after timeout failed")
print("redis timeout ok")

local limit_errors = {}
local limit_client = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    max_bulk_bytes = 8,
    on_connect = function() end,
    on_error = function(_, err)
        limit_errors[#limit_errors + 1] = err
    end,
})
assert(limit_client ~= nil, "limit client missing")
assert(pump_until(function()
    return limit_client:is_connected()
end, 5.0), "limit client did not connect")
local large_result, large_err = await_call(limit_client, "LARGEBULK")
assert(large_result == nil and type(large_err) == "table", "LARGEBULK should fail")
assert(pump_until(function()
    for i = 1, #limit_errors do
        if limit_errors[i].code == "protocol_error" then
            return true
        end
    end
    return false
end, 5.0), "large bulk did not report protocol_error")
limit_client:close()

local malformed_errors = {}
local malformed_client = selenite.redis.connect("redis://127.0.0.1:" .. tostring(PORT), {
    on_connect = function() end,
    on_error = function(_, err)
        malformed_errors[#malformed_errors + 1] = err
    end,
})
assert(malformed_client ~= nil, "malformed client missing")
assert(pump_until(function()
    return malformed_client:is_connected()
end, 5.0), "malformed client did not connect")
local bad_result, bad_result_err = await_call(malformed_client, "BADREPLY")
assert(bad_result == nil and type(bad_result_err) == "table", "BADREPLY should fail")
assert(pump_until(function()
    for i = 1, #malformed_errors do
        if malformed_errors[i].code == "protocol_error" then
            return true
        end
    end
    return false
end, 5.0), "malformed reply did not report protocol_error")
malformed_client:close()
print("redis protocol limits ok")

local manual_connect_calls = 0
local manual_disconnect_calls = 0
assert(client:on_connect(function()
    manual_connect_calls = manual_connect_calls + 1
end) == client, "client on_connect returns client")
assert(client:on_disconnect(function()
    manual_disconnect_calls = manual_disconnect_calls + 1
end) == client, "client on_disconnect returns client")
assert(client:disconnect() == true, "client disconnect failed")
assert(client:disconnect() == false, "second client disconnect should be false")
assert(client:status() == "disconnected", "client disconnect status")
local disconnected_call, disconnected_call_err = client:call("PING")
assert(disconnected_call == nil and disconnected_call_err == "not_connected", "call while disconnected")
assert(client:connect() == true, "client connect failed")
assert(client:connect() == false, "second client connect should be false")
assert(pump_until(function()
    return client:is_connected()
end, 5.0), "client did not reconnect after disconnect")
assert(manual_connect_calls == 1, "manual redis connect callback")
assert(manual_disconnect_calls == 0, "manual redis disconnect callback")
local manual_pong, manual_pong_err = await_call(client, "PING")
assert(manual_pong == "PONG" and manual_pong_err == nil, "PING after manual reconnect failed")

assert(client:close() == true, "client close failed")
assert(client:close() == false, "second client close should be false")
assert(client:status() == "closed", "client status after close")
local closed_connect, closed_connect_err = client:connect()
assert(closed_connect == nil and closed_connect_err == "closed", "client connect after close")
listener:close()
print("e2e redis ok")
