# https-hello

`bench/https-hello` measures HTTPS hello-world throughput for Bun, Deno, Node, Hono, Express, native runtime servers, Go, Rust, and Selenite.\
Results are in the wiki `Performance` page.

## Setup

Run from `bench/https-hello` on Windows x64.

```powershell
New-Item -ItemType Directory -Force -Path certs | Out-Null
openssl req -x509 -newkey rsa:2048 -nodes -keyout certs/key.pem -out certs/cert.pem -days 365 -subj "/CN=localhost" -addext "subjectAltName=DNS:localhost,IP:127.0.0.1"
bun install --frozen-lockfile
$env:PORT = "3443"
$env:TLS_CERT = (Resolve-Path "certs/cert.pem").Path
$env:TLS_KEY = (Resolve-Path "certs/key.pem").Path
```

From the repository root, build `selenite_vjit`:

```powershell
cmake --preset windows-x64
cmake --build --preset release --target selenite_vjit --parallel
```

Build LuaJIT separately, then set:

```powershell
$env:LUAJIT = (Resolve-Path "path\to\luajit.exe").Path
$env:SELENITE_DLL = (Resolve-Path "..\..\build\windows-x64\bin\Release\selenite_vjit_win64.dll").Path
```

## Servers

Start one server, then run the load test against its port.

| Benchmark | Command |
|---|---|
| Bun + Hono | `bun servers/hono-bun.mjs` |
| Deno + Hono | `deno run -A --no-lock --quiet servers/hono-deno.mjs` |
| Node + Hono | `node servers/hono-node.mjs` |
| Bun + Express | `bun servers/express-tls.mjs` |
| Deno + Express | `deno run -A --no-lock --quiet servers/express-tls-deno.mjs` |
| Node + Express | `node servers/express-tls.mjs` |
| Bun native | `bun servers/native-bun.mjs` |
| Deno native | `deno run -A --no-lock --quiet servers/native-deno.mjs` |
| Node native | `node servers/native-node.mjs` |
| Go net/http | `go run ./servers/go-nethttp` |
| Go fasthttp | `go run ./servers/go-fasthttp` |
| Rust hyper | `cargo run --release --locked --manifest-path servers/rust-hyper/Cargo.toml` |
| Rust hyper shards | `cargo run --release --locked --manifest-path servers/rust-hyper-shards/Cargo.toml` |
| Selenite 1 worker | `$env:IO_WORKERS="1"; & $env:LUAJIT servers\selenite\server.lua` |
| Selenite 4 workers | `$env:IO_WORKERS="4"; & $env:LUAJIT servers\selenite\server.lua` |

Set `TOKIO_WORKERS` to override the Tokio worker count.\
`rust-hyper-shards` defaults to half the logical CPUs, clamped to 1-8.

## Load test

```powershell
node check-server.mjs $env:PORT
bombardier -q -k -c 50 -d 3s -H "Accept-Encoding: identity" "https://127.0.0.1:$($env:PORT)/"
bombardier -k -c 50 -d 5s -l -p r -o json -H "Accept-Encoding: identity" "https://127.0.0.1:$($env:PORT)/"
```

Warm up with the second command, then repeat the third five times and take the median `result.rps.mean`.
