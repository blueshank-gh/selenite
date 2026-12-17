#include "selenite_sessions.hpp"

#include "selenite_net.hpp"
#include "selenite_runtime.hpp"

#include <chrono>
#include <cstddef>

namespace selenite
{
    namespace
    {
        const char k_sessions_lua[] = R"SELENITE_LUA(
local H, options = ...

local sodium = H.sodium
local json = H.json
local randombytes = sodium.randombytes
local hash_blake2b = sodium.hash.blake2b
local secretbox_encode = sodium.secretbox.encode
local secretbox_decode = sodium.secretbox.decode
local hex_encode = H.hex_encode
local hex_decode = H.hex_decode
local now_ms = H.now_ms
local report_error = H.report_error
local register_hook = H.register_hook
local set_cookie = H.set_cookie

local function error_table(code, message)
    return { code = code, message = message }
end

local function is_finite_number(value)
    return type(value) == "number" and value == value and value ~= math.huge and value ~= -math.huge
end

local function valid_cookie_name(value)
    if type(value) ~= "string" or value == "" then
        return false
    end
    local extra = "!#$%&'*+-.^_`|~"
    for i = 1, #value do
        local b = value:byte(i)
        local alpha = (b >= 65 and b <= 90) or (b >= 97 and b <= 122)
        local digit = b >= 48 and b <= 57
        if not alpha and not digit and not string.find(extra, string.char(b), 1, true) then
            return false
        end
    end
    return true
end

local function valid_cookie_attr(value)
    if type(value) ~= "string" then
        return false
    end
    for i = 1, #value do
        local b = value:byte(i)
        if b == 59 or b == 127 then
            return false
        end
        if b < 32 and b ~= 9 then
            return false
        end
    end
    return true
end

if options == nil then
    options = {}
end
if type(options) ~= "table" then
    return nil, "invalid_argument"
end

local cookie_options = options.cookie
if cookie_options == nil then
    cookie_options = {}
elseif type(cookie_options) ~= "table" then
    return nil, "invalid_argument"
end

local function cookie_opt(name)
    local value = cookie_options[name]
    if value ~= nil then
        return value
    end
    return options[name]
end

local cookie_name = cookie_opt("name")
if cookie_name == nil then
    cookie_name = "sid"
end
if not valid_cookie_name(cookie_name) then
    return nil, "invalid_argument"
end

local cookie_path = cookie_opt("path")
if cookie_path == nil then
    cookie_path = "/"
end
if not valid_cookie_attr(cookie_path) then
    return nil, "invalid_argument"
end

local cookie_domain = cookie_opt("domain")
if cookie_domain ~= nil and (type(cookie_domain) ~= "string" or not valid_cookie_attr(cookie_domain)) then
    return nil, "invalid_argument"
end

local cookie_http_only = cookie_opt("http_only")
if cookie_http_only == nil then
    cookie_http_only = true
end
if type(cookie_http_only) ~= "boolean" then
    return nil, "invalid_argument"
end

local secure_mode = "auto"
local secure_option = cookie_opt("secure")
if secure_option ~= nil then
    if type(secure_option) == "boolean" then
        secure_mode = secure_option
    elseif type(secure_option) == "string" then
        local normalized = secure_option:lower()
        if normalized == "auto" or normalized == "tls" or normalized == "when_tls" then
            secure_mode = "auto"
        else
            return nil, "invalid_argument"
        end
    else
        return nil, "invalid_argument"
    end
end

local same_site = cookie_opt("same_site")
if same_site == nil then
    same_site = "lax"
end
if type(same_site) ~= "string" then
    return nil, "invalid_argument"
end
same_site = same_site:lower()
if same_site ~= "strict" and same_site ~= "lax" and same_site ~= "none" then
    return nil, "invalid_argument"
end

local cookie_max_age_option = cookie_opt("max_age")
if cookie_max_age_option ~= nil then
    if not is_finite_number(cookie_max_age_option) or cookie_max_age_option < 0
        or cookie_max_age_option ~= math.floor(cookie_max_age_option) then
        return nil, "invalid_argument"
    end
end

local idle_timeout_ms = nil
if options.idle_timeout_ms ~= nil then
    if not is_finite_number(options.idle_timeout_ms) or options.idle_timeout_ms < 0 then
        return nil, "invalid_argument"
    end
    idle_timeout_ms = options.idle_timeout_ms
elseif options.idle_timeout ~= nil then
    if not is_finite_number(options.idle_timeout) or options.idle_timeout < 0 then
        return nil, "invalid_argument"
    end
    idle_timeout_ms = options.idle_timeout * 1000
else
    idle_timeout_ms = 86400000
end

local absolute_timeout_ms = nil
if options.absolute_timeout_ms ~= nil then
    if not is_finite_number(options.absolute_timeout_ms) or options.absolute_timeout_ms < 0 then
        return nil, "invalid_argument"
    end
    absolute_timeout_ms = options.absolute_timeout_ms
elseif options.absolute_timeout ~= nil then
    if not is_finite_number(options.absolute_timeout) or options.absolute_timeout < 0 then
        return nil, "invalid_argument"
    end
    absolute_timeout_ms = options.absolute_timeout * 1000
end
if absolute_timeout_ms == nil then
    if cookie_max_age_option ~= nil and cookie_max_age_option > 0 then
        absolute_timeout_ms = cookie_max_age_option * 1000
    else
        absolute_timeout_ms = 604800000
    end
end

local cookie_max_age = nil
if cookie_max_age_option ~= nil then
    if cookie_max_age_option > 0 then
        cookie_max_age = cookie_max_age_option
    end
elseif absolute_timeout_ms > 0 then
    cookie_max_age = math.ceil(absolute_timeout_ms / 1000)
end

local secret = options.secret
if secret ~= nil then
    if type(secret) ~= "string" or #secret == 0 then
        return nil, "invalid_argument"
    end
end

local max_entries = 1024
local capacity = options.max_entries
if capacity == nil then
    capacity = options.capacity
end
if capacity ~= nil then
    if not is_finite_number(capacity) or capacity < 1 or capacity ~= math.floor(capacity) then
        return nil, "invalid_argument"
    end
    max_entries = capacity
end

local store_get = nil
local store_set = nil
local store_destroy = nil
local store_option = options.store
if store_option ~= nil then
    if type(store_option) ~= "table" then
        return nil, "invalid_argument"
    end
    store_get = store_option.get
    if store_get == nil then
        store_get = store_option.load
    end
    store_set = store_option.set
    if store_set == nil then
        store_set = store_option.save
    end
    store_destroy = store_option.destroy
    if type(store_get) ~= "function" or type(store_set) ~= "function" or type(store_destroy) ~= "function" then
        return nil, "invalid_argument"
    end
end

local key = nil
if secret ~= nil then
    local derived, derive_err = hash_blake2b("selenite.http.sessions.v1:" .. secret, 32)
    if derive_err ~= nil or type(derived) ~= "string" or #derived ~= 32 then
        return nil, "sodium_unavailable"
    end
    key = derived
else
    local generated, random_err = randombytes(32)
    if random_err ~= nil or type(generated) ~= "string" or #generated ~= 32 then
        return nil, "sodium_unavailable"
    end
    key = generated
end
secret = nil

if store_get == nil then
    local entries = {}
    local meta = {}
    local order = 0

