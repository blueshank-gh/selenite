local unpack = table.unpack or unpack

local function u16le(n)
    n = n % 65536
    return string.char(n % 256, math.floor(n / 256) % 256)
end

local function u24le(n)
    return string.char(n % 256, math.floor(n / 256) % 256, math.floor(n / 65536) % 256)
end

local function u32le(n)
    n = n % 4294967296
    return string.char(n % 256, math.floor(n / 256) % 256, math.floor(n / 65536) % 256, math.floor(n / 16777216) % 256)
end

local function u64le(n)
    local out = {}
    for i = 1, 8 do
        out[i] = string.char(n % 256)
        n = math.floor(n / 256)
    end
    return table.concat(out)
end

local function read_u16le(s, pos)
    local a, b = string.byte(s, pos, pos + 1)
    return a + b * 256, pos + 2
end

local function read_u24le(s, pos)
    local a, b, c = string.byte(s, pos, pos + 2)
    return a + b * 256 + c * 65536, pos + 3
end

local function read_u32le(s, pos)
    local a, b, c, d = string.byte(s, pos, pos + 3)
    return a + b * 256 + c * 65536 + d * 16777216, pos + 4
end

local function read_u64le(s, pos)
    local value = 0
    local mult = 1
    for i = 0, 7 do
        value = value + string.byte(s, pos + i) * mult
        mult = mult * 256
    end
    return value, pos + 8
end

local function lenenc_int(n)
    if n < 251 then
        return string.char(n)
    elseif n <= 65535 then
        return "\252" .. u16le(n)
    elseif n <= 16777215 then
        return "\253" .. u24le(n)
    end
    return "\254" .. u64le(n)
end

local function read_lenenc_int(s, pos)
    local first = string.byte(s, pos)
    if first < 251 then
        return first, pos + 1
    elseif first == 252 then
        return read_u16le(s, pos + 1)
    elseif first == 253 then
        return read_u24le(s, pos + 1)
    elseif first == 254 then
        return read_u64le(s, pos + 1)
    end
    return nil, pos + 1
end

