local Highlight = require("highlight")

local Markdown = {}

local function default_escape(text)
	text = text:gsub("&", "&amp;")
	text = text:gsub("<", "&lt;")
	text = text:gsub(">", "&gt;")
	text = text:gsub('"', "&quot;")
	text = text:gsub("'", "&#39;")
	return text
end

local function trim(text)
	return (text:match("^%s*(.-)%s*$"))
end

local function is_blank(line)
	return line:match("^%s*$") ~= nil
end

local function is_hr(line)
	return line:match("^%s*%-%-%-+%s*$") ~= nil or line:match("^%s*%*%*%*+%s*$") ~= nil
end

local function heading_plain(raw)
	local text = raw
	text = text:gsub("`([^`]*)`", "%1")
	text = text:gsub("!?%[([^%]]*)%]%([^%)]*%)", "%1")
	text = text:gsub("%*%*(.-)%*%*", "%1")
	text = text:gsub("%*(.-)%*", "%1")
	text = text:gsub("<[^>]->", "")
	return trim(text)
end

local function slugify(text, used)
	local slug = text:lower()
	slug = slug:gsub("`", "")
	slug = slug:gsub("[^%w%s%-_]", "")
	slug = slug:gsub("[_%s]+", "-")
	slug = slug:gsub("%-+", "-")
	slug = slug:gsub("^%-", ""):gsub("%-$", "")
	if slug == "" then
		slug = "section"
	end
	local count = used[slug]
	if count then
		used[slug] = count + 1
		return slug .. "-" .. tostring(count + 1)
	end
	used[slug] = 1
	return slug
end

