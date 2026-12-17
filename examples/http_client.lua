local url = "http://127.0.0.1:8080/health"
if type(arg) == "table" and arg[1] ~= nil then
    url = arg[1]
end

local done = false
local request = selenite.http.get(url, function(response)
    done = true
    print(response.status .. " " .. response.body)
end, {
    on_error = function(err)
        done = true
        print("error: " .. tostring(err.code) .. " " .. tostring(err.message))
    end,
})
assert(request ~= nil, "selenite.http.get returned nil")

while not done do
    selenite.runtime()
    selenite.util.sleep(0.01)
end

request:close()