    local function entry_expired(record, now)
        if type(record) ~= "table" then
            return true
        end
        local expires_at = record.expires_at
        if type(expires_at) == "number" and expires_at > 0 and now >= expires_at then
            return true
        end
        local idle_expires_at = record.idle_expires_at
        if type(idle_expires_at) == "number" and idle_expires_at > 0 and now >= idle_expires_at then
            return true
        end
        return false
    end

    local function cleanup(now)
        local expired = {}
        local count = 0
        for id, record in pairs(entries) do
            if entry_expired(record, now) then
                expired[#expired + 1] = id
            else
                count = count + 1
            end
        end
        for i = 1, #expired do
            entries[expired[i]] = nil
            meta[expired[i]] = nil
        end
        return count
    end

    local function evict_oldest()
        local oldest_id = nil
        local oldest_seq = nil
        for id in pairs(entries) do
            local seq = meta[id] or 0
            if oldest_seq == nil or seq < oldest_seq then
                oldest_id = id
                oldest_seq = seq
            end
        end
        if oldest_id ~= nil then
            entries[oldest_id] = nil
            meta[oldest_id] = nil
        end
    end

    store_get = function(id)
        local now = now_ms()
        cleanup(now)
        local record = entries[id]
        if record == nil then
            return nil
        end
        if entry_expired(record, now) then
            entries[id] = nil
            meta[id] = nil
            return nil
        end
        return record
    end

    store_set = function(id, record)
        local now = now_ms()
        local count = cleanup(now)
        if entries[id] == nil and count >= max_entries then
            evict_oldest()
        end
        order = order + 1
        entries[id] = record
        meta[id] = order
        return true
    end

    store_destroy = function(id)
        entries[id] = nil
        meta[id] = nil
        return true
    end
end

)SELENITE_LUA"
                                      R"SELENITE_LUA(
local function is_awaitable(value)
    local value_type = type(value)
    if value_type ~= "table" and value_type ~= "userdata" and value_type ~= "thread" then
        return false
    end
    local ok, await_fn = pcall(function()
        return value.await
    end)
    return ok and type(await_fn) == "function"
end

local function resolve_call(fn, ...)
    local result, err = fn(...)
    if err == nil and is_awaitable(result) then
        result, err = result:await()
    end
    return result, err
end

local function report(message)
    report_error(message)
end

local function copy_json_table(data)
    if type(data) ~= "table" then
        return nil
    end
    local text, encode_err = json.encode(data)
    if encode_err ~= nil or type(text) ~= "string" then
        return nil
    end
    local decoded, decode_err = json.decode(text)
    if decode_err ~= nil or type(decoded) ~= "table" then
        return nil
    end
    return decoded
end

local function generate_id()
    local raw, random_err = randombytes(32)
    if random_err ~= nil or type(raw) ~= "string" or #raw ~= 32 then
        return nil
    end
    local encoded, encode_err = hex_encode(raw)
    if encode_err ~= nil or type(encoded) ~= "string" then
        return nil
    end
    return encoded
end

local function encode_cookie(id)
    local sealed, seal_err = secretbox_encode(id, key)
    if seal_err ~= nil or type(sealed) ~= "string" then
        return nil
    end
    local encoded, encode_err = hex_encode(sealed)
    if encode_err ~= nil or type(encoded) ~= "string" then
        return nil
    end
    return encoded
end

local function decode_cookie(value)
    if type(value) ~= "string" or value == "" then
        return nil
    end
    local raw, hex_err = hex_decode(value)
    if hex_err ~= nil or type(raw) ~= "string" then
        return nil
    end
    local plain, open_err = secretbox_decode(raw, key)
    if open_err ~= nil or type(plain) ~= "string" or #plain ~= 64 then
        return nil
    end
    for i = 1, #plain do
        local b = plain:byte(i)
        local digit = b >= 48 and b <= 57
        local lower = b >= 97 and b <= 102
        if not digit and not lower then
            return nil
        end
    end
    return plain
end

)SELENITE_LUA"
                                      R"SELENITE_LUA(
local function record_expired(record, now)
    if type(record) ~= "table" then
        return true
    end
    local expires_at = record.expires_at
    if type(expires_at) == "number" and expires_at > 0 and now >= expires_at then
        return true
    end
    if idle_timeout_ms > 0 then
        local idle_expires_at = record.idle_expires_at
        if type(idle_expires_at) == "number" and idle_expires_at > 0 then
            if now >= idle_expires_at then
                return true
            end
        else
            local last_seen = record.last_seen_at
            if type(last_seen) ~= "number" then
                last_seen = record.created_at
            end
            if type(last_seen) == "number" and now >= last_seen + idle_timeout_ms then
                return true
            end
        end
    end
    return false
end

local function build_record(data, created_at, now)
    local record = {
        data = data,
        created_at = created_at,
        last_seen_at = now,
    }
    if absolute_timeout_ms > 0 then
        record.expires_at = created_at + absolute_timeout_ms
    end
    if idle_timeout_ms > 0 then
        record.idle_expires_at = now + idle_timeout_ms
    end
    return record
end

local function cookie_options_for(req, max_age_override)
    local secure = false
    if secure_mode == "auto" then
        secure = req.secure == true
    else
        secure = secure_mode
    end
    local opts = {
        path = cookie_path,
        http_only = cookie_http_only,
        secure = secure,
        same_site = same_site,
    }
    if cookie_domain ~= nil then
        opts.domain = cookie_domain
    end
    local max_age = max_age_override
    if max_age == nil then
        max_age = cookie_max_age
    end
    if max_age ~= nil then
        opts.max_age = max_age
    end
    return opts
end

)SELENITE_LUA"
                                      R"SELENITE_LUA(
