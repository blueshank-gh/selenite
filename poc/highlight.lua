local Highlight = {}

local LUA_KEYWORDS = {}
for _, word in ipairs({
	"and", "break", "do", "else", "elseif", "end", "false", "for", "function",
	"goto", "if", "in", "local", "nil", "not", "or", "repeat", "return",
	"then", "true", "until", "while",
}) do
	LUA_KEYWORDS[word] = true
end

local LUA_BUILTINS = {}
for _, word in ipairs({
	"assert", "collectgarbage", "coroutine", "debug", "error", "getmetatable",
	"io", "ipairs", "math", "next", "os", "package", "pairs", "pcall", "print",
	"rawequal", "rawget", "rawset", "require", "select", "setmetatable",
	"string", "table", "tonumber", "tostring", "type", "xpcall", "_G",
	"_VERSION",
}) do
	LUA_BUILTINS[word] = true
end

local function token(class, text, escape)
	return '<span class="tok-' .. class .. '">' .. escape(text) .. "</span>"
end

local function scan_quoted(code, start_index, quote, escape, backtick_escape)
	local length = #code
	local i = start_index + 1
	while i <= length do
		local c = code:sub(i, i)
		if c == "\\" or (backtick_escape and c == "`") then
			i = i + 2
		elseif c == quote then
			if quote == "'" and backtick_escape and code:sub(i + 1, i + 1) == "'" then
				i = i + 2
			else
				i = i + 1
				break
			end
		else
			i = i + 1
		end
	end
	if i > length + 1 then
		i = length + 1
	end
	return math.min(i, length + 1)
end

