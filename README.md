<div align="center">
  <picture>
    <img width="500" src="./logo.png" alt="Selenite">
  </picture>
</div>

<p align="center">
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&amp;logoColor=white">
  <img alt="Lua 5.1, 5.2, 5.3, 5.4, 5.5, LuaJIT, and Luau" src="https://img.shields.io/badge/Lua-5.1%20%7C%205.2%20%7C%205.3%20%7C%205.4%20%7C%205.5%20%7C%20LuaJIT%20%7C%20Luau-2C2D72?logo=lua&amp;logoColor=white">
  <img alt="License: Apache-2.0" src="https://img.shields.io/badge/license-Apache--2.0-blue">
</p>

---

Selenite is a Lua-agnostic communication library.\
It exposes application-level networking to Lua and keeps the network core in C++.\
The intended surface covers HTTP, WebSocket, raw TCP and UDP, RPC, message queues, WebRTC, binary buffers, and small crypto helpers.

> [!WARNING]
> Selenite is in early development.\
> No `selenite.*` module is feature-complete, and breaking changes are expected.

## Requirements

- Windows 10 or 11 on x86 or x64, or Linux on x86, x64, ARM, or AArch64.
- A C++20 compiler: MSVC 2022, GCC 12 or newer, or Clang 15 or newer.
- CMake 3.25 or newer.
- A host process that supplies Lua 5.1, 5.2, 5.3, 5.4, 5.5, LuaJIT 2.1, or Luau 0.750 or newer.
- libcurl is required for the HTTP and RPC clients. Build it with HTTP/2 support for the full client feature set.
- OpenSSL, libsodium, libdatachannel, zlib, Brotli, Zstandard, and nghttp2 are optional and enabled by default where applicable, the build disables the feature with a warning when the dependency is missing. Release builds link them statically when static archives are available.
- The HTTP/2 server needs TLS and nghttp2, and is enabled by default when both are available. Set `SELENITE_NGHTTP2_ROOT` for a static nghttp2 prefix.
- HTTP/3 needs a QUIC-capable TLS backend (OpenSSL 3.5.0 or newer), ngtcp2, and nghttp3, and is disabled by default with `SELENITE_ENABLE_HTTP3=OFF`. The server keeps HTTP/3 disabled with a warning when those requirements are unavailable.
- No Lua runtime is bundled, the host provides the Lua binary or exports the Lua C API.

The DynSOL submodule ships the Lua headers, and the module resolves host symbols at load time.\
Luau hosts must export the VM C API and `luau_compile` from the module that DynSOL loads when Lua source loading is used for embedded helpers or source tests.

## Build

Clone with submodules, or run `git submodule update --init --recursive` before configuring.

```powershell
cmake --preset windows-x64
cmake --build --preset release --parallel
```

- Run the configure preset before the matching build preset.
- Use `windows-x86` for 32-bit Windows and `linux-x64`, `linux-x86`, `linux-arm64`, or `linux-arm` on Linux, with matching build presets.
- Linux x86 builds need the 32-bit multilib toolchain and CI supplies native dependencies from a vcpkg static prefix.
- Cross-compile 32-bit ARM on another Linux host with `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/linux-arm.cmake`.
- Output is written under `build/<preset>/bin/<Config>/`.
- HTTP and WebSocket use vendored Asio and llhttp with optional OpenSSL, nghttp2, ngtcp2, and nghttp3 dependencies.
- HTTP/2 uses ALPN `h2` on TLS listeners, plaintext listeners remain HTTP/1.1, and h2c is not supported.
- HTTP/3 requires a QUIC-capable TLS backend, ngtcp2, and nghttp3, and is unavailable with OpenSSL 3.4.
- `SELENITE_STATIC_DEPS` defaults to `ON` and prefers position-independent static native dependencies from their root hints.
- `SELENITE_STATIC_STDLIB` defaults to `ON` on GNU Linux and links libstdc++ and libgcc statically.

## Lua usage

```lua
local selenite = require("selenite")

local server = selenite.http.serve("127.0.0.1", 8080, {
    on_request = function(req, res)
        res:status(200)
        res:send(req.method .. " " .. req.path)
    end,
})

server:get("/health", function(req, res)
    res:send("ok")
end)

while true do
    selenite.runtime()
    selenite.util.sleep(0.01)
end
```

- The server starts listening inside `selenite.http.serve`, there is no separate `start` call.
- Handler callbacks run only inside `selenite.runtime()`.
- See the [examples](./examples/) directory.
- Garry's Mod loads the module through its `gmod13_open` entry point on x86 and x64 Windows and Linux.

## Modules

`selenite.runtime` is the foundation of every other module.\
It owns a bounded event queue and dispatches callbacks on the Lua owner thread.