local function lenenc_str(s)
    return lenenc_int(#s) .. s
end

local function packet(seq, payload)
    return u24le(#payload) .. string.char(seq) .. payload
end

local function ok_packet(affected, insert_id, status)
    return "\0" .. lenenc_int(affected or 0) .. lenenc_int(insert_id or 0) .. u16le(status or 0) .. u16le(0)
end

local function eof_packet(status, warnings)
    return "\254" .. u16le(warnings or 0) .. u16le(status or 0)
end

local function err_packet(errno, sqlstate, message)
    return "\255" .. u16le(errno) .. "#" .. sqlstate .. message
end

local function column_def_full(name, type_code, flags, charset, length, decimals)
    local body = lenenc_str("def") .. lenenc_str("db") .. lenenc_str("t") .. lenenc_str("t") .. lenenc_str(name) .. lenenc_str(name)
    body = body .. string.char(0x0c) .. u16le(charset or 33) .. u32le(length or 11) .. string.char(type_code)
        .. u16le(flags or 0) .. string.char(decimals or 0) .. "\0\0"
    return body
end

local NULL_VALUE = {}

local function text_row(values, count)
    local out = ""
    for i = 1, count or #values do
        local value = values[i]
        if value == NULL_VALUE or value == nil then
            out = out .. "\251"
        else
            out = out .. lenenc_str(tostring(value))
        end
    end
    return out
end

local function build_resultset(columns, rows, more_results, start_seq)
    local out = ""
    local seq = start_seq or 1
    out = out .. packet(seq, lenenc_int(#columns))
    seq = seq + 1
    for i = 1, #columns do
        local column = columns[i]
        out = out .. packet(seq, column_def_full(column.name, column.type_code, column.flags, column.charset, column.length, column.decimals))
        seq = seq + 1
    end
    out = out .. packet(seq, eof_packet(0))
    seq = seq + 1
    for i = 1, #rows do
        out = out .. packet(seq, rows[i])
        seq = seq + 1
    end
    out = out .. packet(seq, eof_packet(more_results and 0x0008 or 0))
    seq = seq + 1
    return out, seq
end

local PORT = 19782
local conns = {}
local next_stmt_id = 1
local server = {
    stats = { prepare = 0, execute = 0, close = 0, query = 0, connects = 0 },
    handshake_plugin = "mysql_native_password",
    auth_switch = false,
    caching_fast = false,
    held = nil,
}

local function release_held()
    local held = server.held
    server.held = nil
    if held then
        local out = build_resultset({ { name = "value", type_code = 3 } }, { text_row({ "99" }, 1) })
        held.sock:send(out)
    end
end

local function parse_execute_params(payload, param_count)
    local params = {}
    if param_count == 0 then
        return params
    end
    local pos = 2 + 4 + 1 + 4
    local bitmap_len = math.ceil(param_count / 8)
    local bitmap = string.sub(payload, pos, pos + bitmap_len - 1)
    pos = pos + bitmap_len
    local bound = string.byte(payload, pos)
    pos = pos + 1
    if bound ~= 1 then
        return params
    end
    local types = {}
    for i = 1, param_count do
        types[i] = string.byte(payload, pos)
        pos = pos + 2
    end
    for i = 1, param_count do
        local byte = string.byte(bitmap, math.floor((i - 1) / 8) + 1) or 0
        if math.floor(byte / (2 ^ ((i - 1) % 8))) % 2 == 1 then
            params[i] = { kind = "null" }
        else
            local type_code = types[i]
            if type_code == 1 then
                params[i] = { kind = "int", value = string.byte(payload, pos) }
                pos = pos + 1
            elseif type_code == 8 then
                local value
                value, pos = read_u64le(payload, pos)
                params[i] = { kind = "int", value = value }
            elseif type_code == 5 then
                local raw
                local b1, b2, b3, b4, b5, b6, b7, b8 = string.byte(payload, pos, pos + 7)
                raw = { b1, b2, b3, b4, b5, b6, b7, b8 }
                pos = pos + 8
                params[i] = { kind = "double", bytes = string.char(unpack(raw)) }
            else
                local length
                length, pos = read_lenenc_int(payload, pos)
                local text = string.sub(payload, pos, pos + length - 1)
                pos = pos + length
                params[i] = { kind = type_code == 252 and "bytes" or "text", text = text }
            end
        end
    end
    return params
end

local function handle_command(sock, state, payload)
    local cmd = string.byte(payload, 1)
    if cmd == 1 then
        sock:close()
        return
    end
    if cmd == 3 then
        server.stats.query = server.stats.query + 1
        local sql = string.sub(payload, 2)
        local upper = string.upper(sql)
        if string.find(upper, "HOLD", 1, true) then
            server.held = { sock = sock, state = state }
            return
        end
        if string.find(upper, "DROP", 1, true) then
            sock:close()
            return
        end
        if string.find(upper, "ERROR", 1, true) then
            sock:send(packet(1, err_packet(1062, "23000", "mock dup")))
            return
        end
        if string.find(upper, "NO_BACKSLASH", 1, true) then
            state.no_backslash = string.find(upper, "^%s*SET") ~= nil
            sock:send(packet(1, ok_packet(0, 0, state.no_backslash and 0x0200 or 0)))
            return
        end
        if string.find(upper, "^%s*START TRANSACTION") then
            sock:send(packet(1, ok_packet(0, 0, 1)))
            return
        end
        if string.find(upper, "^%s*COMMIT") or string.find(upper, "^%s*ROLLBACK") then
            sock:send(packet(1, ok_packet(0, 0, 0)))
            return
        end
        if string.find(upper, "^%s*INSERT") then
            sock:send(packet(1, ok_packet(3, 99, 0)))
            return
        end
        if string.find(upper, "TYPES", 1, true) then
            local columns = {
                { name = "id", type_code = 3 },
                { name = "big", type_code = 8, flags = 0x20 },
                { name = "amount", type_code = 246 },
                { name = "ratio", type_code = 5 },
                { name = "payload", type_code = 252, flags = 0x80 + 0x10 },
                { name = "name", type_code = 253 },
                { name = "missing", type_code = 252, flags = 0x80 + 0x10 },
                { name = "created", type_code = 10 },
                { name = "meta", type_code = 245 },
            }
            local row = text_row({ "42", "9007199254740993", "123.450", "1.5", "\0\1\2", "ada", NULL_VALUE, "2024-01-02", "{\"a\":1}" }, 9)
            local out = build_resultset(columns, { row })
            sock:send(out)
            return
        end
        if string.find(upper, "DUPLICATE", 1, true) then
            local columns = { { name = "value", type_code = 3 }, { name = "value", type_code = 3 } }
            local row = text_row({ "1", "2" }, 2)
            sock:send((build_resultset(columns, { row })))
            return
        end
        if string.find(upper, "MULTI", 1, true) or string.find(sql, ";", 1, true) then
            local out1, next_seq = build_resultset({ { name = "value", type_code = 3 } }, { text_row({ "11" }, 1) }, true)
            local out2 = build_resultset({ { name = "value", type_code = 3 } }, { text_row({ "22" }, 1) }, false, next_seq)
            sock:send(out1 .. out2)
            return
        end
        if string.find(upper, "^%s*SELECT") then
            local value = "1"
            local m = string.match(sql, "SELECT%s+(%d+)")
            if m then
                value = m
            end
            local columns = { { name = "value", type_code = 3 } }
            sock:send((build_resultset(columns, { text_row({ value }, 1) })))
            return
        end
        sock:send(packet(1, ok_packet(1, 0, 0)))
        return
    end
    if cmd == 0x16 then
        server.stats.prepare = server.stats.prepare + 1
        local sql = string.sub(payload, 2)
        local id = next_stmt_id
        next_stmt_id = next_stmt_id + 1
        local _, count = string.gsub(sql, "%?", "")
        local param_count = count
        local upper = string.upper(sql)
        local binary_types = string.find(upper, "BINARY TYPES", 1, true) ~= nil
        local column_count = binary_types and 9 or (string.find(upper, "^%s*SELECT") and 1 or 0)
        state.prepared[id] = { sql = sql, param_count = param_count, binary_types = binary_types }
        local out = ""
        out = out .. packet(1, "\0" .. u32le(id) .. u16le(column_count) .. u16le(param_count) .. "\0" .. u16le(0))
        local seq = 2
        if param_count > 0 then
            out = out .. packet(seq, column_def_full("?", 253))
            seq = seq + 1
            out = out .. packet(seq, eof_packet(0))
            seq = seq + 1
        end
        if column_count > 0 then
            if binary_types then
                local defs = {
                    { "i", 8, 0 }, { "u", 8, 0x20 }, { "d", 5, 0 }, { "n", 246, 0 }, { "dt", 12, 0 },
                    { "tm", 11, 0 }, { "b", 252, 0x90 }, { "s", 253, 0 }, { "z", 252, 0x90 },
                }
                for i = 1, #defs do
                    out = out .. packet(seq, column_def_full(defs[i][1], defs[i][2], defs[i][3]))
                    seq = seq + 1
                end
            else
                out = out .. packet(seq, column_def_full("value", 3))
                seq = seq + 1
            end
            out = out .. packet(seq, eof_packet(0))
        end
        sock:send(out)
        return
    end
    if cmd == 0x17 then
        server.stats.execute = server.stats.execute + 1
        local id
        id, _ = read_u32le(payload, 2)
        local info = state.prepared[id]
        local sql = info and info.sql or ""
        if string.find(string.upper(sql), "ERROR", 1, true) then
            sock:send(packet(1, err_packet(1062, "23000", "mock prepared error")))
            return
        end
        if string.find(string.upper(sql), "^%s*INSERT") then
            sock:send(packet(1, ok_packet(3, 99, 0)))
            return
        end
        if info and info.binary_types then
            local columns = {
                { name = "i", type_code = 8 },
                { name = "u", type_code = 8, flags = 0x20 },
                { name = "d", type_code = 5 },
                { name = "n", type_code = 246 },
                { name = "dt", type_code = 12 },
                { name = "tm", type_code = 11 },
                { name = "b", type_code = 252, flags = 0x90 },
                { name = "s", type_code = 253 },
                { name = "z", type_code = 252, flags = 0x90 },
            }
            local bitmap = string.char(0, 4)
            local row = "\0" .. bitmap .. u64le(123456) .. string.rep("\255", 8)
                .. string.char(0, 0, 0, 0, 0, 0, 0xF8, 0x3F) .. lenenc_str("456.780")
                .. "\7" .. u16le(2024) .. string.char(3, 15, 12, 30, 45)
                .. "\8" .. "\1" .. u32le(0) .. string.char(2, 3, 4)
                .. lenenc_str("\0\1\2") .. lenenc_str("hello")
            local out = build_resultset(columns, { row })
            sock:send(out)
            return
        end
        local params = parse_execute_params(payload, info and info.param_count or 0)
        local value = 0
        if params[1] and params[1].value then
            value = params[1].value
        end
        local add = string.match(sql, "%+%s*(%d+)")
        if add then
            value = value + tonumber(add)
        end
        local column = { { name = "value", type_code = 3 } }
        local binary_row = "\0\0" .. u32le(value)
        sock:send((build_resultset(column, { binary_row })))
        return
    end
    if cmd == 0x19 then
        server.stats.close = server.stats.close + 1
        local id
        id, _ = read_u32le(payload, 2)
        state.prepared[id] = nil
        return
    end
end

local function handshake_payload(plugin)
    local caps = 1 + 4 + 8 + 512 + 8192 + 32768 + 65536 + 131072 + 262144 + 524288 + 2097152
    local low = caps % 65536
    local high = math.floor(caps / 65536)
    return "\10" .. "8.0.36-mock\0" .. u32le(1234) .. "12345678" .. "\0" .. u16le(low) .. string.char(45)
        .. u16le(0) .. u16le(high) .. string.char(21) .. string.rep("\0", 10) .. "abcdefghijkl\0" .. plugin .. "\0"
end

local function process_packets(sock, state)
    while true do
        if #state.incoming < 4 then
            break
        end
        local len = read_u24le(state.incoming, 1)
        if #state.incoming < 4 + len then
            break
        end
        local seq = string.byte(state.incoming, 4)
        local payload = string.sub(state.incoming, 5, 4 + len)
        state.incoming = string.sub(state.incoming, 5 + len)
        if state.auth_stage == "handshake" then
            if state.caching_fast then
                sock:send(packet(seq + 1, "\1\3") .. packet(seq + 2, ok_packet(0, 0, 0)))
                state.auth_stage = "done"
            elseif state.auth_switch then
                sock:send(packet(seq + 1, "\254mysql_native_password\0" .. "abcdefghijklmnopqrst\0"))
                state.auth_stage = "switch_wait"
            else
                sock:send(packet(seq + 1, ok_packet(0, 0, 0)))
                state.auth_stage = "done"
            end
        elseif state.auth_stage == "switch_wait" then
            sock:send(packet(seq + 1, ok_packet(0, 0, 0)))
            state.auth_stage = "done"
        else
            handle_command(sock, state, payload)
        end
    end
end

local listener = selenite.raw.tcp_listen("127.0.0.1", PORT, {
    on_accept = function(self, sock)
        local state = {
            incoming = "",
            prepared = {},
            auth_stage = "handshake",
            auth_switch = server.auth_switch,
            caching_fast = server.caching_fast,
        }
        conns[sock] = state
        server.stats.connects = server.stats.connects + 1
        sock:send(packet(0, handshake_payload(server.handshake_plugin)))
        sock:on_data(function(conn, chunk)
            state.incoming = state.incoming .. chunk
            process_packets(sock, state)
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
    local client, err = selenite.sql.mysql.connect(url, options)
    assert(client ~= nil, "connect failed: " .. tostring(err))
    assert(pump_until(function()
        return client:is_connected()
    end, 5.0), "client did not connect: " .. tostring(client:status()))
    return client
end

assert(selenite.sql ~= nil and selenite.sql.mysql ~= nil, "selenite.sql.mysql missing")
assert(type(selenite.sql.mysql.connect) == "function", "connect missing")

local bad_cases = {
    { "not-a-url", "invalid_argument" },
    { "redis://u:p@127.0.0.1:1/db", "invalid_argument" },
    { "mysql://u:p@127.0.0.1:1/db?unknown=1", "invalid_argument" },
    { "mysql://u:p@127.0.0.1:1/db?charset=nope", "invalid_argument" },
    { "mysql://u:p@127.0.0.1:1/db?ssl-mode=weird", "invalid_argument" },
    { "mysqls://u:p@127.0.0.1:1/db?ssl-mode=disabled", "invalid_argument" },
    { "mysql://u:p@127.0.0.1:1/db?charset=utf8mb4&charset=utf8mb4", nil },
}
for i = 1, #bad_cases do
    if bad_cases[i][2] then
        local c, e = selenite.sql.mysql.connect(bad_cases[i][1])
        assert(c == nil and e == bad_cases[i][2], "bad case " .. i .. ": " .. tostring(e))
    end
end
local c0, e0 = selenite.sql.mysql.connect("mysql://:pass@127.0.0.1:1/db")
assert(c0 == nil and e0 == "invalid_argument", "missing username: " .. tostring(e0))
local c1, e1 = selenite.sql.mysql.connect("mysql://u:p@127.0.0.1:1/db", { ssl_mode = "disable", ca_pem = "x" })
assert(c1 == nil and e1 == "tls_config", "tls config conflict: " .. tostring(e1))
local c2, e2 = selenite.sql.mysql.connect("mysql://u:p@127.0.0.1:1/db", { verify_tls = 1 })
assert(c2 == nil and e2 == "invalid_argument", "bad option type: " .. tostring(e2))
local c3, e3 = selenite.sql.mysql.connect("mysqls://u:p@127.0.0.1:1/db", { ssl_mode = "disable" })
assert(c3 == nil and e3 == "invalid_argument", "mysqls disable: " .. tostring(e3))

local events = {}
local client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_connect = function(self)
        events[#events + 1] = "connect:" .. self:driver()
    end,
    on_error = function(_, e)
        events[#events + 1] = "error:" .. tostring(e.code)
    end,
})
assert(events[1] == "connect:mysql", "on_connect not called first")
assert(client:status() == "connected" and client:is_connected(), "status connected")
assert(client:driver() == "mysql", "driver name")
assert(client:id() ~= nil, "client id")
local info = client:info()
assert(info ~= nil and info.server_version == "8.0.36-mock", "server version info")
assert(info.connection_id == 1234 and info.charset == "utf8mb4", "info fields")
assert(info.auth_plugin == "mysql_native_password" and info.driver == "mysql", "info auth plugin")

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
local bad_sql7, bad_sql7_err = client:query("SELECT 1", { selenite.sql.bytes("x") }, { max_rows = 0 })
assert(bad_sql7 == nil and bad_sql7_err == "invalid_argument", "bad max_rows")
local bad_sql8, bad_sql8_err = client:query("SELECT 1", { [1] = 1, [3] = 3 })
assert(bad_sql8 == nil and bad_sql8_err == "invalid_argument", "sparse params")
assert(#events == 1, "no unexpected events")

local result = assert(await_query(client, "SELECT 7"))
assert(result[1].value == 7, "simple select")
assert(#result == 1, "result length")
assert(result.command == "SELECT" and result.row_count == 1, "result metadata")
assert(result.columns[1].name == "value" and result.columns[1].type_id == 3, "column metadata")
assert(result.transaction_status == "idle", "transaction status idle")
assert(client:escape("a'b\\c\n") == "a\\'b\\\\c\\n", "mysql escape quote backslash newline")
assert(client:escape("\0") == "\\0" and client:escape('"') == '\\"', "mysql escape nul and double quote")
local escape_bad, escape_bad_err = client:escape(5)
assert(escape_bad == nil and escape_bad_err == "invalid_argument", "mysql escape non-string")
assert(await_query(client, "SET NO_BACKSLASH") ~= nil, "mysql set no backslash escapes")
assert(client:escape("a'b\\c") == "a''b\\c", "mysql escape no backslash mode")
assert(await_query(client, "RESET NO_BACKSLASH") ~= nil, "mysql reset no backslash escapes")
assert(client:escape("a'b\\c") == "a\\'b\\\\c", "mysql escape restored")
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
assert(row.id == 42, "typed id")
assert(row.big == "9007199254740993", "big unsigned string: " .. tostring(row.big))
assert(row.amount == "123.450", "decimal string")
assert(row.ratio == 1.5, "float number")
assert(row.payload == "\0\1\2", "blob bytes")
assert(row.name == "ada", "text string")
assert(row.missing == selenite.sql.null, "null sentinel")
assert(row.created == "2024-01-02", "date string")
assert(row.meta == "{\"a\":1}", "json string")
assert(typed.columns[2].unsigned == true, "unsigned column flag")
assert(typed.columns[5].binary == true, "binary column flag")

local raw = assert(await_query(client, "SELECT TYPES", nil, { decode = false }))
assert(raw[1].id == "42", "decode false int")
assert(raw[1].ratio == "1.5", "decode false number")
assert(raw[1].payload == "\0\1\2", "decode false bytes")
assert(raw[1].missing == selenite.sql.null, "decode false null")

local arrays = assert(await_query(client, "SELECT TYPES", nil, { row_mode = "array" }))
assert(arrays[1][1] == 42 and arrays[1][2] == "9007199254740993", "array row mode")

local dup_named = assert(await_query(client, "SELECT DUPLICATE"))
assert(dup_named[1].value == 2, "named duplicate last wins")
local dup_array = assert(await_query(client, "SELECT DUPLICATE", nil, { row_mode = "array" }))
assert(dup_array[1][1] == 1 and dup_array[1][2] == 2, "array duplicate preserved")

local inserted = assert(await_query(client, "INSERT INTO t VALUES (1)"))
assert(inserted.affected_rows == 3, "affected rows")
assert(inserted.last_insert_id == 99, "last insert id")
assert(inserted.command == "INSERT", "insert command")
assert(inserted.row_count == 0, "insert row count")

local param_result = assert(await_query(client, "SELECT ? + 1", { 41 }))
assert(param_result[1].value == 42, "one-off prepared param query")

local closes_before = server.stats.close
local insert_param = assert(await_query(client, "INSERT INTO t VALUES (?)", { 5 }))
assert(insert_param.affected_rows == 3, "parameterized insert affected")
assert(pump_until(function()
    return server.stats.close >= closes_before + 1
end, 2.0), "one-off OK closes prepared statement")

local param_error_before = server.stats.close
local param_error_res, param_error = await_query(client, "INSERT ERROR VALUES (?)", { 1 })
assert(param_error_res == nil and param_error ~= nil and param_error.code == "sql_error", "one-off error expected")
assert(pump_until(function()
    return server.stats.close >= param_error_before + 1
end, 2.0), "one-off error closes prepared statement")

local null_param = assert(await_query(client, "SELECT ? + 1", { selenite.sql.null }))
assert(null_param[1].value == 1, "null param")

local stmt, stmt_err = client:prepare("SELECT ? + 1")
assert(stmt ~= nil, "prepare failed: " .. tostring(stmt_err))
assert(stmt:sql() == "SELECT ? + 1", "statement sql")
local stmt_ready = assert(selenite.util.await(function()
    return stmt:await()
end, 5.0))
assert(stmt_ready == true, "statement await")
assert(stmt:param_count() == 1 and stmt:column_count() == 1, "statement counts")
local stmt_result, stmt_await_err = selenite.util.await(function()
    return stmt:execute({ 9 }):await()
end, 5.0)
assert(stmt_result ~= nil, "statement execute: " .. tostring(stmt_await_err and stmt_await_err.message))
assert(stmt_result[1].value == 10, "prepared execute")
local queued_req, queued_err = stmt:execute({ 12 })
assert(queued_req ~= nil, "queued execute: " .. tostring(queued_err))
local queued_result = assert(selenite.util.await(function()
    return queued_req:await()
end, 5.0))
assert(queued_result[1].value == 13, "second execute")
local bad_param, bad_param_err = stmt:execute({ 1, 2 })
assert(bad_param == nil and bad_param_err == "invalid_argument", "param count mismatch")
assert(stmt:close() == true, "statement close true")
assert(stmt:close() == false, "statement close false")
local closed_req, closed_err = stmt:execute({ 1 })
assert(closed_req == nil and closed_err == "closed", "execute after close")

local queued_stmt, queued_stmt_err = client:prepare("SELECT ? + 1")
assert(queued_stmt ~= nil, "queued statement prepare: " .. tostring(queued_stmt_err))
local queued_one = queued_stmt:execute({ 21 })
local queued_two = queued_stmt:execute({ 22 })
assert(queued_one ~= nil and queued_two ~= nil, "queued executes accepted")
local queued_one_res = assert(selenite.util.await(function()
    return queued_one:await()
end, 5.0))
local queued_two_res = assert(selenite.util.await(function()
    return queued_two:await()
end, 5.0))
assert(queued_one_res[1].value == 22 and queued_two_res[1].value == 23, "queued execute results")
queued_stmt:close()

local binary_stmt = client:prepare("SELECT BINARY TYPES")
local binary_types, binary_err = selenite.util.await(function()
    return binary_stmt:execute({}):await()
end, 5.0)
assert(binary_types ~= nil, "binary types: " .. tostring(binary_err and binary_err.message))
local br = binary_types[1]
assert(br.i == 123456, "binary int")
assert(br.u == "18446744073709551615", "binary big unsigned")
assert(br.d == 1.5, "binary double")
assert(br.n == "456.780", "binary decimal")
assert(br.dt == "2024-03-15 12:30:45", "binary datetime")
assert(br.tm == "-02:03:04", "binary time")
assert(br.b == "\0\1\2", "binary blob")
assert(br.s == "hello", "binary text")
assert(br.z == selenite.sql.null, "binary null")
binary_stmt:close()

local prepared_error_stmt = client:prepare("SELECT ERROR")
local pe_res, pe_err = selenite.util.await(function()
    return prepared_error_stmt:execute({}):await()
end, 5.0)
assert(pe_res == nil and pe_err ~= nil, "prepared error expected")
assert(pe_err.code == "sql_error" and pe_err.errno == 1062 and pe_err.sqlstate == "23000", "prepared error fields")
prepared_error_stmt:close()

local server_err_res, server_err = await_query(client, "SELECT ERROR")
assert(server_err_res == nil and server_err ~= nil, "server error")
assert(server_err.code == "sql_error" and server_err.message == "mock dup", "error message")
assert(server_err.sqlstate == "23000" and server_err.errno == 1062, "error fields")
assert(server_err.driver == "mysql" and server_err.module == "sql", "error module")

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
assert(callback_err.code == "sql_error" and callback_err.errno == 1062, "callback error")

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
local tx_ok, tx_id = selenite.util.await(function()
    local ok, err = tx:await()
    assert(ok, tostring(err and err.message))
    return true
end, 5.0)
assert(tx_ok == true, "tx await")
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
local rollback_res = assert(selenite.util.await(function()
    local ok, err = tx2:await()
    assert(ok, tostring(err and err.message))
    return tx2:rollback():await()
end, 5.0))
assert(rollback_res.command == "ROLLBACK", "rollback command")
assert(tx2:status() == "closed", "tx2 closed")

local tx3 = client:transaction()
assert(selenite.util.await(function()
    return tx3:await()
end, 5.0) == true, "tx3 begin await")
assert(tx3:close() == true, "tx3 close rollback")
assert(pump_until(function()
    return tx3:status() == "closed" and client:transaction_status() == "idle"
end, 2.0), "tx3 closed")

local multi_client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    multi_statements = true,
})
local multi_result, multi_err = await_query(multi_client, "SELECT 11; SELECT 22")
assert(multi_result ~= nil, "multi: " .. tostring(multi_err and multi_err.message))
assert(multi_result ~= nil and #multi_result == 2, "multi results count")
assert(multi_result[1][1].value == 11 and multi_result[2][1].value == 22, "multi values")
assert(multi_result.row_count == nil and multi_result.columns == nil, "multi top-level metadata absent")
assert(multi_result[1].row_count == 1 and multi_result[1].command == "SELECT", "multi inner metadata")
multi_client:close()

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
local after_cancel = assert(await_query(client, "SELECT 8"))
assert(after_cancel[1].value == 8, "connection usable after cancel")

local switch_events = {}
server.auth_switch = true
local switch_client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_connect = function()
        switch_events[#switch_events + 1] = "connect"
    end,
})
assert(#switch_events == 1, "auth switch connect")
local sw_res = assert(await_query(switch_client, "SELECT 4"))
assert(sw_res[1].value == 4, "query after auth switch")
switch_client:close()
server.auth_switch = false

server.handshake_plugin = "caching_sha2_password"
server.caching_fast = true
local caching_client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db")
local caching_res = assert(await_query(caching_client, "SELECT 6"))
assert(caching_res[1].value == 6, "query after caching_sha2 fast auth")
caching_client:close()
server.handshake_plugin = "mysql_native_password"
server.caching_fast = false

local tls_error_code = nil
local tls_error_client, tls_connect_err = selenite.sql.mysql.connect("mysqls://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_error = function(_, e)
        if e.code == "tls_error" then
            tls_error_code = e.code
        end
    end,
})
if tls_error_client == nil then
    assert(tls_connect_err == "tls_unavailable", "mysqls require unavailable: " .. tostring(tls_connect_err))
else
    assert(pump_until(function()
        return tls_error_code ~= nil
    end, 5.0), "mysqls require should report tls_error")
    assert(tls_error_client:status() == "disconnected", "mysqls client disconnected after tls error")
end

local timeout_client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
    on_error = function(_, e)
        events[#events + 1] = "timeout_client_error:" .. tostring(e.code)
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
server.held = nil

local drop_errors = {}
local drop_client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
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
local reconnect_client = connect_client("mysql://user:pass@127.0.0.1:" .. tostring(PORT) .. "/db", {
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
print("E2E_MYSQL_OK")