local function split_table_row(line)
	local text = trim(line)
	if text:sub(1, 1) == "|" then
		text = text:sub(2)
	end
	if text:sub(-1) == "|" then
		text = text:sub(1, -2)
	end
	local cells = {}
	local buffer = {}
	local in_code = false
	local i = 1
	local length = #text
	while i <= length do
		local c = text:sub(i, i)
		if c == "`" then
			in_code = not in_code
			buffer[#buffer + 1] = c
		elseif c == "|" and not in_code then
			cells[#cells + 1] = trim(table.concat(buffer))
			buffer = {}
		else
			buffer[#buffer + 1] = c
		end
		i = i + 1
	end
	cells[#cells + 1] = trim(table.concat(buffer))
	return cells
end

local function is_table_sep(line)
	if not line or not line:find("|", 1, true) then
		return false
	end
	local cells = split_table_row(line)
	if #cells == 0 then
		return false
	end
	for i = 1, #cells do
		if not cells[i]:match("^:?%-+:?$") then
			return false
		end
	end
	return true
end

local function table_align(cell)
	local left = cell:sub(1, 1) == ":"
	local right = cell:sub(-1) == ":"
	if left and right then
		return "center"
	end
	if right then
		return "right"
	end
	if left then
		return "left"
	end
	return nil
end

local function starts_block(lines, index)
	local line = lines[index]
	if not line or is_blank(line) then
		return true
	end
	if line:match("^%s*```") then
		return true
	end
	if line:match("^%s*#+%s+") then
		return true
	end
	if is_hr(line) then
		return true
	end
	if line:match("^%s*[-%+*]%s+") then
		return true
	end
	if line:match("^%s*%d+%.%s+") then
		return true
	end
	if line:match("^%s*>%s?") then
		return true
	end
	if line:match("^%s*<") then
		return true
	end
	if line:find("|", 1, true) and is_table_sep(lines[index + 1]) then
		return true
	end
	return false
end

local function render_inline(text, ctx)
	local out = {}
	local i = 1
	local length = #text
	local escape = ctx.escape
	while i <= length do
		local c = text:sub(i, i)
		if c == "`" then
			local close = text:find("`", i + 1, true)
			if close then
				out[#out + 1] = "<code>" .. escape(text:sub(i + 1, close - 1)) .. "</code>"
				i = close + 1
			else
				out[#out + 1] = escape(c)
				i = i + 1
			end
		elseif c == "[" then
			local close_bracket = text:find("]", i + 1, true)
			if close_bracket and text:sub(close_bracket + 1, close_bracket + 1) == "(" then
				local close_paren = text:find(")", close_bracket + 2, true)
				if close_paren then
					local label = text:sub(i + 1, close_bracket - 1)
					local target = trim(text:sub(close_bracket + 2, close_paren - 1))
					local href = ctx.resolve_link(target)
					local external = href:match("^https?://") ~= nil
					local attrs = ' href="' .. escape(href) .. '"'
					if external then
						attrs = attrs .. ' target="_blank" rel="noopener noreferrer"'
					end
					out[#out + 1] = "<a" .. attrs .. ">" .. render_inline(label, ctx) .. "</a>"
					i = close_paren + 1
				else
					out[#out + 1] = escape(c)
					i = i + 1
				end
			else
				out[#out + 1] = escape(c)
				i = i + 1
			end
		elseif c == "*" then
			if text:sub(i + 1, i + 1) == "*" then
				local close = text:find("**", i + 2, true)
				if close and close > i + 2 then
					local inner = text:sub(i + 2, close - 1)
					out[#out + 1] = "<strong>" .. render_inline(inner, ctx) .. "</strong>"
					i = close + 2
				else
					out[#out + 1] = escape("*")
					i = i + 1
				end
			else
				local close = text:find("*", i + 1, true)
				if close and close > i + 1 then
					local inner = text:sub(i + 1, close - 1)
					out[#out + 1] = "<em>" .. render_inline(inner, ctx) .. "</em>"
					i = close + 1
				else
					out[#out + 1] = escape("*")
					i = i + 1
				end
			end
		elseif c == "\\" then
			local next_char = text:sub(i + 1, i + 1)
			if next_char == "\n" then
				out[#out + 1] = "<br>"
				i = i + 2
			else
				out[#out + 1] = escape(c)
				i = i + 1
			end
		elseif c == "\n" then
			out[#out + 1] = " "
			i = i + 1
		else
			local j = i + 1
			while j <= length do
				local cj = text:sub(j, j)
				if cj == "`" or cj == "[" or cj == "*" or cj == "\\" or cj == "\n" then
					break
				end
				j = j + 1
			end
			out[#out + 1] = escape(text:sub(i, j - 1))
			i = j
		end
	end
	return table.concat(out)
end

local function render_code_block(code, info, ctx)
	local language = trim(info or "")
	local lang = language:lower()
	local label = language ~= "" and language or "text"
	if lang == "" then
		lang = "text"
	end
	local highlighted = Highlight.Code(code, lang, ctx.escape)
	if lang == "lua" or lang == "luajit" then
		ctx.lua_examples = ctx.lua_examples + 1
	end
	return table.concat({
		'<div class="code-block" data-language="', ctx.escape(label), '">',
		'<div class="code-head"><span class="code-lang">', ctx.escape(label), "</span>",
		'<button class="copy-button" type="button" data-copy aria-label="Copy code">Copy</button></div>',
		'<pre><code class="language-', ctx.escape(lang), '">', highlighted, "</code></pre></div>",
	})
end

local function render_table(lines, start_index, ctx)
	local header = split_table_row(lines[start_index])
	local separators = split_table_row(lines[start_index + 1])
	local alignments = {}
	for i = 1, #header do
		alignments[i] = table_align(separators[i] or "")
	end
	local out = { '<div class="table-wrap"><table><thead><tr>' }
	for i = 1, #header do
		local align = alignments[i] and (' style="text-align:' .. alignments[i] .. '"') or ""
		out[#out + 1] = "<th" .. align .. ">" .. render_inline(header[i], ctx) .. "</th>"
	end
	out[#out + 1] = "</tr></thead><tbody>"
	local index = start_index + 2
	while index <= #lines do
		local line = lines[index]
		if is_blank(line) or not line:find("|", 1, true) then
			break
		end
		local cells = split_table_row(line)
		out[#out + 1] = "<tr>"
		for i = 1, #header do
			local align = alignments[i] and (' style="text-align:' .. alignments[i] .. '"') or ""
			out[#out + 1] = "<td" .. align .. ">" .. render_inline(cells[i] or "", ctx) .. "</td>"
		end
		out[#out + 1] = "</tr>"
		index = index + 1
	end
	out[#out + 1] = "</tbody></table></div>"
	return table.concat(out), index
end

local function render_list(lines, start_index, ctx)
	local items = {}
	local index = start_index
	while index <= #lines do
		local line = lines[index]
		if is_blank(line) then
			break
		end
		local indent_text, _, text = line:match("^(%s*)([-%+*])%s+(.*)$")
		local tag = "ul"
		if not indent_text then
			indent_text, _, text = line:match("^(%s*)(%d+)%.%s+(.*)$")
			tag = "ol"
		end
		if indent_text then
			local expanded = indent_text:gsub("\t", "  ")
			items[#items + 1] = { indent = #expanded, tag = tag, text = text }
			index = index + 1
		elseif #items > 0 and line:match("^%s+%S") then
			items[#items].text = items[#items].text .. "\n" .. trim(line)
			index = index + 1
		else
			break
		end
	end
	local out = {}
	local stack = {}
	local function close_list()
		local top = stack[#stack]
		out[#out + 1] = "</li></" .. top.tag .. ">"
		stack[#stack] = nil
	end
	for i = 1, #items do
		local item = items[i]
		while #stack > 0 and stack[#stack].indent > item.indent do
			close_list()
		end
		if #stack > 0 and stack[#stack].indent == item.indent and stack[#stack].tag ~= item.tag then
			close_list()
		end
		if #stack == 0 or stack[#stack].indent < item.indent then
			out[#out + 1] = "<" .. item.tag .. ">"
			stack[#stack + 1] = { indent = item.indent, tag = item.tag, open_item = false }
		end
		local top = stack[#stack]
		if top.open_item then
			out[#out + 1] = "</li>"
		end
		out[#out + 1] = "<li>" .. render_inline(item.text, ctx)
		top.open_item = true
	end
	while #stack > 0 do
		close_list()
	end
	return table.concat(out), index
end

local function split_lines(source)
	local lines = {}
	local normalized = source:gsub("\r\n", "\n"):gsub("\r", "\n")
	for line in (normalized .. "\n"):gmatch("(.-)\n") do
		lines[#lines + 1] = line
	end
	return lines
end

function Markdown.Render(source, options)
	options = options or {}
	local escape = options.escape or default_escape
	local ctx = {
		escape = escape,
		resolve_link = options.resolve_link or function(target)
			return target
		end,
		used_ids = {},
		headings = {},
		lua_examples = 0,
		title = nil,
	}
	local lines = split_lines(source)
	local out = {}
	local i = 1
	while i <= #lines do
		local line = lines[i]
		if is_blank(line) then
			i = i + 1
		elseif line:match("^%s*```") then
			local info = line:match("^%s*```(.*)$")
			local code_lines = {}
			local j = i + 1
			while j <= #lines and not lines[j]:match("^%s*```%s*$") do
				code_lines[#code_lines + 1] = lines[j]
				j = j + 1
			end
			out[#out + 1] = render_code_block(table.concat(code_lines, "\n"), info, ctx)
			i = j + 1
		elseif line:match("^%s*#+%s+") then
			local hashes, raw = line:match("^%s*(#+)%s+(.*)$")
			local level = math.min(#hashes, 6)
			local text = trim(raw)
			local plain = heading_plain(text)
			local id = slugify(plain, ctx.used_ids)
			ctx.headings[#ctx.headings + 1] = { level = level, text = plain, id = id }
			if level == 1 and not ctx.title then
				ctx.title = plain
			end
			out[#out + 1] = string.format(
				'<h%d id="%s">%s<a class="heading-anchor" href="#%s" aria-label="Permalink to %s">#</a></h%d>',
				level,
				ctx.escape(id),
				render_inline(text, ctx),
				ctx.escape(id),
				ctx.escape(plain),
				level
			)
			i = i + 1
		elseif is_hr(line) then
			out[#out + 1] = "<hr>"
			i = i + 1
		elseif line:find("|", 1, true) and is_table_sep(lines[i + 1]) then
			local html, next_index = render_table(lines, i, ctx)
			out[#out + 1] = html
			i = next_index
		elseif line:match("^%s*[-%+*]%s+") or line:match("^%s*%d+%.%s+") then
			local html, next_index = render_list(lines, i, ctx)
			out[#out + 1] = html
			i = next_index
		elseif line:match("^%s*>%s?") then
			local quote_lines = {}
			local j = i
			while j <= #lines and lines[j]:match("^%s*>%s?") do
				quote_lines[#quote_lines + 1] = lines[j]:gsub("^%s*>%s?", "")
				j = j + 1
			end
			out[#out + 1] = "<blockquote><p>" .. render_inline(table.concat(quote_lines, "\n"), ctx) .. "</p></blockquote>"
			i = j
		elseif line:match("^%s*<") then
			local raw_lines = {}
			local j = i
			while j <= #lines and not is_blank(lines[j]) do
				raw_lines[#raw_lines + 1] = lines[j]
				j = j + 1
			end
			local raw = table.concat(raw_lines, "\n"):gsub('src="logo%.png"', 'src="/logo.png"')
			out[#out + 1] = raw
			i = j
		else
			local paragraph = {}
			local j = i
			while j <= #lines and not starts_block(lines, j) do
				paragraph[#paragraph + 1] = lines[j]
				j = j + 1
			end
			if #paragraph == 0 then
				paragraph[1] = lines[i]
				j = i + 1
			end
			out[#out + 1] = "<p>" .. render_inline(table.concat(paragraph, "\n"), ctx) .. "</p>"
			i = j
		end
	end
	return {
		html = table.concat(out, "\n"),
		title = ctx.title,
		headings = ctx.headings,
		lua_examples = ctx.lua_examples,
	}
end

return Markdown
