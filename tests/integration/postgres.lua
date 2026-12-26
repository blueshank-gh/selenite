local url = os.getenv("SELENITE_TEST_POSTGRES_URL")
if url == nil or url == "" then
    print("SKIP postgres integration: SELENITE_TEST_POSTGRES_URL is not set")
    return
end

local function pump_until(predicate, timeout)
    local deadline = selenite.util.now() + timeout
    while not predicate() and selenite.util.now() < deadline do
        selenite.runtime()
        selenite.util.sleep(0.005)
    end
    selenite.runtime()
    return predicate()
end

local driver = selenite.sql and selenite.sql.postgres
assert(driver ~= nil, "selenite.sql.postgres is not available")

local client, err = driver.connect(url, { reconnect = false })
assert(client ~= nil, "postgres connect: " .. tostring(err))
assert(pump_until(function()
    return client:is_connected()
end, 10.0), "postgres did not connect: " .. tostring(client:status()))

local result, query_err = selenite.util.await(function()
    return client:query("SELECT $1::int AS value, $2::text AS name, $3::bool AS flag, $4::bytea AS payload", {
        42,
        "selenite",
        true,
        selenite.sql.bytes("\0\1\2"),
    }):await()
end, 10.0)
assert(result ~= nil, "postgres query: " .. tostring(query_err and query_err.message))
assert(result[1].value == 42, "int value mismatch")
assert(result[1].name == "selenite", "text value mismatch")
assert(result[1].flag == true, "bool value mismatch")
assert(result[1].payload == "\0\1\2", "bytea value mismatch")

local null_result, null_err = selenite.util.await(function()
    return client:query("SELECT $1::text AS value", { selenite.sql.null }):await()
end, 10.0)
assert(null_result ~= nil, "postgres null query: " .. tostring(null_err and null_err.message))
assert(null_result[1].value == selenite.sql.null, "null sentinel mismatch")

local statement = client:prepare("SELECT $1::int + 1 AS value")
local first, first_err = selenite.util.await(function()
    return statement:execute({ 1 }):await()
end, 10.0)
assert(first ~= nil, "postgres prepare execute: " .. tostring(first_err and first_err.message))
assert(first[1].value == 2, "prepared value mismatch")
local second, second_err = selenite.util.await(function()
    return statement:execute({ 9 }):await()
end, 10.0)
assert(second ~= nil, "postgres second execute: " .. tostring(second_err and second_err.message))
assert(second[1].value == 10, "second prepared value mismatch")
statement:close()

local tx = client:transaction()
local tx_ok, tx_err = selenite.util.await(function()
    local ready, ready_err = tx:await()
    if not ready then
        return nil, ready_err
    end
    local one, one_err = tx:query("SELECT 1 AS value"):await()
    if not one then
        return nil, one_err
    end
    assert(one[1].value == 1, "transaction query mismatch")
    return tx:commit():await()
end, 10.0)
assert(tx_ok ~= nil, "postgres transaction: " .. tostring(tx_err and tx_err.message))
assert(client:transaction_status() == "idle", "postgres transaction status: " .. tostring(client:transaction_status()))

client:close()
print("PASS postgres integration")
