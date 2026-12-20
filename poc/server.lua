local function script_directory()
	local source = debug.getinfo(1, "S").source or ""
	if source:sub(1, 1) == "@" then
		source = source:sub(2)
	end
	source = source:gsub("\\", "/")
	local directory = source:match("^(.*)/")
	if not directory or directory == "" then
		return "."
	end
	return directory
end

local function file_exists(path)
	local file = io.open(path, "rb")
	if file then
		file:close()
		return true
	end
	return false
end

local function read_text_file(path)
	local file, err = io.open(path, "rb")
	if not file then
		return nil, err
	end
	local data = file:read("*a")
	file:close()
	return data
end

local function hash_text(text)
	local hash = 5381
	for i = 1, #text do
		hash = (hash * 33 + text:byte(i)) % 2147483647
	end
	return string.format("%07x", hash)
end

local function make_etag(text)
	return '"' .. hash_text(text) .. '"'
end

local SCRIPT_DIR = script_directory()
local REPO_DIR = SCRIPT_DIR .. "/.."
local ASSETS_DIR = SCRIPT_DIR .. "/assets"
local LOGO_PATH = REPO_DIR .. "/logo.png"

local function usage()
	local lines = {
		"Usage: luajit poc/server.lua [options]",
		"",
		"Options:",
		"  --host <address>   Bind address, default 127.0.0.1",
		"  --port <number>    Bind port, default 8080, 0 picks an ephemeral port",
		"  --docs <path>      Markdown docs directory, default ../wiki",
		"  --tls-cert <path>  PEM certificate file, enables HTTPS when paired with --tls-key",
		"  --tls-key <path>   PEM private key file, enables HTTPS when paired with --tls-cert",
		"  --status-file <path>  Updater status JSON file",
		"  --help             Show this help",
		"",
		"Environment:",
		"  SELENITE_MODULE_PATH  Override the Selenite shared library path",
		"  SELENITE_DOCS_DIR     Override the Markdown docs directory",
		"  POC_HOST, POC_PORT    Override the default bind address and port",
		"  POC_TLS_CERT, POC_TLS_KEY  Certificate and key paths for HTTPS",
		"  POC_STATUS_FILE       Updater status JSON file",
		"  POC_MODULE_SOURCE     Module origin label, such as ci or local",
		"  POC_MODULE_SHA        Commit SHA the loaded module was built from",
		"  POC_QUIET=1           Disable request logging",
	}
	print(table.concat(lines, "\n"))
end

local function parse_options(argv)
	local options = {
		host = os.getenv("POC_HOST") or "127.0.0.1",
		port = tonumber(os.getenv("POC_PORT") or "8080"),
		docs = os.getenv("SELENITE_DOCS_DIR"),
		tls_cert = os.getenv("POC_TLS_CERT"),
		tls_key = os.getenv("POC_TLS_KEY"),
		status_file = os.getenv("POC_STATUS_FILE"),
	}
	local index = 1
	while index <= #argv do
		local flag = argv[index]
		if flag == "--help" or flag == "-h" then
			usage()
			return nil
		elseif flag == "--host" or flag == "--port" or flag == "--docs" or flag == "--tls-cert" or flag == "--tls-key" or flag == "--status-file" then
			local value = argv[index + 1]
			if not value then
				error("missing value for " .. flag, 0)
			end
			if flag == "--host" then
				options.host = value
			elseif flag == "--port" then
				options.port = tonumber(value)
			elseif flag == "--docs" then
				options.docs = value
			elseif flag == "--tls-cert" then
				options.tls_cert = value
			elseif flag == "--tls-key" then
				options.tls_key = value
			else
				options.status_file = value
			end
			index = index + 2
		else
			error("unknown argument: " .. tostring(flag), 0)
		end
	end
	if not options.host or options.host == "" then
		error("host must not be empty", 0)
	end
	if not options.port or options.port < 0 or options.port > 65535 or options.port % 1 ~= 0 then
		error("port must be an integer from 0 to 65535", 0)
	end
	if not options.docs or options.docs == "" then
		options.docs = REPO_DIR .. "/wiki"
	end
	if options.tls_cert == "" then
		options.tls_cert = nil
	end
	if options.tls_key == "" then
		options.tls_key = nil
	end
	if options.status_file == "" then
		options.status_file = nil
	end
	if options.tls_cert and not options.tls_key then
		error("--tls-key is required with --tls-cert", 0)
	end
	if options.tls_key and not options.tls_cert then
		error("--tls-cert is required with --tls-key", 0)
	end
	if not options.status_file then
		options.status_file = REPO_DIR .. "/.poc-status.json"
	end
	return options
