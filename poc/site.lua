local Markdown = require("markdown")

local Site = {}
Site.__index = Site

local CONTENT_TYPES = {
	css = "text/css; charset=utf-8",
	js = "application/javascript; charset=utf-8",
	svg = "image/svg+xml",
	png = "image/png",
	ttf = "font/ttf",
	html = "text/html; charset=utf-8",
	json = "application/json; charset=utf-8",
}

local function read_file(path)
	local file, err = io.open(path, "rb")
	if not file then
		return nil, err
	end
	local data = file:read("*a")
	file:close()
	return data
end

local function trim(text)
	return (text:match("^%s*(.-)%s*$"))
end

local function hash_text(text)
	local hash = 5381
	for i = 1, #text do
		hash = (hash * 33 + text:byte(i)) % 2147483647
	end
	return string.format("%07x", hash)
end

local function plain_text(source)
	local parts = {}
	local in_fence = false
	for line in (source:gsub("\r\n", "\n") .. "\n"):gmatch("(.-)\n") do
		if line:match("^%s*```") then
			in_fence = not in_fence
		elseif in_fence then
			parts[#parts + 1] = line
		elseif line:match("^%s*|?%s*:?%-+:?[%s|:%-]*$") then
			parts[#parts + 1] = ""
		elseif line:match("^%s*%-%-%-+%s*$") then
			parts[#parts + 1] = ""
		else
			local text = line
			text = text:gsub("^%s*#+%s+", "")
			text = text:gsub("^%s*>%s?", "")
			text = text:gsub("^%s*[-%+*]%s+", "")
			text = text:gsub("^%s*%d+%.%s+", "")
			text = text:gsub("%|", " ")
			text = text:gsub("`([^`]*)`", "%1")
			text = text:gsub("!?%[([^%]]*)%]%([^%)]*%)", "%1")
			text = text:gsub("%*%*(.-)%*%*", "%1")
			text = text:gsub("%*(.-)%*", "%1")
			text = text:gsub("<[^>]->", " ")
			text = text:gsub("\\$", "")
			parts[#parts + 1] = text
		end
	end
	local joined = table.concat(parts, " ")
	joined = joined:gsub("%s+", " ")
	return trim(joined)
end

local function parse_sidebar(source)
	local sections = {}
	local current = nil
	for line in (source:gsub("\r\n", "\n") .. "\n"):gmatch("(.-)\n") do
		local heading = line:match("^%*%*(.-)%*%*%s*$")
		if heading then
			current = { title = heading, items = {} }
			sections[#sections + 1] = current
		else
			local label, target = line:match("^%s*[-%*]%s*%[(.-)%]%((.-)%)%s*$")
			if label then
				if not current then
					current = { title = "Documentation", items = {} }
					sections[#sections + 1] = current
				end
				local slug = (target:match("^([^#]+)") or target):gsub("%.md$", "")
				current.items[#current.items + 1] = { label = label, slug = slug }
			end
		end
	end
	return sections
end

local function make_resolver(lookup)
	return function(target)
		local href = trim(target or "")
		if href:match("^%a[%w+.-]*:") or href:match("^//") or href:sub(1, 1) == "#" or href:sub(1, 1) == "/" then
			return href
		end
		href = href:gsub("^%./", "")
		local page, anchor = href:match("^([^#]*)#?(.*)$")
		page = trim(page or ""):gsub("%.md$", "")
		if page == "" then
			return "#" .. (anchor or "")
		end
		local canonical = lookup[page:lower()]
		if not canonical then
			return target
		end
		if anchor and anchor ~= "" then
			return "/docs/" .. canonical .. "#" .. anchor
		end
		return "/docs/" .. canonical
	end
end

local function load_asset(assets, directory, name)
	local path = directory .. "/" .. name
	local data, err = read_file(path)
	if not data then
		return nil, string.format("cannot read asset %s: %s", path, tostring(err))
	end
	local extension = name:match("%.([%w]+)$") or ""
	local asset = {
		name = name,
		path = path,
		body = data,
		etag = '"' .. hash_text(data) .. '"',
		content_type = CONTENT_TYPES[extension:lower()] or "application/octet-stream",
		cache_control = "no-cache",
	}
	assets[name] = asset
	return asset
end

function Site.new(selenite, options)
	local self = setmetatable({}, Site)
	self.selenite = selenite
	self.docs_dir = options.docs_dir
	self.assets_dir = options.assets_dir
	self.assets = {}
	self.pages = {}
	self.page_list = {}
	self.search_records = {}
	self.runtime_name = (rawget(_G, "jit") and rawget(_G, "jit").version) or _VERSION

	self.escape = function(value)
		local text = value == nil and "" or tostring(value)
		local escaped = selenite.codecs.html.escape(text)
		return escaped or ""
	end

	local sidebar_path = self.docs_dir .. "/_Sidebar.md"
	local sidebar_source, sidebar_err = read_file(sidebar_path)
	if not sidebar_source then
		return nil, string.format("cannot read %s: %s", sidebar_path, tostring(sidebar_err))
	end
	local sections = parse_sidebar(sidebar_source)
	local lookup = {}
	local flat_items = {}
	for _, section in ipairs(sections) do
		for _, item in ipairs(section.items) do
			local key = item.slug:lower()
			lookup[key] = item.slug
			flat_items[#flat_items + 1] = {
				label = item.label,
				slug = item.slug,
				section = section.title,
			}
		end
	end
	if #flat_items == 0 then
		return nil, "sidebar contains no documentation links"
	end

	self.sections = sections
	self.lookup = lookup
	local resolve_link = make_resolver(lookup)

	local total_examples = 0
	local home_source = nil
	for order, item in ipairs(flat_items) do
		local page_path = self.docs_dir .. "/" .. item.slug .. ".md"
		local source, read_err = read_file(page_path)
		if not source then
			return nil, string.format("cannot read %s: %s", page_path, tostring(read_err))
		end
		if item.slug:lower() == "home" then
			home_source = source
		end
		local rendered = Markdown.Render(source, {
			escape = self.escape,
			resolve_link = resolve_link,
		})
		local page = {
			slug = item.slug,
			label = item.label,
			title = rendered.title or item.label,
			section = item.section,
			html = rendered.html,
			headings = rendered.headings,
			lua_examples = rendered.lua_examples,
			plain = plain_text(source),
			order = order,
		}
		for _, heading in ipairs(page.headings) do
			if heading.level == 2 or heading.level == 3 then
				if not page.summary then
					page.summary = heading.text
				end
				break
			end
		end
		if not page.summary then
			page.summary = trim(page.plain:sub(1, 180))
		end
		total_examples = total_examples + rendered.lua_examples
		self.page_list[#self.page_list + 1] = page
		self.pages[item.slug:lower()] = page
	end

	for i = 1, #self.page_list do
		local page = self.page_list[i]
		page.prev = self.page_list[i - 1]
		page.next = self.page_list[i + 1]
	end

	self.lua_examples = total_examples
	self.default_slug = lookup["home"] or self.page_list[1].slug
	self.home = self.pages[self.default_slug:lower()]

	local module_count = 0
	if home_source then
		for line in (home_source .. "\n"):gmatch("(.-)\n") do
			if line:match("^%s*|%s*`selenite%.[%w_]+`") then
				module_count = module_count + 1
			end
		end
	end
	if module_count == 0 then
		module_count = 12
	end
	self.module_count = module_count

	for i = 1, #self.page_list do
		local page = self.page_list[i]
		local heading_texts = {}
		for _, heading in ipairs(page.headings) do
			if heading.level >= 2 and heading.level <= 3 then
				heading_texts[#heading_texts + 1] = heading.text
			end
		end
		self.search_records[#self.search_records + 1] = {
			title = page.title,
			link = "/docs/" .. page.slug,
			section = page.section,
			headings = heading_texts,
			text = page.plain,
		}
	end
	local search_json, search_err = selenite.codecs.json.encode(self.search_records)
	if not search_json then
		return nil, "failed to encode search index: " .. tostring(search_err and search_err.message or search_err)
	end
	self.search_json = search_json
	self.search_asset = {
		name = "search.json",
		body = search_json,
		etag = '"' .. hash_text(search_json) .. '"',
		content_type = CONTENT_TYPES.json,
		cache_control = "no-cache",
	}

	for _, name in ipairs({ "style.css", "app.js", "visitor.ttf" }) do
		local _, asset_err = load_asset(self.assets, self.assets_dir, name)
		if asset_err and (name == "style.css" or name == "app.js" or name == "visitor.ttf") then
			return nil, asset_err
		end
	end

	local function load_image_asset(name, preferred_path, content_type)
		local image_path = preferred_path or (self.docs_dir .. "/" .. name)
		local image_data, image_err = read_file(image_path)
		if not image_data then
			for _, fallback_path in ipairs({
				self.docs_dir .. "/../" .. name,
				self.docs_dir .. "/../wiki/" .. name,
			}) do
				image_data, image_err = read_file(fallback_path)
				if image_data then
					image_path = fallback_path
					break
				end
			end
		end
		if not image_data then
			return nil, string.format("cannot read %s: %s", tostring(image_path), tostring(image_err))
		end
		self.assets[name] = {
			name = name,
			path = image_path,
			body = image_data,
			etag = '"' .. hash_text(image_data) .. '"',
			content_type = content_type,
			cache_control = "no-cache",
		}
		return true
	end

	local logo_ok, logo_err = load_image_asset("logo.png", options.logo_path, CONTENT_TYPES.png)
	if not logo_ok then
		return nil, logo_err
	end
	local icon_ok, icon_err = load_image_asset("icon.png", options.icon_path, CONTENT_TYPES.png)
	if not icon_ok then
		icon_ok, icon_err = load_image_asset("icon.png", self.docs_dir .. "/logo.png", CONTENT_TYPES.png)
	end
	if not icon_ok then
		icon_ok, icon_err = load_image_asset("icon.png", options.logo_path, CONTENT_TYPES.png)
	end
	if not icon_ok then
		return nil, icon_err
	end

	return self
end

function Site:GetPage(name)
	if not name then
		return nil
	end
	local key = trim(tostring(name)):lower()
	return self.pages[key]
end

function Site:GetAsset(name)
	if name == "search.json" then
		return self.search_asset
	end
	return self.assets[name]
end

function Site:PageEtag(page)
	if not page.rendered_etag then
		page.rendered_etag = '"' .. hash_text(page.html) .. '"'
	end
	return page.rendered_etag
end

function Site:Summary()
	return {
		pages = #self.page_list,
		modules = self.module_count,
		lua_examples = self.lua_examples,
	}
end

return Site
