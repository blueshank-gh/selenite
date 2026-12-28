# Third-party notices

`selenite` uses the following third-party libraries.\
The header-only and source libraries under `third_party/` are git submodules, except llhttp which is vendored.\
The upstream license text is included with each library.

## DynSOL (submodule)

- Path: `third_party/dyn_sol`
- Branch: `develop`
- Commit: `c500dfd15dfcd844e70d9f47d0e4a44fec601f90`
- License: Apache-2.0
- Copyright: 2026 Blueshank
- Upstream: https://github.com/blueshank-gh/dyn_sol
- License file: `third_party/dyn_sol/LICENSE`
- Third-party notices: `third_party/dyn_sol/THIRD_PARTY_NOTICES.md`

## asio (standalone)

- Version: 1.39.0
- Tag: `asio-1-39-0`
- Commit: `d71c2ba8c14cc01f172439baea8caaf46492e4db`
- License: Boost Software License 1.0
- Upstream: https://github.com/chriskohlhoff/asio
- License file: `third_party/asio/LICENSE_1_0.txt`
- Copying notice: `third_party/asio/COPYING`
- Version record: `third_party/asio/VERSION`

## llhttp

- Version: 9.5.0
- Tag: `release/v9.5.0`
- Commit: `ef74aca5c673d6f682214a63ec9f5d23aff977f4`
- License: MIT
- Upstream: https://github.com/nodejs/llhttp
- License file: `third_party/llhttp/LICENSE`
- Version record: `third_party/llhttp/VERSION`

## nlohmann/json

- Version: 3.12.0
- Tag: `v3.12.0`
- Commit: `65ee68451d8eb2b5f3a30b410476ab83deb3289b`
- License: MIT
- Upstream: https://github.com/nlohmann/json
- License file: `third_party/nlohmann_json/LICENSE.MIT`
- Version record: `third_party/nlohmann_json/VERSION`

## toml++

- Version: 3.4.0
- Commit: `30172438cee64926dc41fdd9c11fb3ba5b2ba9de`
- License: MIT
- Copyright: Mark Gillard
- Upstream: https://github.com/marzer/tomlplusplus
- License file: `third_party/tomlplusplus/LICENSE`

## fkYAML

- Version: 0.5.0
- Commit: `5cc0747068b94708aa0986cacd200aa74be4f9e8`
- License: MIT
- Copyright: 2023-2026 Kensuke Fukutani
- Upstream: https://github.com/fktn-k/fkYAML
- License file: `third_party/fkyaml/LICENSE.txt`

## libcurl (not vendored)

libcurl is a compiled dependency of the HTTP, streaming, and RPC clients and is always required.\
It is not vendored, provide it through the build environment or system packages.\
The client uses the libcurl multi interface with one shared worker per runtime.

- License: curl (MIT-style)
- Upstream: https://github.com/curl/curl
- License file: not vendored, see the upstream `COPYING` file

## nghttp2 (not vendored)

nghttp2 is an optional compiled dependency for the HTTP/2 server and is also used by libcurl when libcurl is built with HTTP/2 support.\
Server support is gated by the CMake option `SELENITE_ENABLE_HTTP2` and requires TLS.\
It is not vendored, provide it through the build environment or system packages.

- License: MIT
- Upstream: https://github.com/nghttp2/nghttp2
- License file: not vendored, see the upstream `COPYING` file

## ngtcp2 (not vendored)

ngtcp2 is an optional compiled dependency for the experimental HTTP/3 server and requires a QUIC-capable TLS backend.\
It is not vendored, provide it through the build environment or system packages.\
HTTP/3 support is gated by the CMake option `SELENITE_ENABLE_HTTP3`.

- License: MIT
- Upstream: https://github.com/ngtcp2/ngtcp2
- License file: not vendored, see the upstream `COPYING` file

## nghttp3 (not vendored)

nghttp3 is an optional compiled dependency for the experimental HTTP/3 server and QPACK support.\
It is not vendored, provide it through the build environment or system packages.\
HTTP/3 support is gated by the CMake option `SELENITE_ENABLE_HTTP3`.

- License: MIT
- Upstream: https://github.com/ngtcp2/nghttp3
- License file: not vendored, see the upstream `COPYING` file

## zlib (not vendored)

zlib is an optional compiled dependency for HTTP gzip and deflate compression support.\
It is not vendored, provide it through the build environment or system packages.\
Dependency discovery is gated by the CMake option `SELENITE_ENABLE_ZLIB`, `SELENITE_ZLIB_ROOT` points at a prefix, and `SELENITE_REQUIRE_ZLIB=ON` fails configuration when zlib is missing.\
The module compile define is `SELENITE_ENABLE_ZLIB`, and static builds link the static archive when `SELENITE_STATIC_DEPS=ON` and a static prefix is used.

- License: zlib
- Upstream: https://github.com/madler/zlib
- License file: not vendored, see the upstream `LICENSE` file

## OpenSSL (not vendored)

OpenSSL is a compiled dependency and is required only when TLS is enabled.\
It is not vendored, provide it through the build environment or system packages.\
TLS support is gated by the CMake option `SELENITE_ENABLE_TLS`.

## libdatachannel (not vendored)

libdatachannel is a compiled dependency and is required only when `selenite.rtc` is enabled.\
It is not vendored, provide it through the build environment or system packages.\
RTC support is gated by the CMake option `SELENITE_ENABLE_RTC`.\
The module uses the C API for data channels only and expects a build with `NO_MEDIA` and `NO_WEBSOCKET`.

- License: MPL-2.0
- Upstream: https://github.com/paullouisageneau/libdatachannel
- License file: not vendored, see the upstream `LICENSE` file
