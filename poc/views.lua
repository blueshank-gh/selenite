local Highlight = require("highlight")

local Views = {}

local REPO_URL = "https://github.com/blueshank-gh/selenite"

local ICONS = {
	http = '<circle cx="12" cy="12" r="9"/><path d="M3 12h18"/><path d="M12 3a15 15 0 0 1 0 18"/><path d="M12 3a15 15 0 0 0 0 18"/>',
	websocket = '<path d="M5 12a7 7 0 0 1 14 0"/><path d="M8 12a4 4 0 0 1 8 0"/><circle cx="12" cy="12" r="1.5"/><path d="M12 14v6"/>',
	raw = '<path d="M4 7h6a3 3 0 0 1 3 3v4a3 3 0 0 0 3 3h4"/><circle cx="4" cy="7" r="2"/><circle cx="20" cy="17" r="2"/>',
	rpc = '<path d="M4 8h14"/><path d="M15 5l3 3-3 3"/><path d="M20 16H6"/><path d="M9 13l-3 3 3 3"/>',
	rtc = '<rect x="3" y="6" width="12" height="12" rx="2"/><path d="M15 10l6-3v10l-6-3z"/>',
	crypto = '<rect x="5" y="11" width="14" height="9" rx="2"/><path d="M8 11V8a4 4 0 0 1 8 0v3"/>',
	codecs = '<path d="M8 4C6 4 5 5 5 7v3c0 1-1 2-2 2 1 0 2 1 2 2v3c0 2 1 3 3 3"/><path d="M16 4c2 0 3 1 3 3v3c0 1 1 2 2 2-1 0-2 1-2 2v3c0 2-1 3-3 3"/>',
	buffer = '<path d="M12 3l9 5-9 5-9-5 9-5z"/><path d="M3 12l9 5 9-5"/><path d="M3 16l9 5 9-5"/>',
	util = '<circle cx="12" cy="12" r="9"/><path d="M12 7v5l3 2"/>',
	search = '<circle cx="11" cy="11" r="7"/><path d="M16.5 16.5L21 21"/>',
	menu = '<path d="M4 7h16"/><path d="M4 12h16"/><path d="M4 17h16"/>',
	sun = '<circle cx="12" cy="12" r="4"/><path d="M12 2v2"/><path d="M12 20v2"/><path d="M4.9 4.9l1.4 1.4"/><path d="M17.7 17.7l1.4 1.4"/><path d="M2 12h2"/><path d="M20 12h2"/><path d="M4.9 19.1l1.4-1.4"/><path d="M17.7 6.3l1.4-1.4"/>',
	moon = '<path d="M20 15.5A8.5 8.5 0 1 1 8.5 4 7 7 0 0 0 20 15.5z"/>',
	arrow = '<path d="M5 12h14"/><path d="M13 6l6 6-6 6"/>',
}

local FEATURE_CARDS = {
	{
		icon = "http",
		title = "HTTP client and server",
		text = "Async libcurl client, HTTP/1.1 and HTTP/2 server, routing, middleware, body parsers, compression, and sessions.",
		links = { { label = "HTTP guide", href = "/docs/HTTP" } },
	},
	{
		icon = "websocket",
		title = "WebSocket",
		text = "RFC 6455 client and server on Asio with TLS, subprotocol negotiation, and HTTP upgrade routes.",
		links = { { label = "WebSocket guide", href = "/docs/WebSocket" }, { label = "Live chat demo", href = "/#chat" } },
	},
	{
		icon = "raw",
		title = "Raw TCP and UDP",
		text = "Direct asynchronous sockets with the same owner-thread callback model as the higher-level transports.",
		links = { { label = "Raw sockets", href = "/docs/Raw" } },
	},
	{
		icon = "rpc",
		title = "RPC and messaging",
		text = "JSON-RPC 2.0 over HTTP, an MQTT 3.1.1 client, and NATS core with JetStream, KV, and object store subsets.",
		links = { { label = "RPC", href = "/docs/RPC" }, { label = "MQ", href = "/docs/MQ" }, { label = "NATS", href = "/docs/NATS" } },
	},
	{
		icon = "rtc",
		title = "WebRTC data channels",
		text = "Peer-to-peer data channels through libdatachannel without tying the host to a signaling stack.",
		links = { { label = "RTC guide", href = "/docs/RTC" } },
	},
	{
		icon = "crypto",
		title = "Crypto primitives",
		text = "libsodium wrappers for hashing, key exchange, authenticated encryption, and signed messages.",
		links = { { label = "Sodium guide", href = "/docs/Sodium" } },
	},
	{
		icon = "codecs",
		title = "Codecs",
		text = "JSON, XML, CSV, HTML escaping, form encoding, hex, and base64 helpers that share one error shape.",
		links = { { label = "Codecs guide", href = "/docs/Codecs" } },
	},
	{
		icon = "buffer",
		title = "Binary buffers",
		text = "Mutable binary buffers with metatable access for structured reads and writes without Lua table copies.",
		links = { { label = "Buffer guide", href = "/docs/Buffer" } },
	},
	{
		icon = "util",
		title = "Runtime utilities",
		text = "Monotonic clock, sleep, promises, coroutine await, UUID generation, URL helpers, and DNS resolution.",
		links = { { label = "Utilities", href = "/docs/Util" } },
	},
}