| Module | Purpose | Stage |
| --- | --- | --- |
| `selenite.runtime` | Owner-thread queue and dispatch | Implemented |
| `selenite.raw` | TCP client, TCP server, and UDP | Implemented |
| `selenite.util` | Time, await, URL, and address helpers | Implemented |
| `selenite.http` | Async libcurl client, Asio HTTP/1.1 and HTTP/2 server, routing, middleware, body helpers, compression, sessions, async handlers, and streaming | Implemented |
| `selenite.ws` | RFC 6455 WebSocket client and server on Asio | Implemented |
| `selenite.buffer` | Binary buffers with metatable access | Implemented |
| `selenite.codecs` | JSON, XML, CSV, HTML escaping, form encoding, hex, and base64 | Implemented |
| `selenite.rpc` | JSON-RPC 2.0 over HTTP | Implemented |
| `selenite.mq` | MQTT 3.1.1 client | Implemented |
| `selenite.nats` | NATS core, JetStream, KV, and object store subset | Implemented |
| `selenite.redis` | RESP2 and RESP3 client for Redis and Valkey | Implemented |
| `selenite.sodium` | libsodium wrappers | Implemented, default on |
| `selenite.rtc` | WebRTC data channels | Implemented, default on |

## DynSOL

DynSOL is the dynamic Lua ABI shim between the module and the host Lua, maintained as a [submodule](https://github.com/blueshank-gh/dyn_sol).\
It resolves the Lua C API from a module handle at load time instead of linking the module against one Lua version.\
The module uses the Lua C API directly through `dyn_sol.hpp`.

## TLS

- TLS is chosen at runtime from the URL scheme.
- `http` and `ws` stay plaintext, `https` and `wss` enable TLS for that request or connection.
- Servers select TLS with `tls`, inline `cert_pem`, and inline `key_pem` options to `selenite.http.serve` and `selenite.ws.listen`.
- OpenSSL is enabled by default, if it is not found, the build disables TLS with a warning and TLS schemes return `tls_unavailable`.
- Pass `-DSELENITE_ENABLE_TLS=OFF` to build without it.

## HTTP/2 and HTTP/3

### HTTP/2

- `SELENITE_ENABLE_HTTP2` defaults to `ON` and requires TLS plus nghttp2.
- `SELENITE_NGHTTP2_ROOT` points at an nghttp2 prefix and `SELENITE_REQUIRE_HTTP2=ON` makes missing TLS or nghttp2 a configure error.
- The `http2` server option defaults to true when compiled in, and set it to false to keep a TLS listener on HTTP/1.1 only.
- HTTP/2 options, limits, flow control, and GOAWAY behavior are documented in HTTP in the wiki.

### HTTP/3

- `SELENITE_ENABLE_HTTP3` defaults to `OFF` and requires a QUIC-capable TLS backend, ngtcp2, and nghttp3.
- OpenSSL 3.4 does not provide the required QUIC interfaces, so HTTP/3 auto-disables with a warning unless `SELENITE_REQUIRE_HTTP3=ON`.
- `SELENITE_NGTCP2_ROOT` and `SELENITE_NGHTTP3_ROOT` point at their prefixes.
- When HTTP/3 is unavailable, `http3 = true` returns `nil, "http3_unavailable"` and no `Alt-Svc` header is emitted.

## Sessions

- `selenite.http.sessions` is an optional middleware helper that needs `selenite.sodium`.
- When libsodium is disabled, `selenite.http.sessions` returns `nil, "sodium_unavailable"`.
- The default in-memory store is bounded and intended for development or single-process hosts.
- Use a custom store and a stable secret for multi-process or persistent deployments.
- See HTTP in the wiki for options, stores, expiry, and rotation.

## Compression

- zlib is enabled by default with the `SELENITE_ENABLE_ZLIB` build flag and is auto-disabled with a warning when missing.
- `SELENITE_ZLIB_ROOT` points at a zlib prefix and `SELENITE_REQUIRE_ZLIB=ON` makes a missing zlib a configure error.
- Pass `-DSELENITE_ENABLE_ZLIB=OFF` to build without request decoding and `gzip` or `deflate` response compression.
- Brotli is enabled by default with the `SELENITE_ENABLE_BROTLI` build flag and is auto-disabled with a warning when missing.
- `SELENITE_BROTLI_ROOT` points at a Brotli prefix and `SELENITE_REQUIRE_BROTLI=ON` makes a missing Brotli a configure error.
- Pass `-DSELENITE_ENABLE_BROTLI=OFF` to build without `br` response compression.
- Zstandard is enabled by default with the `SELENITE_ENABLE_ZSTD` build flag and is auto-disabled with a warning when missing.
- `SELENITE_ZSTD_ROOT` points at a Zstandard prefix and `SELENITE_REQUIRE_ZSTD=ON` makes a missing zstd a configure error.
- Pass `-DSELENITE_ENABLE_ZSTD=OFF` to build without `zstd` response compression.
- Response compression requires the per-server `compression = true` option which defaults to `false`.
- Negotiation honors `Accept-Encoding` q-values and prefers `br`, then `zstd`, then `gzip`, then `deflate` on ties, falling back to another available format or identity when a format is unavailable or excluded.
- With zlib built out, request `gzip` and `deflate` decoding is unavailable and non-identity request encodings return `415`. Request `br` and `zstd` decoding is not supported.
- With all response compression libraries built out, `compression = true` leaves responses uncompressed.
- See HTTP in the wiki for negotiation, limits, and status codes.