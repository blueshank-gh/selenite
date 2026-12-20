# PoC

`poc` serves the Selenite documentation as a self-contained website built on Selenite and LuaJIT.

The server loads the wiki Markdown from `../wiki`, renders every page to HTML on startup, builds a search index with `selenite.codecs.json`, and serves the result through `selenite.http.serve`.\
It uses no web framework, template engine, or static site generator.

## Run

Install LuaJIT 2.1 and ensure `luajit` is on `PATH`.\
The repository does not bundle a Lua runtime.

Clone the wiki checkout into `wiki/` at the repository root because the main repository ignores it:

```bash
git clone https://github.com/blueshank-gh/selenite.wiki.git wiki
```

Build the Selenite module on Windows, then start the server:

```powershell
cmake --preset windows-x64
cmake --build --preset release --parallel
luajit poc\server.lua
```

Build the Selenite module on Linux, then start the server:

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64-release --parallel
luajit poc/server.lua
```

Use `linux-x64`, `linux-x86`, `linux-arm64`, or `linux-arm` with the matching `*-release` build preset on Linux.

- The server auto-detects the LuaJIT module under `build/windows-x64`, `build/windows-x86`, `build/linux-x64`, `build/linux-x86`, `build/linux-arm64`, and `build/linux-arm`.
- Pass `SELENITE_MODULE_PATH` to load a module from another location.
- The default address is `127.0.0.1:8080`, and the default docs directory is `../wiki` relative to `poc/`.
- Pass `--docs <path>` to serve another directory containing `_Sidebar.md` and the Markdown pages.
- Open `http://127.0.0.1:8080/` for the landing page and `http://127.0.0.1:8080/docs/HTTP` for a documentation page.
- The live WebSocket chat demo appears on the landing page under `#chat`, and `/chat` redirects there.

## Options

| Field | Type | Default | Meaning |
| --- | --- | --- | --- |
| `--host` | string | `127.0.0.1` | Bind address |
| `--port` | integer | `8080` | Bind port, `0` picks an ephemeral port |
| `--docs` | path | `../wiki` | Directory containing `_Sidebar.md` and the Markdown pages |
| `--tls-cert` | path | `POC_TLS_CERT` | PEM certificate chain, enables HTTPS with `--tls-key` |
| `--tls-key` | path | `POC_TLS_KEY` | PEM private key, enables HTTPS with `--tls-cert` |
| `--status-file` | path | `.poc-status.json` | Updater status JSON file |
| `--help` | flag | none | Print usage and exit |
| `SELENITE_MODULE_PATH` | path | auto-detected | Shared library for `luaopen_selenite` |
| `SELENITE_DOCS_DIR` | path | `../wiki` | Docs directory when `--docs` is omitted |
| `POC_HOST` | string | `127.0.0.1` | Default host when `--host` is omitted |
| `POC_PORT` | integer | `8080` | Default port when `--port` is omitted |
| `POC_TLS_CERT` | path | unset | Certificate path when `--tls-cert` is omitted |
| `POC_TLS_KEY` | path | unset | Private key path when `--tls-key` is omitted |
| `POC_STATUS_FILE` | path | `<repo>/.poc-status.json` | Updater status file when `--status-file` is omitted |
| `POC_MODULE_SOURCE` | string | unset | Module origin label shown in stats, such as `ci` or `local` |
| `POC_MODULE_SHA` | string | unset | Commit SHA the loaded module was built from |
| `POC_QUIET` | `1` | unset | Disable request logging |

## Versioning

The site reports the Selenite module version from `selenite.version`.\
At startup `poc/version.lua` reads the Git tag, commit, branch, and dirty state for the repository.\
A tagged commit displays the module version as-is.\
An untagged commit appends `+<short-sha>`, and tracked local changes append `.dirty`.\
`/api/stats` and `/api/status` include the base version, display version, Git fields, and module source.\
The footer, the landing page statistics, and the deployment status panel use the display version.

## TLS

Pass `--tls-cert` and `--tls-key`, or set `POC_TLS_CERT` and `POC_TLS_KEY`, to serve HTTPS from Selenite.\
The PoC reads both files at startup and passes `tls = true`, `cert_pem`, and `key_pem` to `selenite.http.serve`.\
The certificate and key stay outside the repository, so the repository holds no credentials.\
For Cloudflare, create an Origin CA certificate for the hostname, store it on the server, point a proxied DNS record at the origin, and set the zone SSL/TLS mode to Full (strict).

## Auto-update