local function middleware(req, res, next)
    if type(req) ~= "table" then
        if type(next) == "function" then
            next()
        end
        return
    end

    local state = {
        req = req,
        res = res,
        id = nil,
        original_id = nil,
        created_at = nil,
        destroyed = false,
        session = nil,
    }

    local function current_data()
        local current = req.session
        if type(current) == "table" then
            return current
        end
        return state.session
    end

    local function set_session_cookie(id, max_age_override)
        local encoded = encode_cookie(id)
        if encoded == nil then
            report("session cookie encoding failed")
            return false
        end
        local ok = set_cookie(res, cookie_name, encoded, cookie_options_for(req, max_age_override))
        if ok == nil then
            report("session cookie update failed")
            return false
        end
        return true
    end

    local function clear_session_cookie()
        local ok = set_cookie(res, cookie_name, "", cookie_options_for(req, 0))
        if ok == nil then
            report("session cookie clear failed")
            return false
        end
        return true
    end

    local now = now_ms()
    local incoming_cookie = nil
    if type(req.cookies) == "table" then
        incoming_cookie = req.cookies[cookie_name]
    end
    local incoming_id = decode_cookie(incoming_cookie)
    local data = nil

    if incoming_id ~= nil then
        local record, get_err = resolve_call(store_get, incoming_id)
        if get_err ~= nil then
            report("session store get failed")
            record = nil
        end
        if type(record) == "table" then
            local expired = record_expired(record, now)
            local clone = nil
            local invalid_data = false
            if not expired then
                local raw_data = record.data
                if raw_data == nil then
                    raw_data = {}
                end
                if type(raw_data) ~= "table" then
                    expired = true
                else
                    clone = copy_json_table(raw_data)
                    if clone == nil then
                        expired = true
                        invalid_data = true
                    end
                end
            end
            if expired or clone == nil then
                local _, destroy_err = resolve_call(store_destroy, incoming_id)
                if destroy_err ~= nil then
                    report("session store destroy failed")
                end
                if invalid_data then
                    report("session record data is not JSON-serializable")
                end
            else
                state.id = incoming_id
                state.original_id = incoming_id
                local created_at = record.created_at
                if type(created_at) ~= "number" then
                    created_at = now
                end
                state.created_at = created_at
                data = clone
            end
        end
    end

    if state.id == nil then
        local new_id = generate_id()
        if new_id == nil then
            report("session id generation failed")
            if type(next) == "function" then
                next()
            end
            return
        end
        state.id = new_id
        state.created_at = now
        data = {}
    end
    state.session = data

    local methods = {}
    methods.rotate = function(self, new_data)
        if state.destroyed then
            return nil, error_table("invalid_state", "session is destroyed")
        end
        local replacement = nil
        if new_data ~= nil then
            if type(new_data) ~= "table" then
                return nil, error_table("invalid_argument", "new_data must be a table")
            end
            replacement = copy_json_table(new_data)
        else
            replacement = copy_json_table(current_data())
        end
        if replacement == nil then
            return nil, error_table("invalid_session_data", "session data must be JSON-serializable")
        end
        local old_id = state.id
        local new_id = generate_id()
        if new_id == nil then
            return nil, error_table("sodium_unavailable", "session id generation failed")
        end
        local rotate_now = now_ms()
        local record = build_record(replacement, state.created_at or rotate_now, rotate_now)
        if not set_session_cookie(new_id) then
            return nil, error_table("finished", "session cookie could not be updated")
        end
        local _, set_err = resolve_call(store_set, new_id, record)
        if set_err ~= nil then
            report("session store set failed")
            if old_id ~= nil then
                set_session_cookie(old_id)
            end
            return nil, error_table("store_error", "session store set failed")
        end
        local _, destroy_err = resolve_call(store_destroy, old_id)
        if destroy_err ~= nil then
            report("session store destroy failed")
        end
        state.id = new_id
        state.original_id = new_id
        if new_data ~= nil then
            local dest = state.session
            if type(self) == "table" then
                dest = self
            end
            if type(dest) == "table" then
                for k in pairs(dest) do
                    dest[k] = nil
                end
                for k, v in pairs(replacement) do
                    dest[k] = v
                end
                state.session = dest
                if req.session ~= dest then
                    req.session = dest
                end
            else
                state.session = replacement
                req.session = replacement
            end
        end
        return true
    end
    methods.regenerate = methods.rotate

    methods.save = function(self)
        if state.destroyed then
            return nil, error_table("invalid_state", "session is destroyed")
        end
        if state.id == nil then
            return nil, error_table("invalid_state", "session is not active")
        end
        local clone = copy_json_table(current_data())
        if clone == nil then
            return nil, error_table("invalid_session_data", "session data must be JSON-serializable")
        end
        local save_now = now_ms()
        local record = build_record(clone, state.created_at or save_now, save_now)
        local _, set_err = resolve_call(store_set, state.id, record)
        if set_err ~= nil then
            report("session store set failed")
            return nil, error_table("store_error", "session store set failed")
        end
        set_session_cookie(state.id)
        return true
    end

    methods.destroy = function(self)
        if state.destroyed then
            return true
        end
        local old_id = state.id
        state.destroyed = true
        local data_table = current_data()
        if type(data_table) == "table" then
            for k in pairs(data_table) do
                data_table[k] = nil
            end
        end
        state.session = data_table
        if old_id ~= nil then
            local _, destroy_err = resolve_call(store_destroy, old_id)
            if destroy_err ~= nil then
                report("session store destroy failed")
            end
        end
        state.id = nil
        clear_session_cookie()
        return true
    end
    methods.clear = methods.destroy

    setmetatable(data, { __index = methods, __metatable = "selenite.http.session" })
    req.session = data
    state.session = data

    local function completion_hook()
        if state.destroyed or state.id == nil then
            return
        end
        local clone = copy_json_table(current_data())
        if clone == nil then
            report("session data is not JSON-serializable")
            return
        end
        local hook_now = now_ms()
        local record = build_record(clone, state.created_at or hook_now, hook_now)
        local _, set_err = resolve_call(store_set, state.id, record)
        if set_err ~= nil then
            report("session store set failed")
        end
    end
    register_hook(req, completion_hook)

    set_session_cookie(state.id)
    if type(next) == "function" then
        next()
    end