end

local function module_candidates()
	return {
		REPO_DIR .. "/build/windows-x64/bin/Release/selenite_vjit_win64.dll",
		REPO_DIR .. "/build/windows-x64/bin/Debug/selenite_vjit_win64.dll",
		REPO_DIR .. "/build/windows-x64-sodium-off/bin/Release/selenite_vjit_win64.dll",
		REPO_DIR .. "/build/windows-x86/bin/Release/selenite_vjit_win86.dll",
		REPO_DIR .. "/build/linux-x64/bin/Release/selenite_vjit_linux64.so",
		REPO_DIR .. "/build/linux-x86/bin/Release/selenite_vjit_linux86.so",
		REPO_DIR .. "/build/linux-arm64/bin/Release/selenite_vjit_linuxarm64.so",
		REPO_DIR .. "/build/linux-arm/bin/Release/selenite_vjit_linuxarm.so",
		REPO_DIR .. "/selenite.dll",
		REPO_DIR .. "/selenite.so",
		"selenite.dll",
		"selenite.so",
	}
end

local function load_selenite()
	local existing = rawget(_G, "selenite")
	if type(existing) == "table" then
		return existing, nil
	end
	local module_path = os.getenv("SELENITE_MODULE_PATH")
	if not module_path or module_path == "" then
		for _, candidate in ipairs(module_candidates()) do
			if file_exists(candidate) then
				module_path = candidate
				break
			end
		end
	end
	if module_path then
		if not file_exists(module_path) then
			return nil, "Selenite module not found at " .. module_path
		end
		local loader, load_err = package.loadlib(module_path, "luaopen_selenite")
		if not loader then
			return nil, "cannot load " .. module_path .. ": " .. tostring(load_err)
		end
		local ok, module = pcall(loader, "selenite")
		if not ok then
			return nil, "Selenite loader failed: " .. tostring(module)
		end
		if type(module) ~= "table" then
			module = rawget(_G, "selenite")
		end
		if type(module) ~= "table" then
			return nil, "Selenite loader did not return a module table"
		end
		package.loaded["selenite"] = module
		return module, module_path
	end
	local ok, module = pcall(require, "selenite")
	if ok and type(module) == "table" then
		return module, nil
	end
	return nil, "Selenite module not found. Set SELENITE_MODULE_PATH or build the module first."
end

local function main()
	local options = parse_options(arg or {})
	if not options then
		return
	end

	package.path = SCRIPT_DIR .. "/?.lua;" .. package.path

	local selenite, module_path = load_selenite()
	if not selenite then
		error(module_path, 0)
	end

	local runtime_name = (rawget(_G, "jit") and rawget(_G, "jit").version) or _VERSION