local function highlight_lua(code, escape)
	local out = {}
	local i = 1
	local length = #code
	while i <= length do
		local c = code:sub(i, i)
		if c == "-" and code:sub(i + 1, i + 1) == "-" then
			local newline = code:find("\n", i, true)
			local stop = newline and newline - 1 or length
			out[#out + 1] = token("comment", code:sub(i, stop), escape)
			i = stop + 1
		elseif c == '"' or c == "'" then
			local next_index = scan_quoted(code, i, c, escape, false)
			out[#out + 1] = token("string", code:sub(i, next_index - 1), escape)
			i = next_index
		elseif c == "[" and code:sub(i + 1, i + 1) == "[" then
			local close = code:find("]]", i + 2, true)
			local stop = close and close + 1 or length
			out[#out + 1] = token("string", code:sub(i, stop), escape)
			i = stop + 1
		elseif c:match("%d") then
			local j = i + 1
			while j <= length and code:sub(j, j):match("[%w%.%%]") do
				j = j + 1
			end
			out[#out + 1] = token("number", code:sub(i, j - 1), escape)
			i = j
		elseif c:match("[%a_]") then
			local j = i + 1
			while j <= length and code:sub(j, j):match("[%w_]") do
				j = j + 1
			end
			local word = code:sub(i, j - 1)
			local k = j
			while k <= length and code:sub(k, k):match("%s") do
				k = k + 1
			end
			local next_char = code:sub(k, k)
			if LUA_KEYWORDS[word] then
				out[#out + 1] = token("keyword", word, escape)
			elseif LUA_BUILTINS[word] then
				out[#out + 1] = token("builtin", word, escape)
			elseif next_char == "(" then
				out[#out + 1] = token("func", word, escape)
			else
				out[#out + 1] = escape(word)
			end
			i = j
		elseif c:match("[%+%-%*/%%%=~<>~,%.%(%)%[%]{}:;]") then
			out[#out + 1] = token("punct", c, escape)
			i = i + 1
		else
			out[#out + 1] = escape(c)
			i = i + 1
		end
	end
	return table.concat(out)
end

local function highlight_json(code, escape)
	local out = {}
	local i = 1
	local length = #code
	while i <= length do
		local c = code:sub(i, i)
		if c == '"' then
			local next_index = scan_quoted(code, i, '"', escape, false)
			local text = code:sub(i, next_index - 1)
			local k = next_index
			while k <= length and code:sub(k, k):match("%s") do
				k = k + 1
			end
			local class = code:sub(k, k) == ":" and "property" or "string"
			out[#out + 1] = token(class, text, escape)
			i = next_index
		elseif c:match("[%d%-]") then
			local j = i + 1
			while j <= length and code:sub(j, j):match("[%d%.eE%+%-]") do
				j = j + 1
			end
			out[#out + 1] = token("number", code:sub(i, j - 1), escape)
			i = j
		elseif c:match("[%a_]") then
			local j = i + 1
			while j <= length and code:sub(j, j):match("[%w_]") do
				j = j + 1
			end
			out[#out + 1] = token("keyword", code:sub(i, j - 1), escape)
			i = j
		elseif c:match("[{}%[%],:]") then
			out[#out + 1] = token("punct", c, escape)
			i = i + 1
		else
			out[#out + 1] = escape(c)
			i = i + 1
		end
	end
	return table.concat(out)
end

local function highlight_shell(code, escape)
	local out = {}
	local i = 1
	local length = #code
	local at_command = true
	while i <= length do
		local c = code:sub(i, i)
		local previous = code:sub(i - 1, i - 1)
		if c == "\n" then
			out[#out + 1] = "\n"
			i = i + 1
			at_command = true
		elseif c == " " or c == "\t" or c == "\r" then
			out[#out + 1] = escape(c)
			i = i + 1
		elseif c == "#" and (i == 1 or previous:match("%s")) then
			local newline = code:find("\n", i, true)
			local stop = newline and newline - 1 or length
			out[#out + 1] = token("comment", code:sub(i, stop), escape)
			i = stop + 1
		elseif c == '"' or c == "'" then
			local next_index = scan_quoted(code, i, c, escape, true)
			out[#out + 1] = token("string", code:sub(i, next_index - 1), escape)
			i = next_index
			at_command = false
		elseif c == "$" then
			local rest = code:sub(i)
			local variable = rest:match("^%$%b{}") or rest:match("^%$[%w_:]+")
			if variable then
				out[#out + 1] = token("variable", variable, escape)
				i = i + #variable
			else
				out[#out + 1] = escape(c)
				i = i + 1
			end
			at_command = false
		elseif c == "-" and (i == 1 or previous:match("%s")) then
			local rest = code:sub(i)
			local flag = rest:match("^%-%-?[%w_][%w_%-]*")
			if flag then
				out[#out + 1] = token("flag", flag, escape)
				i = i + #flag
			else
				out[#out + 1] = escape(c)
				i = i + 1
			end
			at_command = false
		elseif at_command and c:match("[%a_%.~/\\]") then
			local j = i + 1
			while j <= length and code:sub(j, j):match("[%w_%-%./\\:]") do
				j = j + 1
			end
			out[#out + 1] = token("command", code:sub(i, j - 1), escape)
			i = j
			at_command = false
		elseif c:match("%d") then
			local j = i + 1
			while j <= length and code:sub(j, j):match("[%w_%.]") do
				j = j + 1
			end
			out[#out + 1] = token("number", code:sub(i, j - 1), escape)
			i = j
			at_command = false
		else
			out[#out + 1] = escape(c)
			i = i + 1
			if c:match("%S") then
				at_command = false
			end
		end
	end
	return table.concat(out)
end

function Highlight.Code(code, language, escape)
	local lang = (language or ""):lower()
	if lang == "lua" or lang == "luajit" then
		return highlight_lua(code, escape)
	end
	if lang == "json" then
		return highlight_json(code, escape)
	end
	if lang == "bash" or lang == "sh" or lang == "shell" or lang == "powershell" or lang == "ps1" or lang == "console" then
		return highlight_shell(code, escape)
	end
	return escape(code)
end

return Highlight