`poc/updater.py` watches the configured Git branch, the separate wiki repository checkout, and the GitHub Actions run for each commit.\
Wiki changes are detected through `git ls-remote` against the wiki remote, fetched into the wiki checkout, and applied with a server restart.\
The updater writes its state, CI status, and module details to the status file, which `/api/status` and the landing page status panel read.\
Changes limited to Lua, assets, and docs fast-forward the checkout and restart the service even when CI skips the build jobs.\
Changes to C++ or build inputs wait for a successful CI run for the matching commit before the server rebuilds the `selenite_vjit` module.\
A failed or skipped CI run leaves the current module and server untouched, and the status panel reports `CI failed`.\
After CI succeeds, the updater downloads the `linux-x64-release` CI artifact when a GitHub token is available, and otherwise builds `selenite_vjit` locally on the server.\
The updater targets Linux x64 servers.\
Other architectures run the PoC from a local build.\
Pass a token path with `--token-file` or `GITHUB_TOKEN_FILE`, or store it at `/etc/selenite-poc/github-token`.\
The token stays outside the repository, is read from the file at startup, and is used only for artifact downloads and higher GitHub API rate limits.\
Keep the token file readable only by the updater user, and never commit it.\
The updater accepts `--repo`, `--branch`, `--service`, `--status-file`, `--state-file`, `--module-dir`, `--module-env`, `--wiki-dir`, `--health-url`, `--interval`, and `--self-service`.\
Example command:

```bash
python3 poc/updater.py \
    --repo /opt/selenite \
    --branch develop \
    --service selenite-poc \
    --status-file /var/lib/selenite-poc/status.json \
    --module-env /etc/selenite-poc/module.env \
    --wiki-dir /opt/selenite/wiki \
    --health-url https://127.0.0.1/health
```

## Routes

| Route | Response |
| --- | --- |
| `/` | Landing page with live process stats and a dedicated WebSocket chat section |
| `/chat` | Redirect to `/#chat` |
| `/ws/chat` | WebSocket upgrade endpoint for the chat room |
| `/docs` | Redirect to `/docs/Home` |
| `/docs/:page` | Rendered wiki page, case-insensitive page lookup |
| `/assets/*` | Stylesheet, script, and font |
| `/logo.png` | Repository wordmark |
| `/icon.png` | Wiki site icon and favicon |
| `/api/search.json` | Search index built from the Markdown pages |
| `/api/stats` | JSON process, runtime, version, chat, and docs counters |
| `/api/status` | JSON version, server, CI, chat, and updater state |
| `/health` | Health check JSON |

- `GET` and `HEAD` are registered for every route, and other methods return `405`.
- All responses send no-cache headers, CSS and script URLs carry content hashes, and documentation pages and assets include `ETag` with `If-None-Match` `304` support.
- HTML, JSON, CSS, and JavaScript responses use Selenite response compression with `compression = true` when the body meets `compression_min_bytes`.
- Security headers and request counting run as server middleware.

## Live chat

The landing page includes a dedicated WebSocket chat section at `/#chat` backed by `server:ws("/ws/chat")` on the same HTTP server and TLS listener.\
`poc/chat.lua` tracks connected sockets, keeps the last 50 messages in memory, and broadcasts JSON frames to every client.\
The chat section shows a condensed `server:ws` handler next to the running room.\
Messages cap at 500 bytes, display names at 24 bytes, connected clients at 100, and each socket is limited to 5 messages per 2 seconds.\
Frames use `welcome`, `join`, `name`, `message`, `presence`, and `error` types.\
The browser reconnects with backoff after a server restart, and history clears when the process restarts.

## Files

| File | Role |
| --- | --- |
| `server.lua` | Module bootstrap, CLI parsing, routes, middleware, caching, and runtime loop |
| `chat.lua` | WebSocket upgrade handler, in-memory history, rate limits, and broadcast |
| `site.lua` | Wiki loading, sidebar parsing, link resolution, search index, and asset loading |
| `markdown.lua` | Markdown block and inline renderer |
| `highlight.lua` | Lua, JSON, and shell syntax highlighter for fenced code blocks |
| `views.lua` | Landing page with embedded chat, documentation layout, TOC, pager, error page, and status panel HTML |
| `version.lua` | Git tag, commit, branch, dirty state, and display version resolution |
| `updater.py` | Auto-pull, CI artifact fetch, local build fallback, and status writer |
| `assets/style.css` | Responsive light and dark theme stylesheet |
| `assets/app.js` | Theme toggle, sidebar, code copy, TOC tracking, search modal, chat client, and status polling |
| `assets/visitor.ttf` | Visitor TT1 BRK display font for titles and headings |
| `../wiki/icon.png` | Site icon and favicon served at `/icon.png` |

## Markdown support

- Headings, paragraphs, hard breaks with trailing `\`, horizontal rules, blockquotes, nested ordered and unordered lists, and tables.
- Fenced code blocks with language labels, copy buttons, and syntax highlighting for `lua`, `json`, `bash`, `powershell`, and `text`.
- Inline code, links with wiki page resolution, emphasis, and raw HTML blocks.
- Wiki links such as `[HTTP](HTTP)` and `[Runtime](Runtime)` resolve to `/docs/HTTP` and `/docs/Runtime`.
- Pages render once at startup, so restart the server after editing files in `../wiki`.