local Chat = require("chat")
local Site = require("site")
local Version = require("version")
local Views = require("views")

	local version_info = Version.Collect(selenite, {
		repo_dir = REPO_DIR,
		module_source = os.getenv("POC_MODULE_SOURCE"),
		module_sha = os.getenv("POC_MODULE_SHA"),
	})

	local site, site_err = Site.new(selenite, {
		docs_dir = options.docs,
		assets_dir = ASSETS_DIR,
		logo_path = LOGO_PATH,
	})
	if not site then
		error(tostring(site_err), 0)
	end
	site.runtime_name = runtime_name
	site.version = version_info

	local page_cache = {}
	for _, page in ipairs(site.page_list) do
		local html = Views.Page(site, page)
		page_cache[page.slug:lower()] = {
			page = page,
			html = html,
			etag = make_etag(html),
		}
	end

	local scheme = "http"
	local tls_options = {}
	if options.tls_cert then
		local cert_pem, cert_err = read_text_file(options.tls_cert)
		if not cert_pem then
			error("cannot read TLS certificate " .. options.tls_cert .. ": " .. tostring(cert_err), 0)
		end
		local key_pem, key_err = read_text_file(options.tls_key)
		if not key_pem then
			error("cannot read TLS key " .. options.tls_key .. ": " .. tostring(key_err), 0)
		end
		tls_options.tls = true
		tls_options.cert_pem = cert_pem
		tls_options.key_pem = key_pem
		scheme = "https"
	end

	local function read_updater_status()
		local text = read_text_file(options.status_file)
		if not text or text == "" then
			return nil
		end
		local ok, value = pcall(selenite.codecs.json.decode, text)
		if ok and type(value) == "table" then
			return value
		end
		return nil
	end

	local started_at = os.date("!%Y-%m-%dT%H:%M:%SZ")
	local started_mono = selenite.util.now()
	local request_count = 0
	local server = nil

	local function get_header(headers, name)
		local direct = headers[name]
		if direct ~= nil then
			return direct
		end
		local wanted = name:lower()
		for key, value in pairs(headers) do
			if type(key) == "string" and key:lower() == wanted then
				return value
			end
		end
		return nil
	end

	local function send_with_cache(req, res, status, body, content_type, cache_control, etag)
		res:status(status)
		res:header("content-type", content_type)
		if cache_control then
			res:header("cache-control", cache_control)
		end
		if etag then
			res:header("etag", etag)
			local if_none_match = get_header(req.headers, "if-none-match")
			if if_none_match then
				for token in tostring(if_none_match):gmatch("[^,]+") do
					local tag = token:match("^%s*(.-)%s*$")
					if tag == etag or tag == "*" or tag == "W/" .. etag then
						res:status(304)
						res:send("")
						return
					end
				end
			end
		end
		res:send(body)
	end

	local function send_asset(req, res, asset)
		send_with_cache(req, res, 200, asset.body, asset.content_type, asset.cache_control, asset.etag)
	end

	local function send_html(req, res, status, html, cache_control, etag)
		send_with_cache(req, res, status, html, "text/html; charset=utf-8", cache_control, etag)
	end

	local function not_found(req, res)
		local html = Views.NotFound(site, req.path)
		send_html(req, res, 404, html, "no-cache", nil)
	end

	local chat = nil

	local function build_stats()
		return {
			ok = true,
			module = "selenite",
			version = version_info.display,
			module_version = version_info.base,
			git_sha = version_info.sha,
			git_branch = version_info.branch,
			git_tag = version_info.tag,
			git_dirty = version_info.dirty,
			module_source = version_info.module_source,
			module_sha = version_info.module_sha,
			lua = runtime_name,
			pages = #site.page_list,
			modules = site.module_count,
			lua_examples = site.lua_examples,
			search_index_bytes = #site.search_json,
			requests = request_count,
			uptime_seconds = math.floor(selenite.util.now() - started_mono),
			started_at = started_at,
			host = options.host,
			port = server and server:port() or options.port,
			scheme = scheme,
			tls = scheme == "https",
			compression = true,
			chat = chat and chat.Stats() or {
				clients = 0,
				messages = 0,
				history = 0,
			},
		}
	end

	local serve_options = {
		compression = true,
		compression_min_bytes = 256,
		expose_errors = false,
		on_request = function(req, res)
			if req.method ~= "GET" and req.method ~= "HEAD" then
				res:status(405)
				res:header("allow", "GET, HEAD")
				res:header("content-type", "text/plain; charset=utf-8")
				res:header("cache-control", "no-store")
				res:send("method not allowed")
				return
			end
			not_found(req, res)
		end,
	}
	for key, value in pairs(tls_options) do
		serve_options[key] = value
	end
	local serve_err
	server, serve_err = selenite.http.serve(options.host, options.port, serve_options)
	if not server then
		local detail = type(serve_err) == "table" and serve_err.message or serve_err
		error("failed to bind " .. options.host .. ":" .. tostring(options.port) .. (detail and (": " .. tostring(detail)) or ""), 0)
	end

	server:use(function(req, res, next)
		request_count = request_count + 1
		res:header("x-content-type-options", "nosniff")
		res:header("x-frame-options", "DENY")
		res:header("referrer-policy", "strict-origin-when-cross-origin")
		res:header("pragma", "no-cache")
		res:header("expires", "0")
		next()
	end)

	if os.getenv("POC_QUIET") ~= "1" then
		server:use(function(req, res, next)
			print(string.format("[%s] %s %s", os.date("%H:%M:%S"), req.method, req.path))
			next()
		end)
	end

	chat = Chat.Attach(selenite, server)

	local function register(path, handler)
		server:get(path, handler)
		server:head(path, handler)
	end

	register("/", function(req, res)
		local stats = build_stats()
		local render_start = selenite.util.now()
		local html = Views.Landing(site, stats, "__LANDING_RENDER_MS__", read_updater_status())
		local elapsed_ms = (selenite.util.now() - render_start) * 1000
		html = html:gsub("__LANDING_RENDER_MS__", string.format("%.2f ms", elapsed_ms))
		send_html(req, res, 200, html, "no-store", nil)
	end)

	local function redirect_to_home(req, res)
		res:header("cache-control", "no-store")
		res:redirect("/docs/" .. site.default_slug, 302)
	end
	register("/docs", redirect_to_home)
	register("/docs/", redirect_to_home)

	register("/chat", function(req, res)
		res:header("cache-control", "no-store")
		res:redirect("/#chat", 302)
	end)

	register("/docs/:page", function(req, res)
		local entry = page_cache[(req.params.page or ""):lower()]
		if not entry then
			not_found(req, res)
			return
		end
		send_html(req, res, 200, entry.html, "no-cache", entry.etag)
	end)

	register("/assets/*", function(req, res)
		local asset = site:GetAsset(req.params.rest or "")
		if not asset then
			res:status(404)
			res:header("content-type", "text/plain; charset=utf-8")
			res:header("cache-control", "no-store")
			res:send("asset not found")
			return
		end
		send_asset(req, res, asset)
	end)

	register("/logo.png", function(req, res)
		send_asset(req, res, site:GetAsset("logo.png"))
	end)

	register("/icon.png", function(req, res)
		send_asset(req, res, site:GetAsset("icon.png"))
	end)

	register("/favicon.ico", function(req, res)
		res:status(204)
		res:header("cache-control", "no-cache")
		res:send("")
	end)

	register("/api/search.json", function(req, res)
		send_asset(req, res, site:GetAsset("search.json"))
	end)

	register("/api/stats", function(req, res)
		local json, encode_err = selenite.codecs.json.encode(build_stats(), { pretty = true })
		if not json then
			res:status(500)
			res:header("content-type", "application/json; charset=utf-8")
			res:header("cache-control", "no-store")
			res:send('{"ok":false}')
			return
		end
		res:status(200)
		res:header("content-type", "application/json; charset=utf-8")
		res:header("cache-control", "no-store")
		res:send(json)
	end)

	register("/api/status", function(req, res)
		local payload = {
			ok = true,
			version = version_info,
			runtime = runtime_name,
			requests = request_count,
			uptime_seconds = math.floor(selenite.util.now() - started_mono),
			started_at = started_at,
			now = os.date("!%Y-%m-%dT%H:%M:%SZ"),
			server = {
				host = options.host,
				port = server and server:port() or options.port,
				scheme = scheme,
				tls = scheme == "https",
			},
			updater = read_updater_status() or {
				available = false,
				state = "unavailable",
				message = "Updater status is unavailable",
			},
			chat = chat and chat.Stats() or {
				clients = 0,
				messages = 0,
				history = 0,
			},
		}
		local json, encode_err = selenite.codecs.json.encode(payload, { pretty = true })
		if not json then
			res:status(500)
			res:header("content-type", "application/json; charset=utf-8")
			res:header("cache-control", "no-store")
			res:send('{"ok":false}')
			return
		end
		res:status(200)
		res:header("content-type", "application/json; charset=utf-8")
		res:header("cache-control", "no-store")
		res:send(json)
	end)

	register("/health", function(req, res)
		res:header("cache-control", "no-store")
		res:status(200)
		res:json({ ok = true })
	end)

	local display_host = options.host
	if display_host == "0.0.0.0" or display_host == "::" then
		display_host = "127.0.0.1"
	end
	print(string.format("Selenite docs PoC listening on %s://%s:%d", scheme, display_host, server:port()))
	print(string.format("  version:  %s", version_info.display))
	print(string.format("  runtime:  %s", runtime_name))
	print(string.format("  library:  %s", tostring(module_path or "preloaded")))
	print(string.format("  docs:     %d pages, %d Lua examples from %s", #site.page_list, site.lua_examples, options.docs))
	print(string.format("  tls:      %s", scheme == "https" and "enabled" or "disabled"))
	print("  routes:   /, /#chat, /chat, /ws/chat, /docs/:page, /assets/*, /api/search.json, /api/stats, /api/status, /health")

	while true do
		selenite.runtime()
		selenite.util.sleep(0.01)
	end
end

local ok, err = pcall(main)
if not ok then
	io.stderr:write("error: " .. tostring(err) .. "\n")
	os.exit(1)
end
