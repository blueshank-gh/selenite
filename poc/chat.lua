local Chat = {}

local MAX_HISTORY = 50
local MAX_MESSAGE_BYTES = 500
local MAX_NAME_BYTES = 24
local MAX_CLIENTS = 100
local MAX_FRAME_BYTES = 2048
local RATE_LIMIT = 5
local RATE_WINDOW = 2.0

local function now_iso()
	return os.date("!%Y-%m-%dT%H:%M:%SZ")
end

local function truncate_utf8(text, max_bytes)
	if #text <= max_bytes then
		return text
	end
	local limit = max_bytes
	while limit > 0 do
		local byte = text:byte(limit + 1)
		if not byte or byte < 0x80 or byte >= 0xC0 then
			break
		end
		limit = limit - 1
	end
	return text:sub(1, limit)
end

local function clean_text(value, max_bytes, fallback)
	if type(value) ~= "string" then
		return fallback
	end
	local text = value:gsub("[%c]", " "):gsub("%s+", " "):match("^%s*(.-)%s*$")
	if not text or text == "" then
		return fallback
	end
	return truncate_utf8(text, max_bytes)
end

function Chat.Attach(selenite, server)
	local clients = {}
	local history = {}
	local message_id = 0

	local function count_clients()
		local count = 0
		for _ in pairs(clients) do
			count = count + 1
		end
		return count
	end

	local function encode(payload)
		local ok, encoded = pcall(selenite.codecs.json.encode, payload)
		return ok and encoded or nil
	end

	local function send(socket, payload)
		local encoded = encode(payload)
		if encoded then
			socket:send(encoded)
		end
	end

	local function broadcast(payload)
		local encoded = encode(payload)
		if not encoded then
			return
		end
		for id, client in pairs(clients) do
			if not client.socket:send(encoded) then
				clients[id] = nil
				client.socket:close()
			end
		end
	end

	local function presence()
		broadcast({ type = "presence", clients = count_clients() })
	end

	local function on_open(socket)
		if count_clients() >= MAX_CLIENTS then
			send(socket, { type = "error", message = "chat is full" })
			socket:close()
			return
		end
		local id = socket:id()
		local now = selenite.util.now()
		clients[id] = {
			id = id,
			socket = socket,
			name = "guest",
			window_start = now,
			messages = 0,
		}
		send(socket, {
			type = "welcome",
			client = id,
			name = "guest",
			clients = count_clients(),
			history = history,
			limits = {
				message_bytes = MAX_MESSAGE_BYTES,
				name_bytes = MAX_NAME_BYTES,
				rate_messages = RATE_LIMIT,
				rate_seconds = RATE_WINDOW,
			},
		})
		presence()
	end

	local function on_name(client, frame)
		local name = clean_text(frame.name, MAX_NAME_BYTES, "guest")
		if name ~= client.name then
			client.name = name
			broadcast({ type = "name", client = client.id, name = name, at = now_iso() })
		end
		presence()
	end

	local function on_chat(client, frame)
		local now = selenite.util.now()
		if now - client.window_start >= RATE_WINDOW then
			client.window_start = now
			client.messages = 0
		end
		if client.messages >= RATE_LIMIT then
			send(client.socket, { type = "error", message = "slow down" })
			return
		end
		local text = clean_text(frame.text, MAX_MESSAGE_BYTES, nil)
		if not text then
			send(client.socket, { type = "error", message = "message must be text" })
			return
		end
		client.messages = client.messages + 1
		message_id = message_id + 1
		local message = {
			type = "message",
			id = message_id,
			client = client.id,
			name = client.name,
			text = text,
			at = now_iso(),
		}
		history[#history + 1] = message
		if #history > MAX_HISTORY then
			table.remove(history, 1)
		end
		broadcast(message)
	end

	local function on_message(socket, data, binary)
		local client = clients[socket:id()]
		if not client then
			return
		end
		if binary or type(data) ~= "string" or #data > MAX_FRAME_BYTES then
			send(socket, { type = "error", message = "invalid frame" })
			return
		end
		local ok, frame = pcall(selenite.codecs.json.decode, data)
		if not ok or type(frame) ~= "table" or type(frame.type) ~= "string" then
			send(socket, { type = "error", message = "invalid JSON frame" })
			return
		end
		if frame.type == "join" or frame.type == "name" then
			on_name(client, frame)
		elseif frame.type == "message" then
			on_chat(client, frame)
		else
			send(socket, { type = "error", message = "unknown frame type" })
		end
	end

	local function on_close(socket)
		local id = socket:id()
		if clients[id] then
			clients[id] = nil
			presence()
		end
	end

	server:ws("/ws/chat", {
		on_open = on_open,
		on_message = on_message,
		on_close = on_close,
		on_error = on_close,
	})

	return {
		Stats = function()
			return {
				clients = count_clients(),
				messages = message_id,
				history = #history,
				max_clients = MAX_CLIENTS,
				max_message_bytes = MAX_MESSAGE_BYTES,
				max_name_bytes = MAX_NAME_BYTES,
				rate_limit = RATE_LIMIT,
				rate_window_seconds = RATE_WINDOW,
			}
		end,
	}
end

return Chat