local THEME_SCRIPT = 'try{var t=localStorage.getItem("selenite-theme");var d=window.matchMedia&&window.matchMedia("(prefers-color-scheme: dark)").matches;document.documentElement.setAttribute("data-theme",t||(d?"dark":"light"))}catch(e){document.documentElement.setAttribute("data-theme","light")}'

local HERO_CODE = [[local selenite = require("selenite")

local server = selenite.http.serve("127.0.0.1", 8080, {
    on_request = function(req, res)
        res:header("content-type", "application/json")
        res:send('{"ok":true}')
    end,
})

while true do
    selenite.runtime()
    selenite.util.sleep(0.01)
end]]

local PROOF_CODE = [[server:use(function(req, res, next)
    request_count = request_count + 1
    res:header("x-content-type-options", "nosniff")
    next()
end)

register("/docs/:page", function(req, res)
    local entry = page_cache[(req.params.page or ""):lower()]
    if not entry then
        not_found(req, res)
        return
    end
    send_html(req, res, 200, entry.html, "no-cache", entry.etag)
end)

while true do
    selenite.runtime()
    selenite.util.sleep(0.01)
end]]

local CHAT_CODE = [[local clients = {}
local history = {}

local function broadcast(message)
    local data = selenite.codecs.json.encode(message)
    for id, client in pairs(clients) do
        client.socket:send(data)
    end
end

server:ws("/ws/chat", {
    on_open = function(socket)
        clients[socket:id()] = { socket = socket, name = "guest" }
        socket:send(selenite.codecs.json.encode({
            type = "welcome", history = history,
        }))
        broadcast({ type = "presence", clients = #server:connections() })
    end,
    on_message = function(socket, data)
        local client = clients[socket:id()]
        local ok, frame = pcall(selenite.codecs.json.decode, data)
        if not ok or not client or frame.type ~= "message" then
            return
        end
        local message = {
            type = "message", name = client.name, text = frame.text,
        }
        history[#history + 1] = message
        broadcast(message)
    end,
    on_close = function(socket)
        clients[socket:id()] = nil
        broadcast({ type = "presence", clients = #server:connections() })
    end,
})]]

local function icon(name, class_name)
	return '<svg class="' .. (class_name or "icon") .. '" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">' .. ICONS[name] .. "</svg>"
end

local function format_uptime(seconds)
	seconds = math.max(0, math.floor(seconds or 0))
	if seconds < 60 then
		return tostring(seconds) .. "s"
	end
	if seconds < 3600 then
		return tostring(math.floor(seconds / 60)) .. "m " .. tostring(seconds % 60) .. "s"
	end
	return tostring(math.floor(seconds / 3600)) .. "h " .. tostring(math.floor((seconds % 3600) / 60)) .. "m"
end

local function version_display(site)
	if site.version and site.version.display then
		return tostring(site.version.display)
	end
	return tostring(site.selenite.version or "unknown")
end

local STATUS_LABELS = {
	starting = "Starting",
	checking = "Checking",
	idle = "Up to date",
	pulling = "Pulling",
	waiting_ci = "Waiting for CI",
	downloading = "Fetching CI artifact",
	building = "Rebuilding module",
	restarting = "Restarting",
	ci_failed = "CI failed",
	error = "Update error",
	unavailable = "Updater offline",
}

local function status_label(state)
	return STATUS_LABELS[state] or tostring(state)
end

local function ci_label(ci)
	if type(ci) ~= "table" then
		return "No CI data"
	end
	local status = ci.status and tostring(ci.status) or ""
	local conclusion = ci.conclusion and tostring(ci.conclusion) or nil
	if status == "" then
		return "No CI data"
	end
	local label = status == "completed" and (conclusion or "completed") or status
	if ci.short then
		label = label .. " " .. tostring(ci.short)
	end
	return label
end

local function render_status_panel(site, updater)
	local available = type(updater) == "table" and updater.available ~= false
	local state = available and tostring(updater.state or "idle") or "unavailable"
	local message = available and tostring(updater.message or "") or "Updater status is unavailable"
	local ci = available and type(updater.ci) == "table" and updater.ci or nil
	local ci_url = ci and type(ci.url) == "string" and ci.url:match("^https?://") and ci.url or nil
	local version = site.version or {}
	local commit_parts = {}
	if version.sha then
		commit_parts[#commit_parts + 1] = tostring(version.sha)
	end
	if version.branch then
		commit_parts[#commit_parts + 1] = "on " .. tostring(version.branch)
	end
	if version.dirty then
		commit_parts[#commit_parts + 1] = "(dirty)"
	end
	local commit_text = #commit_parts > 0 and table.concat(commit_parts, " ") or "unknown"
	local module_info = available and type(updater.module) == "table" and updater.module or {}
	local module_source = version.module_source or module_info.source or "local"
	local module_sha = version.module_sha or module_info.sha
	local module_text = tostring(module_source)
	if module_sha then
		module_text = module_text .. " " .. tostring(module_sha)
	end
	local checked_at = available and tostring(updater.checked_at or updater.updated_at or "unknown") or "unknown"
	local ci_attr = ci_url and (' href="' .. site.escape(ci_url) .. '" target="_blank" rel="noopener"') or ""
	return table.concat({
		'<div class="deploy-panel" data-status-panel data-status-endpoint="/api/status" data-state="', site.escape(state), '">',
		'<div class="deploy-head"><span class="deploy-dot" aria-hidden="true"></span>',
		'<strong class="deploy-state" data-status-state>', site.escape(status_label(state)), "</strong>",
		'<span class="deploy-message" data-status-message>', site.escape(message), "</span></div>",
		'<div class="deploy-meta">',
		'<span>Version <code data-status-version>', site.escape(version_display(site)), "</code></span>",
		'<span>Commit <code data-status-commit>', site.escape(commit_text), "</code></span>",
		'<span>CI <a class="deploy-ci" data-status-ci', ci_attr, ">", site.escape(ci_label(ci)), "</a></span>",
		'<span>Module <span data-status-module>', site.escape(module_text), "</span></span>",
		'<span>Checked <span data-status-checked>', site.escape(checked_at), "</span></span>",
		"</div></div>",
	})
end

local function code_window(site, code, language, title)
	local lang = language:lower()
	return table.concat({
		'<div class="code-window">',
		'<div class="code-head"><span class="code-title">', site.escape(title), "</span>",
		'<button class="copy-button" type="button" data-copy aria-label="Copy code">Copy</button></div>',
		'<pre><code class="language-', site.escape(lang), '">', Highlight.Code(code, lang, site.escape), "</code></pre>",
		"</div>",
	})
end

local function asset_url(site, path)
	local name = path:match("([^/]+)$")
	local asset = name and site:GetAsset(name) or nil
	if asset and asset.etag then
		local tag = asset.etag:gsub('"', "")
		return path .. "?v=" .. tag
	end
	return path
end

local function brand_img(site)
	return '<img class="brand-mark" src="' .. asset_url(site, "/icon.png") .. '" alt="" width="32" height="32">'
end

local function head(site, title, description)
	return table.concat({
		"<!doctype html>",
		'<html lang="en" data-theme="light">',
		"<head>",
		'<meta charset="utf-8">',
		'<meta name="viewport" content="width=device-width, initial-scale=1">',
		"<title>", site.escape(title), "</title>",
		'<meta name="description" content="', site.escape(description), '">',
		'<meta name="theme-color" content="#3b6fb6">',
		'<link rel="icon" type="image/png" href="', asset_url(site, "/icon.png"), '">',
		'<link rel="preload" href="', asset_url(site, "/assets/visitor.ttf"), '" as="font" type="font/ttf" crossorigin>',
		'<link rel="stylesheet" href="', asset_url(site, "/assets/style.css"), '">',
		"<script>", THEME_SCRIPT, "</script>",
		'<script src="', asset_url(site, "/assets/app.js"), '" defer></script>',
		"</head>",
	})
end

local function theme_button()
	return table.concat({
		'<button class="icon-button theme-toggle" type="button" data-theme-toggle aria-label="Toggle color theme" title="Toggle color theme">',
		'<span class="theme-icon theme-icon-sun">', icon("sun"), "</span>",
		'<span class="theme-icon theme-icon-moon">', icon("moon"), "</span>",
		"</button>",
	})
end

local function search_trigger()
	return table.concat({
		'<button class="search-trigger" type="button" data-search-open aria-label="Search documentation">',
		icon("search"),
		'<span class="search-trigger-text">Search docs</span>',
		"<kbd>/</kbd>",
		"</button>",
	})
end

local function topbar(site, mode)
	local docs = mode == "docs"
	local error_page = mode == "error"
	local out = { '<header class="topbar">', '<div class="topbar-inner">' }
	if docs then
		out[#out + 1] = '<button class="icon-button menu-toggle" type="button" data-sidebar-toggle aria-controls="sidebar" aria-expanded="false" aria-label="Open navigation">' .. icon("menu") .. "</button>"
	end
	out[#out + 1] = '<a class="brand" href="/">' .. brand_img(site) .. '<span class="brand-name">Selenite</span></a>'
	out[#out + 1] = '<nav class="topnav" aria-label="Primary">'
	if docs or error_page then
		out[#out + 1] = '<a href="/">Overview</a><a href="/#modules">Modules</a><a href="/docs/Getting-Started">Getting Started</a>'
	else
		out[#out + 1] = '<a href="/#modules">Modules</a><a href="/docs/Getting-Started">Docs</a><a href="/docs/HTTP">API</a>'
	end
	out[#out + 1] = '<a href="/#chat">Chat</a>'
	out[#out + 1] = '<a href="' .. REPO_URL .. '" target="_blank" rel="noopener">GitHub</a>'
	out[#out + 1] = "</nav>"
	out[#out + 1] = '<div class="topbar-actions">'
	out[#out + 1] = search_trigger()
	out[#out + 1] = theme_button()
	out[#out + 1] = "</div></div></header>"
	return table.concat(out)
end

local function footer(site)
	local version = version_display(site)
	local runtime = tostring(site.runtime_name or _VERSION)
	return table.concat({
		'<footer class="site-footer">',
		'<div class="container footer-inner">',
		'<div class="footer-brand"><img class="footer-logo" src="', asset_url(site, "/logo.png"), '" alt="Selenite"></div>',
		'<div class="footer-links"><a href="/docs/Getting-Started">Getting Started</a><a href="/docs/HTTP">HTTP</a><a href="/docs/WebSocket">WebSocket</a><a href="/#chat">Live chat</a><a href="/docs/Home">Documentation</a><a href="' .. REPO_URL .. '" target="_blank" rel="noopener">GitHub</a></div>',
		'<p class="footer-note">Served by Selenite ', site.escape(version), " on ", site.escape(runtime), ".</p>",
		"</div></footer>",
	})
end

local function search_modal()
	return table.concat({
		'<div class="search-modal" data-search-modal hidden>',
		'<div class="search-backdrop" data-search-close></div>',
		'<div class="search-panel" role="dialog" aria-modal="true" aria-label="Search documentation">',
		'<div class="search-input-row">', icon("search"), '<input class="search-input" type="search" data-search-input placeholder="Search the documentation..." autocomplete="off" spellcheck="false" aria-label="Search documentation">',
		'<kbd class="search-esc">Esc</kbd></div>',
		'<div class="search-results" data-search-results></div>',
		'<div class="search-footer"><span>Enter to open</span><span>Esc to close</span><span>Search covers every guide page</span></div>',
		"</div></div>",
	})
end

local function stat_item(value, label)
	return table.concat({
		'<div class="stat-item"><div class="stat-value">', tostring(value), '</div><div class="stat-label">', label, "</div></div>",
	})
end

local function render_features(site)
	local out = { '<div class="feature-grid">' }
	for _, card in ipairs(FEATURE_CARDS) do
		out[#out + 1] = '<article class="feature-card">'
		out[#out + 1] = '<div class="feature-icon">' .. icon(card.icon) .. "</div>"
		out[#out + 1] = '<h3>' .. site.escape(card.title) .. "</h3>"
		out[#out + 1] = "<p>" .. site.escape(card.text) .. "</p>"
		out[#out + 1] = '<div class="feature-links">'
		for _, link in ipairs(card.links) do
			out[#out + 1] = '<a href="' .. site.escape(link.href) .. '">' .. site.escape(link.label) .. icon("arrow") .. "</a>"
		end
		out[#out + 1] = "</div></article>"
	end
	out[#out + 1] = "</div>"
	return table.concat(out)
end

local function render_chat(site, stats)
	local chat_stats = type(stats) == "table" and type(stats.chat) == "table" and stats.chat or {}
	local clients = tostring(chat_stats.clients or 0)
	return table.concat({
		'<section class="section chat-section" id="chat" data-chat-root data-chat-state="connecting">',
		'<div class="container">',
		'<div class="chat-layout">',
		'<div class="chat-intro">',
		'<div class="section-heading">',
		"<h2>Chat through Selenite in real time.</h2>",
		'<p class="section-lede">The same HTTP server and TLS listener upgrades <code>/ws/chat</code> connections with <code>server:ws</code>.<br>Messages are broadcast from Lua to every connected socket and stay in memory for the life of the process.</p>',
		"</div>",
		'<div class="chat-meta">',
		'<span class="chat-connection"><span class="chat-dot" aria-hidden="true"></span><span data-chat-connection>Connecting to /ws/chat...</span></span>',
		'<span class="chat-divider" aria-hidden="true"></span>',
		'<span><strong data-chat-clients>', clients, "</strong> online</span>",
		'<span class="chat-divider" aria-hidden="true"></span>',
		'<span><code>/ws/chat</code></span>',
		"</div>",
		'<div class="chat-shell">',
		'<div class="chat-toolbar">',
		'<label class="chat-field" for="chat-name"><span>Display name</span><input id="chat-name" data-chat-name type="text" maxlength="24" value="guest" autocomplete="off" spellcheck="false"></label>',
		'<p class="chat-toolbar-note">50 message history, cleared on restart. Reconnect is automatic.</p>',
		"</div>",
		'<div class="chat-room">',
		'<div class="chat-messages" data-chat-messages aria-live="polite"><p class="chat-empty" data-chat-empty>Connecting to the room...</p></div>',
		'<form class="chat-form" data-chat-form autocomplete="off">',
		'<input class="chat-input" data-chat-input type="text" maxlength="500" placeholder="Write a message..." aria-label="Message" disabled>',
		'<button class="button button-primary chat-send" type="submit" data-chat-send disabled>Send</button>',
		"</form>",
		'<div class="chat-hint"><span data-chat-hint>Connecting to /ws/chat...</span><span><span data-chat-count>0</span>/500</span></div>',
		"</div></div>",
		"</div>",
		'<div class="chat-code">',
		code_window(site, CHAT_CODE, "lua", "poc/chat.lua"),
		'<p class="chat-code-note">The full module adds presence events, names, rate limits, validation, and UTF-8 safe truncation.</p>',
		"</div>",
		"</div>",
		"</div></section>",
	})
end

function Views.Landing(site, stats, render_ms, updater)
	local summary = site:Summary()
	local version = version_display(site)
	local runtime = tostring(site.runtime_name or _VERSION)
	local render_label = type(render_ms) == "string" and render_ms or string.format("%.2f ms", render_ms or 0)
	local chat_stats = type(stats.chat) == "table" and stats.chat or {}
	local out = {
		head(site, "Selenite - Networking for Lua, with a C++ core", "Selenite is a Lua-agnostic communication library. Async HTTP, WebSocket, raw sockets, RPC, messaging, WebRTC, and crypto helpers with a C++ network core."),
		'<body class="landing-page">',
		'<a class="skip-link" href="#main">Skip to content</a>',
		topbar(site, "landing"),
		'<main id="main">',
		'<section class="hero"><div class="container hero-grid">',
		'<div class="hero-copy">',
		'<h1>Networking for Lua,<span class="headline-gradient">with a C++ core.</span></h1>',
		'<p class="lede">Selenite exposes application-level networking to Lua and keeps the network core in C++. HTTP, WebSocket, raw sockets, RPC, message queues, and WebRTC share one owner-thread runtime loop.</p>',
		'<div class="hero-actions"><a class="button button-primary" href="/docs/Getting-Started">Get started', icon("arrow"), '</a><a class="button button-secondary" href="/docs/HTTP">Explore the API</a></div>',
		'<div class="hero-badges"><span class="badge">Lua 5.1 to 5.5</span><span class="badge">LuaJIT 2.1</span><span class="badge">Windows and Linux</span><span class="badge">C++20 core</span></div>',
		"</div>",
		'<div class="hero-art">',
		'<div class="logo-card"><img src="', asset_url(site, "/logo.png"), '" alt="Selenite logo"></div>',
		code_window(site, HERO_CODE, "lua", "server.lua"),
		"</div></div></section>",
		'<section class="stats-band" aria-label="Project overview"><div class="container stats-grid">',
		stat_item(summary.modules, "documented modules"),
		stat_item(summary.pages, "guide pages"),
		stat_item(summary.lua_examples, "Lua examples"),
		stat_item(0, "web frameworks"),
		"</div></section>",
		'<section class="section" id="modules"><div class="container">',
		'<div class="section-heading"><h2>Everything a Lua host needs to talk to the network.</h2><p class="section-lede">Every module runs on the same owner-thread queue.<br>Call <code>selenite.runtime()</code> from the host loop and callbacks land on the Lua thread.</p></div>',
		render_features(site),
		"</div></section>",
		'<section class="section proof-section"><div class="container proof-grid">',
		'<div class="proof-copy">',
		'<h2>This page is served by Selenite itself.</h2>',
		"<p>The site runs in one LuaJIT process. Selenite's Asio HTTP server binds the port, routes serve HTML and assets, response compression is enabled, and <code>selenite.codecs.json</code> builds the search index. The wiki Markdown is rendered on startup by Lua code under <code>poc/</code>.</p>",
		'<div class="live-grid">',
		'<div class="live-card"><span>Requests handled</span><strong>', tostring(stats.requests), "</strong></div>",
		'<div class="live-card"><span>Process uptime</span><strong>', site.escape(format_uptime(stats.uptime_seconds)), "</strong></div>",
		'<div class="live-card"><span>Landing render</span><strong>', site.escape(render_label), "</strong></div>",
		'<div class="live-card"><span>Selenite version</span><strong>', site.escape(version), "</strong></div>",
		'<div class="live-card"><span>Lua runtime</span><strong>', site.escape(runtime), "</strong></div>",
		'<div class="live-card"><span>Indexed pages</span><strong>', tostring(summary.pages), "</strong></div>",
		'<div class="live-card"><span>Chat clients</span><strong>', tostring(chat_stats.clients or 0), "</strong></div>",
		'<div class="live-card"><span>Chat messages</span><strong>', tostring(chat_stats.messages or 0), "</strong></div>",
		"</div>",
		render_status_panel(site, updater),
		'<div class="proof-links"><a class="inline-link" href="#chat">Jump to the live WebSocket chat', icon("arrow"), '</a><a class="inline-link" href="/api/stats">Inspect the live JSON stats', icon("arrow"), '</a><a class="inline-link" href="/api/status">Read the deployment status', icon("arrow"), "</a></div>",
		"</div>",
		'<div class="proof-code">', code_window(site, PROOF_CODE, "lua", "poc/server.lua"), "</div>",
		"</div></section>",
		render_chat(site, stats),
		'<section class="section cta-section"><div class="container"><div class="cta-panel">',
		'<div><h2>One module, one runtime loop,<br class="cta-break">zero web frameworks.</h2><p>Build the Selenite module, load it from LuaJIT, and run the server under <code>poc/</code>.<br>The README lists the exact commands for Windows and Linux.</p></div>',
		'<div class="cta-actions"><a class="button button-primary" href="/docs/Getting-Started">Read Getting Started', icon("arrow"), '</a><a class="button button-secondary" href="/docs/Home">Browse the documentation</a></div>',
		"</div></div></section>",
		"</main>",
		footer(site),
		search_modal(),
		"</body></html>",
	}
	return table.concat(out)
end

local function render_sidebar(site, active_page)
	local out = { '<aside class="sidebar" id="sidebar" aria-label="Documentation navigation"><div class="sidebar-inner">' }
	for _, section in ipairs(site.sections) do
		out[#out + 1] = '<div class="sidebar-section"><div class="sidebar-heading">' .. site.escape(section.title) .. '</div><ul class="sidebar-list">'
		for _, item in ipairs(section.items) do
			local target = site:GetPage(item.slug)
			local active = target and active_page and target.slug:lower() == active_page.slug:lower()
			out[#out + 1] = '<li><a class="sidebar-link' .. (active and " is-active" or "") .. '" href="/docs/' .. site.escape(item.slug) .. '"' .. (active and ' aria-current="page"' or "") .. ">" .. site.escape(item.label) .. "</a></li>"
		end
		out[#out + 1] = "</ul></div>"
	end
	out[#out + 1] = "</div></aside>"
	return table.concat(out)
end

local function render_toc(site, page)
	local headings = {}
	for _, heading in ipairs(page.headings) do
		if heading.level == 2 or heading.level == 3 then
			headings[#headings + 1] = heading
		end
	end
	if #headings == 0 then
		return ""
	end
	local out = { '<aside class="toc" aria-label="On this page"><div class="toc-title">On this page</div><ul class="toc-list">' }
	for _, heading in ipairs(headings) do
		out[#out + 1] = '<li><a class="toc-link' .. (heading.level == 3 and " toc-nested" or "") .. '" href="#' .. site.escape(heading.id) .. '">' .. site.escape(heading.text) .. "</a></li>"
	end
	out[#out + 1] = "</ul></aside>"
	return table.concat(out)
end

local function render_pager(site, page)
	if not page.prev and not page.next then
		return ""
	end
	local out = { '<nav class="pager" aria-label="Documentation pages">' }
	if page.prev then
		out[#out + 1] = '<a class="pager-link pager-prev" href="/docs/' .. site.escape(page.prev.slug) .. '"><span class="pager-label">Previous</span><span class="pager-title">' .. site.escape(page.prev.label) .. "</span></a>"
	else
		out[#out + 1] = '<span class="pager-spacer"></span>'
	end
	if page.next then
		out[#out + 1] = '<a class="pager-link pager-next" href="/docs/' .. site.escape(page.next.slug) .. '"><span class="pager-label">Next</span><span class="pager-title">' .. site.escape(page.next.label) .. "</span></a>"
	else
		out[#out + 1] = '<span class="pager-spacer"></span>'
	end
	out[#out + 1] = "</nav>"
	return table.concat(out)
end

function Views.Page(site, page)
	local description = page.summary or ("Selenite documentation for " .. page.title .. ".")
	local out = {
		head(site, page.title .. " | Selenite documentation", description),
		'<body class="docs-page">',
		'<a class="skip-link" href="#main">Skip to content</a>',
		topbar(site, "docs"),
		'<div class="docs-shell">',
		render_sidebar(site, page),
		'<div class="sidebar-backdrop" data-sidebar-close></div>',
		'<main class="docs-main" id="main">',
		'<div class="docs-content">',
		'<nav class="breadcrumbs" aria-label="Breadcrumbs"><a href="/">Home</a><span aria-hidden="true">/</span><a href="/docs/Home">Docs</a><span aria-hidden="true">/</span><span aria-current="page">' .. site.escape(page.label) .. "</span></nav>",
		'<article class="markdown">', page.html, "</article>",
		render_pager(site, page),
		'<div class="docs-footer"><a href="/">Back to overview</a></div>',
		"</div>",
		render_toc(site, page),
		"</main></div>",
		footer(site),
		search_modal(),
		"</body></html>",
	}
	return table.concat(out)
end

function Views.NotFound(site, path)
	local out = {
		head(site, "Page not found | Selenite", "The requested page does not exist in the Selenite documentation."),
		'<body class="docs-page error-body">',
		topbar(site, "error"),
		'<main class="error-page" id="main"><div class="error-card">',
		'<p class="error-code">404</p>',
		"<h1>Page not found</h1>",
		"<p>The path <code>" .. site.escape(path or "/") .. "</code> does not match a page in this site.</p>",
		'<div class="hero-actions"><a class="button button-primary" href="/docs/Home">Documentation home</a><a class="button button-secondary" href="/">Back to overview</a></div>',
		"</div></main>",
		footer(site),
		search_modal(),
		"</body></html>",
	}
	return table.concat(out)
end

return Views
