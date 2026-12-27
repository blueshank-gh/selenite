local raw_assert = assert
function assert(value, message, ...)
    if not value then
        local text = message
        if type(text) ~= "string" then
            if type(text) == "table" then
                text = tostring(text.code or "error") .. ": " .. tostring(text.message or "")
            else
                text = tostring(text)
            end
        end
        local trace = ""
        if debug and debug.traceback then
            trace = "\n" .. debug.traceback()
        end
        raw_assert(false, (text or "assertion failed") .. trace)
    end
    return value, message, ...
end

local function u16be(n)
    n = n % 65536
    return string.char(math.floor(n / 256) % 256, n % 256)
end

local function u32be(n)
    n = n % 4294967296
    return string.char(math.floor(n / 16777216) % 256, math.floor(n / 65536) % 256, math.floor(n / 256) % 256, n % 256)
end

local function cstr(s)
    return s .. "\0"
end

local function msg(kind, body)
    return kind .. u32be(#body + 4) .. body
end

local function read_cstr(s, pos)
    local z = string.find(s, "\0", pos, true)
    if not z then
        return nil, pos
    end
    return string.sub(s, pos, z - 1), z + 1
end

local function read_u16be(s, pos)
    local a, b = string.byte(s, pos, pos + 1)
    return a * 256 + b, pos + 2
end

local function read_u32be(s, pos)
    local a, b, c, d = string.byte(s, pos, pos + 3)
    return ((a * 256 + b) * 256 + c) * 256 + d, pos + 4
end

local function read_i32be(s, pos)
    local value
    value, pos = read_u32be(s, pos)
    if value >= 2147483648 then
        value = value - 4294967296
    end
    return value, pos
end

local function row_description(columns)
    local body = u16be(#columns)
    for i = 1, #columns do
        local c = columns[i]
        body = body .. cstr(c.name) .. u32be(c.table_id or 0) .. u16be(c.column_id or 0) .. u32be(c.oid)
            .. u16be(c.size or -1) .. u32be(c.modifier or 0xFFFFFFFF) .. u16be(c.format or 0)
    end
    return msg("T", body)
end

local function data_row(values, count)
    local body = u16be(count or #values)
    for i = 1, count or #values do
        local v = values[i]
        if v == nil then
            body = body .. u32be(0xFFFFFFFF)
        else
            body = body .. u32be(#v) .. v
        end
    end
    return msg("D", body)
end

local function command_complete(tag)
    return msg("C", cstr(tag))
end

local function no_data()
    return msg("n", "")
end

local function error_response(fields)
    local body = ""
    local order = { "S", "V", "C", "M", "D", "H", "P", "W", "s", "t", "c", "d", "n" }
    local keys = { S = "severity", V = "severity_verbose", C = "sqlstate", M = "message", D = "detail", H = "hint",
        P = "position", W = "where", s = "schema", t = "table", c = "column", d = "data_type", n = "constraint" }
    for i = 1, #order do
        local key = order[i]
        local name = keys[key]
        if fields[name] ~= nil then
            body = body .. key .. cstr(tostring(fields[name]))
        end
    end
    return msg("E", body .. "\0")
end

local function notice_response(fields)
    local body = ""
    local order = { "S", "V", "C", "M", "D", "H" }
    local keys = { S = "severity", V = "severity_verbose", C = "sqlstate", M = "message", D = "detail", H = "hint" }
    for i = 1, #order do
        local key = order[i]
        local name = keys[key]
        if fields[name] ~= nil then
            body = body .. key .. cstr(tostring(fields[name]))
        end
    end
    return msg("N", body .. "\0")
end

local function ready(status)
    return msg("Z", status or "I")
end

local function auth_ok()
    return msg("R", u32be(0))
end

local function parameter_status(name, value)
    return msg("S", cstr(name) .. cstr(value))
end

local function backend_key_data(pid, secret)
    return msg("K", u32be(pid) .. u32be(secret))
end

local PORT = 19781
local conns = {}
local server = {
    auth_mode = "trust",
    expected_user = "user",
    expected_pass = "pass",
    handshake_count = 0,
    last_startup = nil,
    last_password = nil,
    held = nil,
}

local MD5_PASS = "md56cf524962d8413e6b0cdf79fddff891c"

local function release_held()
    local held = server.held
    server.held = nil
    if held then
        if held.state then
            held.state.holding = false
            held.state.portals = {}
        end
        local out = row_description({ { name = "value", oid = 23, size = 4 } })
            .. data_row({ "99" }) .. command_complete("SELECT 1") .. ready(held.status or "I")
        held.sock:send(out)
    end
end

local function param_oid(sql)
    local upper = string.upper(sql)
    if string.find(upper, "::INT", 1, true) then
        return 23, 4
    end
    if string.find(upper, "::BYTEA", 1, true) then
        return 17, -1
    end
    return 25, -1
end

local function query_columns_and_values(sql, params, param_count)
    local upper = string.upper(sql)
    if string.find(upper, "TYPES", 1, true) then
        local columns = {
            { name = "b", oid = 16, size = 1 },
            { name = "i2", oid = 21, size = 2 },
            { name = "i8", oid = 20, size = 8 },
            { name = "f", oid = 701, size = 8 },
            { name = "num", oid = 1700 },
            { name = "bin", oid = 17 },
            { name = "txt", oid = 25 },
            { name = "nul", oid = 25 },
            { name = "nan", oid = 701, size = 8 },
            { name = "inf", oid = 701, size = 8 },
            { name = "ts", oid = 1184 },
        }
        local values = { "t", "42", "9007199254740993", "1.5", "123.450", "\\x000102", "ada", nil, "NaN", "-Infinity", "2024-01-02 03:04:05+00" }
        return columns, values, "SELECT 1"
    end
    if string.find(upper, "DUPLICATE", 1, true) then
        return { { name = "value", oid = 23, size = 4 }, { name = "value", oid = 23, size = 4 } }, { "1", "2" }, "SELECT 1"
    end
    if string.find(upper, "^%s*SELECT") then
        if params and param_count and param_count > 0 then
            local oid, size = param_oid(sql)
            local first = params[1]
            if first == nil then
                return { { name = "value", oid = oid, size = size } }, { nil }, "SELECT 1"
            end
            return { { name = "value", oid = oid, size = size } }, { tostring(first) }, "SELECT 1"
        end
        local value = "1"
        local m = string.match(sql, "SELECT%s+(%d+)")
        if m then
            value = m
        end
        return { { name = "value", oid = 23, size = 4 } }, { value }, "SELECT 1"
    end
    return nil, nil, "OK"
end

local function result_messages(sql, params, param_count)
    local upper = string.upper(sql)
    if string.find(upper, "NOTICE", 1, true) then
        return notice_response({ severity = "NOTICE", sqlstate = "00000", message = "hello notice", detail = "detail", hint = "hint" })
            .. row_description({ { name = "value", oid = 23, size = 4 } }) .. data_row({ "1" }) .. command_complete("SELECT 1")
    end
    local columns, values, tag = query_columns_and_values(sql, params, param_count)
    if columns then
        return row_description(columns) .. data_row(values, #columns) .. command_complete(tag)
    end
    return command_complete(tag)
end

local function describe_columns(sql)
    local upper = string.upper(sql)
    if string.find(upper, "TYPES", 1, true) then
        return true
    end
    if string.find(upper, "DUPLICATE", 1, true) then
        return true
    end
    if string.find(upper, "^%s*SELECT") then
        return true
    end
    return false
end

local function param_count_of(sql)
    local _, count = string.gsub(sql, "%$%d+", "")
    return count
end

local function send_startup_complete(sock, state)
    sock:send(auth_ok())
    sock:send(parameter_status("server_version", "16.4"))
    sock:send(parameter_status("server_encoding", "UTF8"))
    sock:send(parameter_status("client_encoding", "UTF8"))
    sock:send(parameter_status("standard_conforming_strings", state.standard_conforming_strings or "on"))
    sock:send(parameter_status("application_name", state.startup.application_name or ""))
    sock:send(backend_key_data(1234, 5678))
    sock:send(ready("I"))
    state.ready = true
end

local function handle_startup_done(sock, state)
    local mode = state.auth_mode
    if mode == "cleartext" then
        state.waiting_auth = "cleartext"
        sock:send(msg("R", u32be(3)))
        return
    end
    if mode == "md5" then
        state.waiting_auth = "md5"
        sock:send(msg("R", u32be(5) .. string.char(1, 2, 3, 4)))
        return
    end
    send_startup_complete(sock, state)
end

local function current_tx_status(state)
    if state.tx_status == "failed" then
        return "E"
    end
    if state.tx_status == "in_tx" then
        return "T"
    end
    return "I"
end

local function handle_password(sock, state, body)
    local password = read_cstr(body, 1)
    server.last_password = password
    local ok = false
    if state.waiting_auth == "cleartext" then
        ok = password == state.expected_pass
    elseif state.waiting_auth == "md5" then
        ok = password == MD5_PASS
    end
    state.waiting_auth = nil
    if not ok then
        sock:send(error_response({ severity = "FATAL", sqlstate = "28P01", message = "password authentication failed" }))
        state.startup_failed = true
        return
    end
    send_startup_complete(sock, state)
end

local function send_simple_error(sock, state, fields)
    sock:send(error_response(fields))
    if state.tx_status == "in_tx" then
        state.tx_status = "failed"
    end
    sock:send(ready(current_tx_status(state)))
end

local function handle_q(sock, state, body)
    local sql = read_cstr(body, 1)
    local upper = string.upper(sql)
    if string.find(upper, "HOLD", 1, true) then
        server.held = { sock = sock, state = state, status = current_tx_status(state) }
        return
    end
    if string.find(upper, "DROP", 1, true) then
        sock:close()
        return
    end
    if string.find(upper, "ERROR", 1, true) then
        send_simple_error(sock, state, {
            severity = "ERROR", severity_verbose = "ERROR", sqlstate = "23505",
            message = "duplicate key value violates unique constraint", detail = "Key (id)=(1) already exists.",
            hint = "Use another id", position = "12", where = "PL/pgSQL", schema = "public", table = "users",
            column = "id", data_type = "integer", constraint = "users_pkey",
        })
        return
    end
    if string.find(upper, "^%s*BEGIN") then
        state.tx_status = "in_tx"
        sock:send(command_complete("BEGIN") .. ready("T"))
        return
    end
    if string.find(upper, "^%s*COMMIT") then
        local tag = state.tx_status == "failed" and "ROLLBACK" or "COMMIT"
        state.tx_status = nil
        sock:send(command_complete(tag) .. ready("I"))
        return
    end
    if string.find(upper, "^%s*ROLLBACK") then
        state.tx_status = nil
        sock:send(command_complete("ROLLBACK") .. ready("I"))
        return
    end
    local parts = {}
    for part in string.gmatch(sql, "[^;]+") do
        if string.find(part, "%S") then
            parts[#parts + 1] = part
        end
    end
    if #parts > 1 then
        local out = ""
        for i = 1, #parts do
            out = out .. result_messages(parts[i], nil, 0)
        end
        sock:send(out .. ready(current_tx_status(state)))
        return
    end
    sock:send(result_messages(sql, nil, 0) .. ready(current_tx_status(state)))
end

local function handle_typed(sock, state, kind, body)
    if state.waiting_auth then
        if kind == "p" then
            handle_password(sock, state, body)
        end
        return
    end
    if state.startup_failed then
        return
    end
    if kind == "Q" then
        handle_q(sock, state, body)
        return
    end
    if state.skip_until_sync and kind ~= "S" then
        return
    end
    if kind == "P" then
        local name, pos = read_cstr(body, 1)
        local sql
        sql, pos = read_cstr(body, pos)
        if string.find(sql, ";", 1, true) then
            state.skip_until_sync = true
            sock:send(error_response({ severity = "ERROR", sqlstate = "42601", message = "cannot insert multiple commands into a prepared statement" }))
            return
        end
        state.statements[name] = sql
        sock:send(msg("1", ""))
        return
    end
    if kind == "B" then
        local portal, pos = read_cstr(body, 1)
        local stmt
        stmt, pos = read_cstr(body, pos)
        local fmt_count
        fmt_count, pos = read_u16be(body, pos)
        pos = pos + fmt_count * 2
        local param_count
        param_count, pos = read_u16be(body, pos)
        local params = {}
        for i = 1, param_count do
            local len
            len, pos = read_i32be(body, pos)
            if len < 0 then
                params[i] = nil
            else
                params[i] = string.sub(body, pos, pos + len - 1)
                pos = pos + len
            end
        end
        state.portals[portal] = { statement = stmt, params = params, param_count = param_count }
        sock:send(msg("2", ""))
        return
    end
    if kind == "D" then
        local target = string.sub(body, 1, 1)
        local name = read_cstr(body, 2)
        local sql = ""
        if target == "S" then
            sql = state.statements[name] or ""
            local count = param_count_of(sql)
            sock:send(msg("t", u16be(count) .. string.rep(u32be(0), count)))
        else
            local portal = state.portals[name]
            sql = portal and state.statements[portal.statement] or ""
        end
        if describe_columns(sql) then
            if string.find(string.upper(sql), "TYPES", 1, true) then
                local columns = {
                    { name = "b", oid = 16, size = 1 }, { name = "i2", oid = 21, size = 2 }, { name = "i8", oid = 20, size = 8 },
                    { name = "f", oid = 701, size = 8 }, { name = "num", oid = 1700 }, { name = "bin", oid = 17 },
                    { name = "txt", oid = 25 }, { name = "nul", oid = 25 }, { name = "nan", oid = 701, size = 8 },
                    { name = "inf", oid = 701, size = 8 }, { name = "ts", oid = 1184 },
                }
                sock:send(row_description(columns))
            elseif string.find(string.upper(sql), "DUPLICATE", 1, true) then
                sock:send(row_description({ { name = "value", oid = 23, size = 4 }, { name = "value", oid = 23, size = 4 } }))
            elseif string.find(string.upper(sql), "%$1") then
                local oid, size = param_oid(sql)
                sock:send(row_description({ { name = "value", oid = oid, size = size } }))
            else
                sock:send(row_description({ { name = "value", oid = 23, size = 4 } }))
            end
        else
            sock:send(no_data())
        end
        return
    end
    if kind == "E" then
        local portal = read_cstr(body, 1)
        local info = state.portals[portal]
        local sql = info and state.statements[info.statement] or ""
        local upper = string.upper(sql)
        if string.find(upper, "HOLD", 1, true) then
            state.holding = true
            server.held = { sock = sock, state = state, status = current_tx_status(state), pending_sync = true }
            return
        end
        if string.find(upper, "DROP", 1, true) then
            sock:close()
            return
        end
        if string.find(upper, "SET STANDARD_CONFORMING_STRINGS", 1, true) then
            state.standard_conforming_strings = string.find(upper, "OFF", 1, true) and "off" or "on"
            sock:send(parameter_status("standard_conforming_strings", state.standard_conforming_strings) .. command_complete("SET"))
            return
        end
        if string.find(upper, "ERROR", 1, true) then
            state.skip_until_sync = true
            if state.tx_status == "in_tx" then
                state.tx_status = "failed"
            end
            sock:send(error_response({
                severity = "ERROR", severity_verbose = "ERROR", sqlstate = "23505",
                message = "duplicate key value violates unique constraint", detail = "Key (id)=(1) already exists.",
                hint = "Use another id", position = "12", where = "PL/pgSQL", schema = "public", table = "users",
                column = "id", data_type = "integer", constraint = "users_pkey",
            }))
            return
        end
        local params = info and info.params or nil
        local param_count = info and info.param_count or 0
        sock:send(result_messages(sql, params, param_count))
        return
    end
    if kind == "C" then
        local target = string.sub(body, 1, 1)
        local name = read_cstr(body, 2)
        if target == "S" then
            state.statements[name] = nil
        end
        sock:send(msg("3", ""))
        return
    end
    if kind == "S" then
        if state.holding then
            return
        end
        state.skip_until_sync = false
        state.portals = {}
        sock:send(ready(current_tx_status(state)))
        return
    end
    if kind == "X" then
        sock:close()
        return
    end
end

local function process_incoming(sock, state)
    while true do
        if not state.startup_done then
            if #state.incoming < 4 then
                break
            end
            local len = read_u32be(state.incoming, 1)
            if #state.incoming < len then
                break
            end
            local body = string.sub(state.incoming, 5, len)
            state.incoming = string.sub(state.incoming, len + 1)
            if len == 8 and #body == 4 and read_u32be(body, 1) == 80877103 then
                sock:send("N")
            else
                local pos = 5
                while pos <= #body do
                    local key, value
                    key, pos = read_cstr(body, pos)
                    if key == "" then
                        break
                    end
                    value, pos = read_cstr(body, pos)
                    state.startup[key] = value
                end
                state.startup_done = true
                server.last_startup = state.startup
                handle_startup_done(sock, state)
            end
        else
            if #state.incoming < 5 then
                break
            end
            local kind = string.sub(state.incoming, 1, 1)
            local len = read_u32be(state.incoming, 2)
            if len < 4 then
                break
            end
            if #state.incoming < len + 1 then
                break
            end
            local body = string.sub(state.incoming, 6, len + 1)
            state.incoming = string.sub(state.incoming, len + 2)
            if kind == "p" and state.holding then
            else
                handle_typed(sock, state, kind, body)
            end
        end
    end
end

local listener = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(self, sock)
        local state = {
            incoming = "",
            startup = {},
            startup_done = false,
            auth_mode = server.auth_mode,
            expected_user = server.expected_user,
            expected_pass = server.expected_pass,
            statements = {},
            portals = {},
            waiting_auth = nil,
            ready = false,
        }
        conns[sock] = state
        server.handshake_count = server.handshake_count + 1
        sock:on_data(function(conn, chunk)
            state.incoming = state.incoming .. chunk
            process_incoming(sock, state)
        end)
        sock:on_close(function()
            conns[sock] = nil
        end)
        sock:on_error(function()
            conns[sock] = nil
        end)
    end,
})
assert(listener ~= nil, "listener failed")

local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local function await_query(client, sql, params, options)
    return selenite.util.await(function()
        local request, err = client:query(sql, params, options)
        assert(request ~= nil, tostring(err))
        return request:await()
    end, 5.0)
end

local function connect_client(url, options)
    local client, err = selenite.sql.postgres.connect(url, options)
    assert(client ~= nil, "connect failed: " .. tostring(err))
    assert(pump_until(function()
        return client:is_connected()
    end, 5.0), "client did not connect: " .. tostring(client:status()))
    return client
end

assert(selenite.sql ~= nil and selenite.sql.postgres ~= nil, "selenite.sql.postgres missing")
assert(type(selenite.sql.postgres.connect) == "function", "connect missing")

local bad_cases = {
    { "not-a-url", "invalid_argument" },
    { "mysql://u:p@127.0.0.1:1/db", "invalid_argument" },
    { "postgres://u:p@127.0.0.1:1/db?unknown=1", "invalid_argument" },
    { "postgres://u:p@127.0.0.1:1/db?sslmode=allow", "invalid_argument" },
    { "postgres://u:p@127.0.0.1:1/db?sslmode=verify-ca", "invalid_argument" },
}
for i = 1, #bad_cases do
    local c, e = selenite.sql.postgres.connect(bad_cases[i][1])
    assert(c == nil and e == bad_cases[i][2], "bad case " .. i .. ": " .. tostring(e))
end
local c0, e0 = selenite.sql.postgres.connect("postgres://:pass@127.0.0.1:1/db")
assert(c0 == nil and e0 == "invalid_argument", "missing username: " .. tostring(e0))
local c1, e1 = selenite.sql.postgres.connect("postgres://u:p@127.0.0.1:1/db?sslmode=disable", { ca_pem = "x" })
assert(c1 == nil and e1 == "tls_config", "tls config conflict: " .. tostring(e1))
local c2, e2 = selenite.sql.postgres.connect("postgres://u:p@127.0.0.1:1/db", { verify_tls = 1 })
assert(c2 == nil and e2 == "invalid_argument", "bad option type: " .. tostring(e2))
local c3, e3 = selenite.sql.postgres.connect("postgres://u:p@127.0.0.1:1/db", { application_name = 5 })
assert(c3 == nil and e3 == "invalid_argument", "bad application name: " .. tostring(e3))

server.auth_mode = "cleartext"
local wrong_code = nil
local wrong_client = selenite.sql.postgres.connect("postgres://user:wrong@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_error = function(_, e)
        wrong_code = e.code
    end,
})
assert(wrong_client ~= nil, "wrong pass client creation")
assert(pump_until(function()
    return wrong_code ~= nil
end, 5.0), "wrong password should report auth_error")
assert(wrong_code == "auth_error", "wrong password code: " .. tostring(wrong_code))
assert(pump_until(function()
    return wrong_client:status() == "disconnected"
end, 2.0), "wrong password client disconnected")

local clear_client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/mydb", {
    application_name = "myapp",
})
assert(server.last_startup.user == "user" and server.last_startup.database == "mydb", "startup user/db")
assert(server.last_startup.application_name == "myapp", "startup application_name")
assert(server.last_startup.client_encoding == "UTF8", "startup encoding")
clear_client:close()

server.auth_mode = "md5"
server.last_password = nil
local md5_client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db")
assert(server.last_password == MD5_PASS, "md5 password mismatch: " .. tostring(server.last_password))
md5_client:close()
server.auth_mode = "trust"

local events = {}
local notices = {}
local client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT), {
    on_connect = function(self)
        events[#events + 1] = "connect:" .. self:driver()
    end,
    on_notice = function(_, notice)
        notices[#notices + 1] = notice
    end,
    on_error = function(_, e)
        events[#events + 1] = "error:" .. tostring(e.code)
    end,
})
assert(events[1] == "connect:postgres", "on_connect not called first")
assert(client:status() == "connected" and client:is_connected(), "status connected")
assert(client:driver() == "postgres", "driver name")
assert(client:id() ~= nil, "client id")
local info = client:info()
assert(info ~= nil and info.server_version == "16.4", "server version info")
assert(info.backend_pid == 1234 and info.database == nil, "backend pid info")
assert(info.server_encoding == "UTF8" and info.client_encoding == "UTF8", "encoding info")
assert(info.parameters ~= nil and info.parameters.server_version == "16.4", "parameters table")
assert(server.last_startup.database == "user", "default database is user")

local bad_sql, bad_sql_err = client:query(12)
assert(bad_sql == nil and bad_sql_err == "invalid_argument", "non-string sql")
local bad_sql2, bad_sql2_err = client:query("SELECT 1", { a = 1, 2 })
assert(bad_sql2 == nil and bad_sql2_err == "invalid_argument", "mixed params/options")
local bad_sql3, bad_sql3_err = client:query("SELECT 1", 5)
assert(bad_sql3 == nil and bad_sql3_err == "invalid_argument", "scalar param")
local bad_sql4, bad_sql4_err = client:query("SELECT 1", nil, { row_mode = "bogus" })
assert(bad_sql4 == nil and bad_sql4_err == "invalid_argument", "bad row mode")
local bad_sql5, bad_sql5_err = client:query("SELECT 1", nil, { decode = "yes" })
assert(bad_sql5 == nil and bad_sql5_err == "invalid_argument", "bad decode type")
local bad_sql6, bad_sql6_err = client:query("SELECT 1", { function() end })
assert(bad_sql6 == nil and bad_sql6_err == "invalid_argument", "bad param type")
local bad_sql7, bad_sql7_err = client:query("SELECT 1", { 1 }, { max_rows = 0 })
assert(bad_sql7 == nil and bad_sql7_err == "invalid_argument", "bad max_rows")
local bad_sql8, bad_sql8_err = client:query("SELECT 1", { [1] = 1, [3] = 3 })
assert(bad_sql8 == nil and bad_sql8_err == "invalid_argument", "sparse params")
assert(#events == 1, "no unexpected events")

local result = assert(await_query(client, "SELECT 7"))
assert(result[1].value == 7, "simple select")
assert(#result == 1, "result length")
assert(result.command == "SELECT 1" and result.row_count == 1, "result metadata")
assert(result.columns[1].name == "value" and result.columns[1].type_id == 23, "column metadata")
assert(result.columns[1].format == "text" and result.columns[1].type == "int4", "column type metadata")
assert(result.transaction_status == "idle", "transaction status idle")
assert(client:escape("O'Reilly") == "O''Reilly", "postgres escape quote")
assert(client:escape("a\\b") == "a\\b", "postgres escape backslash default")
local escape_bad, escape_bad_err = client:escape(5)
assert(escape_bad == nil and escape_bad_err == "invalid_argument", "postgres escape non-string")
local escape_nul, escape_nul_err = client:escape("a\0b")
assert(escape_nul == nil and escape_nul_err == "invalid_argument", "postgres escape nul")
assert(await_query(client, "SET standard_conforming_strings = off") ~= nil, "postgres set standard_conforming_strings off")
assert(client:escape("a\\b") == "a\\\\b", "postgres escape backslash off")
assert(client:info().parameters.standard_conforming_strings == "off", "postgres parameter status updated")
assert(await_query(client, "SET standard_conforming_strings = on") ~= nil, "postgres set standard_conforming_strings on")
assert(client:escape("a\\b") == "a\\b", "postgres escape backslash restored")
assert(rawget(result, "command") == nil and rawget(result, "columns") == nil, "metadata hidden from raw access")
local result_keys = 0
for key in pairs(result) do
    assert(key == 1, "result hash key leaked")
    result_keys = result_keys + 1
end
assert(result_keys == 1, "pairs saw metadata")
local encoded, encode_err = selenite.codecs.json.encode(result)
assert(encode_err == nil and encoded:sub(1, 1) == "[" and not encoded:find("command", 1, true), "json result leaked metadata: " .. tostring(encoded))

local typed = assert(await_query(client, "SELECT TYPES"))
local row = typed[1]
assert(row.b == true, "bool true")
assert(row.i2 == 42, "int2 number")
assert(row.i8 == "9007199254740993", "big int string: " .. tostring(row.i8))
assert(row.f == 1.5, "float number")
assert(row.num == "123.450", "numeric string")
assert(row.bin == "\0\1\2", "bytea bytes")
assert(row.txt == "ada", "text")
assert(row.nul == selenite.sql.null, "null sentinel")
assert(row.nan ~= row.nan, "NaN value")
assert(row.inf == -math.huge, "negative infinity")
assert(row.ts == "2024-01-02 03:04:05+00", "timestamp string")

local raw = assert(await_query(client, "SELECT TYPES", nil, { decode = false }))
assert(raw[1].b == "t", "decode false bool")
assert(raw[1].i2 == "42", "decode false int")
assert(raw[1].bin == "\\x000102", "decode false bytea")
assert(raw[1].nul == selenite.sql.null, "decode false null")

local arrays = assert(await_query(client, "SELECT TYPES", nil, { row_mode = "array" }))
assert(arrays[1][1] == true and arrays[1][3] == "9007199254740993", "array row mode")

local dup_named = assert(await_query(client, "SELECT DUPLICATE"))
assert(dup_named[1].value == 2, "named duplicate last wins")
local dup_array = assert(await_query(client, "SELECT DUPLICATE", nil, { row_mode = "array" }))
assert(dup_array[1][1] == 1 and dup_array[1][2] == 2, "array duplicate preserved")

local param_result = assert(await_query(client, "SELECT $1::int", { 42 }))
assert(param_result[1].value == 42, "param query")
local text_param = assert(await_query(client, "SELECT $1::text", { "hello" }))
assert(text_param[1].value == "hello", "text param")
local null_param = assert(await_query(client, "SELECT $1::text", { selenite.sql.null }))
assert(null_param[1].value == selenite.sql.null, "null param")
local bytes_param = assert(await_query(client, "SELECT $1::bytea", { selenite.sql.bytes("\0\1\2") }))
assert(bytes_param[1].value == "\0\1\2", "bytes param encoded as bytea")

local bad_multi, bad_multi_err = await_query(client, "SELECT 11; SELECT 22")
assert(bad_multi == nil and bad_multi_err ~= nil, "multi without option should error")
assert(bad_multi_err.sqlstate == "42601", "multi error sqlstate: " .. tostring(bad_multi_err.sqlstate))

local multi_client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    multi_statements = true,
})
local multi_result, multi_err = await_query(multi_client, "SELECT 11; SELECT 22")
assert(multi_result ~= nil, "multi: " .. tostring(multi_err and multi_err.message))
assert(multi_result ~= nil and #multi_result == 2, "multi results count")
assert(multi_result[1][1].value == 11 and multi_result[2][1].value == 22, "multi values")
assert(multi_result.row_count == nil and multi_result.columns == nil, "multi top-level metadata absent")
assert(multi_result[1].row_count == 1 and multi_result[2].row_count == 1, "multi inner metadata")
multi_client:close()

local stmt, stmt_err = client:prepare("SELECT $1::int")
assert(stmt ~= nil, "prepare failed: " .. tostring(stmt_err))
assert(stmt:sql() == "SELECT $1::int", "statement sql")
local stmt_ready = assert(selenite.util.await(function()
    return stmt:await()
end, 5.0))
assert(stmt_ready == true, "statement await")
assert(stmt:param_count() == 1 and stmt:column_count() == 1, "statement counts")
local stmt_result, stmt_err2 = selenite.util.await(function()
    return stmt:execute({ 9 }):await()
end, 5.0)
assert(stmt_result ~= nil, "statement execute: " .. tostring(stmt_err2 and stmt_err2.message))
assert(stmt_result[1].value == 9, "prepared execute")
local queued_req, queued_err = stmt:execute({ 12 })
assert(queued_req ~= nil, "queued execute: " .. tostring(queued_err))
local queued_result = assert(selenite.util.await(function()
    return queued_req:await()
end, 5.0))
assert(queued_result[1].value == 12, "second execute")
local bad_param, bad_param_err = stmt:execute({ 1, 2 })
assert(bad_param == nil and bad_param_err == "invalid_argument", "param count mismatch")
assert(stmt:close() == true, "statement close true")
assert(stmt:close() == false, "statement close false")
local closed_req, closed_err = stmt:execute({ 1 })
assert(closed_req == nil and closed_err == "closed", "execute after close")

local queued_stmt = client:prepare("SELECT $1::int")
local queued_one = queued_stmt:execute({ 21 })
local queued_two = queued_stmt:execute({ 22 })
assert(queued_one ~= nil and queued_two ~= nil, "queued executes accepted")
local queued_one_res = assert(selenite.util.await(function()
    return queued_one:await()
end, 5.0))
local queued_two_res = assert(selenite.util.await(function()
    return queued_two:await()
end, 5.0))
assert(queued_one_res[1].value == 21 and queued_two_res[1].value == 22, "queued execute results")
queued_stmt:close()

local err_res, err = await_query(client, "SELECT ERROR")
assert(err_res == nil and err ~= nil, "server error")
assert(err.code == "sql_error" and err.message == "duplicate key value violates unique constraint", "error message")
assert(err.sqlstate == "23505" and err.severity == "ERROR", "error fields")
assert(err.detail == "Key (id)=(1) already exists." and err.hint == "Use another id", "error detail/hint")
assert(err.position == "12" and err.where == "PL/pgSQL", "error position/where")
assert(err.schema == "public" and err.table == "users" and err.column == "id", "error relation fields")
assert(err.data_type == "integer" and err.constraint == "users_pkey", "error data/constraint")
assert(err.driver == "postgres" and err.module == "sql", "error module")

notices = {}
local notice_res, notice_err = await_query(client, "SELECT NOTICE")
assert(notice_res ~= nil, "notice query: " .. tostring(notice_err and notice_err.message))
assert(notice_res[1].value == 1, "notice result")
assert(#notice_res.notices == 1 and notice_res.notices[1].message == "hello notice", "notice table")
assert(#notices == 1 and notices[1].severity == "NOTICE", "on_notice callback")

local callback_result = nil
local callback_req = client:query("SELECT 5")
assert(callback_req:on_response(function(value)
    callback_result = value
end) == callback_req, "on_response returns request")
assert(pump_until(function()
    return callback_result ~= nil
end, 5.0), "on_response not called")
assert(callback_result[1].value == 5, "callback result")
local callback_err = nil
local err_req = client:query("SELECT ERROR")
assert(err_req:on_error(function(e)
    callback_err = e
end) == err_req, "on_error returns request")
assert(pump_until(function()
    return callback_err ~= nil
end, 5.0), "on_error not called")
assert(callback_err.code == "sql_error" and callback_err.sqlstate == "23505", "callback error")

local option_result = nil
local option_err = nil
client:query("SELECT 6", nil, {
    on_response = function(value)
        option_result = value
    end,
    on_error = function(e)
        option_err = e
    end,
})
collectgarbage("collect")
assert(pump_until(function()
    return option_result ~= nil or option_err ~= nil
end, 5.0), "option on_response not called")
assert(option_err == nil and option_result[1].value == 6, "option callback result")
local method_result = nil
client:query("SELECT 7"):on_response(function(value)
    method_result = value
end)
collectgarbage("collect")
assert(pump_until(function()
    return method_result ~= nil
end, 5.0), "method on_response not called")
assert(method_result[1].value == 7, "method callback result")

local prepare_ok = nil
local prepare_err = nil
local cb_stmt = client:prepare("SELECT 1", {
    on_response = function(ok)
        prepare_ok = ok
    end,
    on_error = function(e)
        prepare_err = e
    end,
})
assert(cb_stmt ~= nil, "callback prepare handle")
assert(pump_until(function()
    return prepare_ok ~= nil or prepare_err ~= nil
end, 5.0), "prepare callback not called")
assert(prepare_err == nil and prepare_ok == true, "prepare callback success")
cb_stmt:close()

local begin_ok = nil
local begin_err = nil
local cb_tx = client:transaction()
assert(cb_tx:on_response(function(ok)
    begin_ok = ok
end) == cb_tx, "transaction on_response returns transaction")
assert(cb_tx:on_error(function(e)
    begin_err = e
end) == cb_tx, "transaction on_error returns transaction")
assert(pump_until(function()
    return begin_ok ~= nil or begin_err ~= nil
end, 5.0), "begin callback not called")
assert(begin_err == nil and begin_ok == true, "begin callback success")
local commit_result = nil
local commit_err = nil
cb_tx:commit({
    on_response = function(value)
        commit_result = value
    end,
    on_error = function(e)
        commit_err = e
    end,
})
collectgarbage("collect")
assert(pump_until(function()
    return commit_result ~= nil or commit_err ~= nil
end, 5.0), "commit callback not called")
assert(commit_err == nil and commit_result.command == "COMMIT", "commit callback success")
assert(pump_until(function()
    return client:transaction_status() == "idle"
end, 1.0), "callback transaction idle")

local tx = client:transaction()
assert(tx:status() == "starting" and tx:is_active(), "tx starting")
assert(selenite.util.await(function()
    return tx:await()
end, 5.0) == true, "tx await")
assert(pump_until(function()
    return client:transaction_status() == "transaction"
end, 1.0), "transaction status in trans")
local busy_req, busy_err = client:query("SELECT 1")
assert(busy_req == nil and busy_err == "busy", "client busy during tx")
local busy_prep, busy_prep_err = client:prepare("SELECT 1")
assert(busy_prep == nil and busy_prep_err == "busy", "prepare busy")
local busy_tx, busy_tx_err = client:transaction()
assert(busy_tx == nil and busy_tx_err == "busy", "transaction busy")
local tx_q = assert(selenite.util.await(function()
    return tx:query("SELECT 3"):await()
end, 5.0))
assert(tx_q[1].value == 3, "tx query")
local tx_commit = assert(selenite.util.await(function()
    return tx:commit():await()
end, 5.0))
assert(tx_commit.command == "COMMIT", "commit command")
assert(tx:status() == "closed", "tx closed")
assert(pump_until(function()
    return client:transaction_status() == "idle"
end, 1.0), "transaction status idle after commit")
local tx_after, tx_after_err = tx:query("SELECT 1")
assert(tx_after == nil and tx_after_err == "closed", "tx query after commit")
local tx_commit2, tx_commit2_err = tx:commit()
assert(tx_commit2 == nil and tx_commit2_err == "closed", "tx second commit")

local tx2 = client:transaction()
local tx2_failed_query = selenite.util.await(function()
    local ok, err = tx2:await()
    assert(ok, tostring(err and err.message))
    return tx2:query("SELECT ERROR"):await()
end, 5.0)
assert(tx2_failed_query == nil, "tx error expected")
assert(pump_until(function()
    return tx2:status() == "active" and client:transaction_status() == "failed"
end, 2.0), "transaction failed state")
local tx2_rollback = assert(selenite.util.await(function()
    return tx2:rollback():await()
end, 5.0))
assert(tx2_rollback.command == "ROLLBACK", "rollback command")
assert(tx2:status() == "closed", "tx2 closed")
assert(pump_until(function()
    return client:transaction_status() == "idle"
end, 1.0), "transaction idle after rollback")

local tx3 = client:transaction()
assert(selenite.util.await(function()
    return tx3:await()
end, 5.0) == true, "tx3 await")
assert(tx3:close() == true, "tx3 close rollback")
assert(pump_until(function()
    return tx3:status() == "closed" and client:transaction_status() == "idle"
end, 2.0), "tx3 closed")

local notice_capture = nil
local notice_req = client:query("SELECT NOTICE")
assert(notice_req:on_response(function(value)
    notice_capture = value
end) == notice_req, "notice request")
assert(pump_until(function()
    return notice_capture ~= nil
end, 5.0), "notice query completion")
assert(notice_capture[1].value == 1 and #notice_capture.notices == 1, "notice query result")

local hold_req, hold_err = client:query("SELECT HOLD")
assert(hold_req ~= nil, "hold query: " .. tostring(hold_err))
assert(pump_until(function()
    return server.held ~= nil
end, 2.0), "hold query reached mock")
local cancel_pending = hold_req:cancel()
assert(cancel_pending == true, "cancel pending request")
assert(hold_req:cancel() == false, "second cancel false")
assert(hold_req:close() == false, "close after cancel false")
release_held()
assert(pump_until(function()
    return client:status() == "connected"
end, 2.0), "client remains connected after cancel")
local after_cancel = assert(await_query(client, "SELECT 8"))
assert(after_cancel[1].value == 8, "connection usable after cancel")

local tls_error_code = nil
local tls_client, tls_connect_err = selenite.sql.postgres.connect("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db?sslmode=require", {
    on_error = function(_, e)
        if e.code == "tls_error" then
            tls_error_code = e.code
        end
    end,
})
if tls_client == nil then
    assert(tls_connect_err == "tls_unavailable", "tls require unavailable: " .. tostring(tls_connect_err))
else
    assert(pump_until(function()
        return tls_error_code ~= nil
    end, 5.0), "sslmode require should report tls_error")
    assert(tls_client:status() == "disconnected", "tls client disconnected after tls error")
end

local timeout_events = {}
local timeout_client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_error = function(_, e)
        timeout_events[#timeout_events + 1] = "error:" .. e.code
    end,
    on_disconnect = function(_, e)
        timeout_events[#timeout_events + 1] = "disconnect:" .. e.code
    end,
})
local timeout_req, timeout_req_err = timeout_client:query("SELECT HOLD", nil, { timeout_ms = 40 })
assert(timeout_req ~= nil, "timeout query: " .. tostring(timeout_req_err))
local timeout_res, timeout_err = selenite.util.await(function()
    return timeout_req:await()
end, 3.0)
assert(timeout_res == nil and timeout_err ~= nil and timeout_err.code == "timeout", "query timeout error")
assert(pump_until(function()
    return timeout_client:status() == "disconnected"
end, 2.0), "timeout disconnects connection")
assert(pump_until(function()
    local has_error, has_disconnect = false, false
    for i = 1, #timeout_events do
        if timeout_events[i] == "error:timeout" then has_error = true end
        if timeout_events[i] == "disconnect:timeout" then has_disconnect = true end
    end
    return has_error and has_disconnect
end, 2.0), "timeout events: " .. table.concat(timeout_events, ","))
server.held = nil

local drop_errors = {}
local drop_client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_disconnect = function(_, e)
        drop_errors[#drop_errors + 1] = e.code
    end,
})
local drop_req, drop_req_err = drop_client:query("SELECT DROP")
assert(drop_req ~= nil, "drop query: " .. tostring(drop_req_err))
local drop_res, drop_err = selenite.util.await(function()
    return drop_req:await()
end, 5.0)
assert(drop_res == nil and drop_err ~= nil and drop_err.code == "connection_closed", "drop error")
assert(pump_until(function()
    return drop_client:status() == "disconnected"
end, 2.0), "drop disconnects client")
assert(pump_until(function()
    return #drop_errors > 0
end, 2.0), "on_disconnect called on drop")

local reconnect_calls = {}
local reconnect_client = connect_client("postgres://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    reconnect = true,
    reconnect_delay_ms = 20,
    on_reconnect = function()
        reconnect_calls[#reconnect_calls + 1] = "options"
    end,
})
assert(reconnect_client:on_reconnect(function()
    reconnect_calls[#reconnect_calls + 1] = "method"
end) == reconnect_client, "on_reconnect returns client")
assert(reconnect_client:on_connect(false) == reconnect_client, "on_connect clear returns client")
assert(reconnect_client:on_disconnect(nil) == reconnect_client, "on_disconnect clear returns client")
assert(reconnect_client:on_error(false) == reconnect_client, "on_error clear returns client")
assert(reconnect_client:on_notice(nil) == reconnect_client, "on_notice clear returns client")
local reconnect_req, reconnect_req_err = reconnect_client:query("SELECT DROP")
assert(reconnect_req ~= nil, "reconnect drop query: " .. tostring(reconnect_req_err))
local reconnect_res, reconnect_err = selenite.util.await(function()
    return reconnect_req:await()
end, 5.0)
assert(reconnect_res == nil and reconnect_err ~= nil and reconnect_err.code == "connection_closed", "reconnect drop error")
assert(pump_until(function()
    return #reconnect_calls > 0 and reconnect_client:is_connected()
end, 5.0), "client did not reconnect")
local after_reconnect = assert(await_query(reconnect_client, "SELECT 7"))
assert(after_reconnect[1].value == 7, "query after reconnect")
assert(#reconnect_calls == 1 and reconnect_calls[1] == "method", "on_reconnect method callback")
assert(reconnect_client:on_reconnect(false) == reconnect_client, "on_reconnect clear returns client")
local reconnect_req2, reconnect_req2_err = reconnect_client:query("SELECT DROP")
assert(reconnect_req2 ~= nil, "second reconnect drop query: " .. tostring(reconnect_req2_err))
local reconnect_res2, reconnect_err2 = selenite.util.await(function()
    return reconnect_req2:await()
end, 5.0)
assert(reconnect_res2 == nil and reconnect_err2 ~= nil and reconnect_err2.code == "connection_closed", "second reconnect drop error")
assert(pump_until(function()
    return reconnect_client:is_connected()
end, 5.0), "client did not reconnect after callback clear")
local after_reconnect2 = assert(await_query(reconnect_client, "SELECT 7"))
assert(after_reconnect2[1].value == 7, "query after second reconnect")
assert(#reconnect_calls == 1, "cleared on_reconnect not called")
reconnect_client:close()
local closed_on_error, closed_on_error_err = reconnect_client:on_error(function() end)
assert(closed_on_error == nil and closed_on_error_err == "closed", "on_error after close")

local manual_connect_calls = 0
local manual_disconnect_calls = 0
assert(client:on_connect(function()
    manual_connect_calls = manual_connect_calls + 1
end) == client, "on_connect returns client")
assert(client:on_disconnect(function()
    manual_disconnect_calls = manual_disconnect_calls + 1
end) == client, "on_disconnect returns client")
assert(client:disconnect() == true, "disconnect returns true")
assert(client:disconnect() == false, "second disconnect returns false")
assert(client:status() == "disconnected", "disconnect status")
local disconnected_query, disconnected_query_err = client:query("SELECT 1")
assert(disconnected_query == nil and disconnected_query_err == "not_connected", "query while disconnected")
assert(client:connect() == true, "connect returns true")
assert(client:connect() == false, "second connect returns false")
assert(pump_until(function()
    return client:is_connected()
end, 5.0), "client did not reconnect after disconnect")
assert(manual_connect_calls == 1, "manual connect callback")
assert(manual_disconnect_calls == 0, "manual disconnect callback")
local after_manual_connect = assert(await_query(client, "SELECT 7"))
assert(after_manual_connect[1].value == 7, "query after manual connect")

assert(client:close() == true, "client close true")
assert(client:close() == false, "client close false")
local closed_query, closed_query_err = client:query("SELECT 1")
assert(closed_query == nil and closed_query_err == "closed", "query after close")
local closed_info, closed_info_err = client:info()
assert(closed_info == nil and closed_info_err == "closed", "info after close")
local closed_connect, closed_connect_err = client:connect()
assert(closed_connect == nil and closed_connect_err == "closed", "connect after close")
assert(client:disconnect() == false, "disconnect after close")

listener:close()
print("E2E_POSTGRES_OK")