end

return middleware
)SELENITE_LUA";

        int session_now_ms(lua_State* L)
        {
            auto now = std::chrono::system_clock::now().time_since_epoch();
            double milliseconds = std::chrono::duration<double, std::milli>(now).count();
            lua_pushnumber(L, milliseconds);
            return 1;
        }

        int session_report_error(lua_State* L)
        {
            std::size_t length = 0;
            const char* message = lua_tolstring(L, 1, &length);
            report_callback_error(L, "http session", std::string(message != nullptr ? message : "", message != nullptr ? length : 0));
            return 0;
        }

        bool has_lua_field(lua_State* L, int index, const char* name)
        {
            lua_getfield(L, index, name);
            bool ok = lua_isfunction(L, -1) != 0;
            lua_pop(L, 1);
            return ok;
        }

        int push_sessions_unavailable(lua_State* L)
        {
            lua_settop(L, 0);
            lua_pushnil(L);
            lua_pushstring(L, "sodium_unavailable");
            return 2;
        }
    } // namespace

    int http_sessions(lua_State* L)
    {
#if !SELENITE_ENABLE_SODIUM
        return push_sessions_unavailable(L);
#else
        int options_ref = LUA_NOREF;
        if (lua_gettop(L) >= 1)
        {
            lua_pushvalue(L, 1);
            options_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        lua_settop(L, 0);

        int sodium_ref = LUA_NOREF;
        int json_ref = LUA_NOREF;
        int hex_ref = LUA_NOREF;
        auto cleanup_refs = [&]() {
            if (options_ref != LUA_NOREF)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, options_ref);
                options_ref = LUA_NOREF;
            }
            if (sodium_ref != LUA_NOREF)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, sodium_ref);
                sodium_ref = LUA_NOREF;
            }
            if (json_ref != LUA_NOREF)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, json_ref);
                json_ref = LUA_NOREF;
            }
            if (hex_ref != LUA_NOREF)
            {
                luaL_unref(L, LUA_REGISTRYINDEX, hex_ref);
                hex_ref = LUA_NOREF;
            }
        };
        auto fail = [&](const char* code) -> int {
            cleanup_refs();
            lua_settop(L, 0);
            lua_pushnil(L);
            lua_pushstring(L, code);
            return 2;
        };

        lua_getglobal(L, "selenite");
        if (!lua_istable(L, -1))
        {
            return fail("sodium_unavailable");
        }
        lua_getfield(L, -1, "sodium");
        if (!lua_istable(L, -1))
        {
            return fail("sodium_unavailable");
        }
        int sodium_index = lua_gettop(L);
        lua_getfield(L, sodium_index, "hash");
        int hash_index = lua_gettop(L);
        bool hash_ok = lua_istable(L, hash_index) && has_lua_field(L, hash_index, "blake2b");
        lua_pop(L, 1);
        lua_getfield(L, sodium_index, "secretbox");
        int secretbox_index = lua_gettop(L);
        bool secretbox_ok = lua_istable(L, secretbox_index) && has_lua_field(L, secretbox_index, "encode")
            && has_lua_field(L, secretbox_index, "decode");
        lua_pop(L, 1);
        if (!hash_ok || !secretbox_ok || !has_lua_field(L, sodium_index, "randombytes"))
        {
            return fail("sodium_unavailable");
        }
        lua_pushvalue(L, sodium_index);
        sodium_ref = luaL_ref(L, LUA_REGISTRYINDEX);

        lua_getfield(L, 1, "codecs");
        if (!lua_istable(L, -1))
        {
            return fail("sodium_unavailable");
        }
        int codecs_index = lua_gettop(L);
        lua_getfield(L, codecs_index, "json");
        if (lua_istable(L, -1) && has_lua_field(L, -1, "encode") && has_lua_field(L, -1, "decode"))
        {
            lua_pushvalue(L, -1);
            json_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        lua_pop(L, 1);
        lua_getfield(L, codecs_index, "hex");
        if (lua_istable(L, -1) && has_lua_field(L, -1, "encode") && has_lua_field(L, -1, "decode"))
        {
            lua_pushvalue(L, -1);
            hex_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        }
        lua_pop(L, 1);
        if (json_ref == LUA_NOREF || hex_ref == LUA_NOREF)
        {
            return fail("sodium_unavailable");
        }

        lua_settop(L, 0);
        lua_createtable(L, 0, 9);
        int helper_index = lua_gettop(L);
        lua_rawgeti(L, LUA_REGISTRYINDEX, sodium_ref);
        lua_setfield(L, helper_index, "sodium");
        lua_rawgeti(L, LUA_REGISTRYINDEX, json_ref);
        lua_setfield(L, helper_index, "json");
        lua_rawgeti(L, LUA_REGISTRYINDEX, hex_ref);
        lua_getfield(L, -1, "encode");
        lua_setfield(L, helper_index, "hex_encode");
        lua_getfield(L, -1, "decode");
        lua_setfield(L, helper_index, "hex_decode");
        lua_pop(L, 1);
        lua_pushcclosure(L, &session_now_ms, 0);
        lua_setfield(L, helper_index, "now_ms");
        lua_pushcclosure(L, &session_report_error, 0);
        lua_setfield(L, helper_index, "report_error");
        lua_pushcclosure(L, &http_session_register_hook, 0);
        lua_setfield(L, helper_index, "register_hook");
        lua_pushcclosure(L, &http_session_set_cookie, 0);
        lua_setfield(L, helper_index, "set_cookie");
        lua_pushvalue(L, helper_index);
        int helper_ref = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_settop(L, 0);

        int load_status = luaL_loadbuffer(L, k_sessions_lua, sizeof(k_sessions_lua) - 1, "=selenite.http.sessions");
        if (load_status != 0)
        {
            lua_pop(L, 1);
            luaL_unref(L, LUA_REGISTRYINDEX, helper_ref);
            return fail("internal");
        }
        lua_rawgeti(L, LUA_REGISTRYINDEX, helper_ref);
        if (options_ref != LUA_NOREF)
        {
            lua_rawgeti(L, LUA_REGISTRYINDEX, options_ref);
        }
        else
        {
            lua_pushnil(L);
        }
        int status = lua_pcall(L, 2, LUA_MULTRET, 0);
        cleanup_refs();
        luaL_unref(L, LUA_REGISTRYINDEX, helper_ref);
        if (status != 0)
        {
            return fail("invalid_argument");
        }
        return lua_gettop(L);
#endif
    }
} // namespace selenite
