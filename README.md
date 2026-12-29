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
Exposes application-level networking to Lua and keeps the network core in C++.\
Providing runtime dispatch, raw TCP, UDP, and Unix sockets, HTTP, WebSocket, RPC, MQTT, NATS, Redis, Postgres and MySQL/MariaDB SQL clients, WebRTC data channels, binary buffers, compression, archive containers, codecs, hashing, and small crypto helpers.

> [!WARNING]
> Selenite is in early development.\
> No `selenite.*` module is feature-complete, and breaking changes are expected.

## Build

Clone with submodules, then configure and build a preset:

```powershell
cmake --preset windows-x64
cmake --build --preset release --parallel
```

Use `linux-x64` in place of `windows-x64` on Linux.\
Requirements, optional dependencies, cross-compilation, and all presets are in the [Getting Started](https://github.com/blueshank-gh/selenite/wiki/Getting-Started) guide.

## Usage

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

Callbacks run only inside `selenite.runtime()`.

## Documentation

- [Wiki](https://github.com/blueshank-gh/selenite/wiki): module overview, requirements, build options, and API guides.
- [Examples](./examples/): runnable scripts.
- [Contributing](./CONTRIBUTING.md): development workflow and expectations.
