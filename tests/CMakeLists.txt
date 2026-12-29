add_executable(selenite_dyn_sol_test
    dyn_sol_resolve_test.cpp
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
)

target_compile_definitions(selenite_dyn_sol_test PRIVATE DYN_SOL_ENABLE)
target_include_directories(selenite_dyn_sol_test PRIVATE
    ${PROJECT_SOURCE_DIR}/third_party
)
target_compile_features(selenite_dyn_sol_test PRIVATE cxx_std_20)

set_target_properties(selenite_dyn_sol_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)

if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_dyn_sol_test PRIVATE ${CMAKE_DL_LIBS})
endif()

if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_dyn_sol_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(SELENITE_TEST_LUA "" CACHE FILEPATH "Path to a Lua shared library used by the dyn_sol resolution test")
set(SELENITE_TEST_LUAU "" CACHE FILEPATH "Path to a Luau shared library used by Luau test targets")

if(WIN32)
    set(_selenite_bundled_luajit "${PROJECT_SOURCE_DIR}/test-runtimes/luajit/lua51.dll")
    set(_selenite_bundled_luau "${PROJECT_SOURCE_DIR}/test-runtimes/luau/Luau.dll")
    set(_selenite_lua51_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.1.5/lua51.dll")
    set(_selenite_lua52_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.2.4/lua52.dll")
    set(_selenite_lua53_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.3.6/lua53.dll")
    set(_selenite_lua54_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.4.7/lua54.dll")
    set(_selenite_lua55_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.5.1/lua55.dll")
else()
    set(_selenite_bundled_luajit "${PROJECT_SOURCE_DIR}/test-runtimes/luajit/libluajit.so")
    set(_selenite_bundled_luau "${PROJECT_SOURCE_DIR}/test-runtimes/luau/libluau.so")
    set(_selenite_lua51_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.1.5/liblua51.so")
    set(_selenite_lua52_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.2.4/liblua52.so")
    set(_selenite_lua53_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.3.6/liblua53.so")
    set(_selenite_lua54_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.4.7/liblua54.so")
    set(_selenite_lua55_default "${PROJECT_SOURCE_DIR}/test-runtimes/lua-5.5.1/liblua55.so")
endif()

set(SELENITE_TEST_LUA51 "${_selenite_lua51_default}" CACHE FILEPATH "Lua 5.1 runtime library for per-version e2e tests")
set(SELENITE_TEST_LUA52 "${_selenite_lua52_default}" CACHE FILEPATH "Lua 5.2 runtime library for per-version e2e tests")
set(SELENITE_TEST_LUA53 "${_selenite_lua53_default}" CACHE FILEPATH "Lua 5.3 runtime library for per-version e2e tests")
set(SELENITE_TEST_LUA54 "${_selenite_lua54_default}" CACHE FILEPATH "Lua 5.4 runtime library for per-version e2e tests")
set(SELENITE_TEST_LUA55 "${_selenite_lua55_default}" CACHE FILEPATH "Lua 5.5 runtime library for per-version e2e tests")

if(NOT SELENITE_TEST_LUA AND EXISTS "${_selenite_bundled_luajit}")
    set(SELENITE_TEST_LUA "${_selenite_bundled_luajit}")
    message(STATUS "using bundled LuaJIT runtime: ${SELENITE_TEST_LUA}")
endif()

if(NOT SELENITE_TEST_LUAU AND EXISTS "${_selenite_bundled_luau}")
    set(SELENITE_TEST_LUAU "${_selenite_bundled_luau}")
    message(STATUS "using bundled Luau runtime: ${SELENITE_TEST_LUAU}")
endif()

if(NOT SELENITE_TEST_LUA)
    find_library(SELENITE_TEST_LUA_DISCOVERED
        NAMES lua5.5 lua55 lua5.4 lua54 lua5.3 lua53 lua5.2 lua52 lua5.1 lua51 luajit-5.1 lua
    )
    if(SELENITE_TEST_LUA_DISCOVERED)
        set(SELENITE_TEST_LUA "${SELENITE_TEST_LUA_DISCOVERED}")
    endif()
endif()

if(SELENITE_TEST_LUA)
    message(STATUS "dyn_sol test Lua library: ${SELENITE_TEST_LUA}")
    add_test(NAME dyn_sol_symbol_resolution
        COMMAND selenite_dyn_sol_test --lua "${SELENITE_TEST_LUA}"
    )
else()
    message(STATUS "dyn_sol test: no Lua shared library discovered; the resolution test will skip")
    add_test(NAME dyn_sol_symbol_resolution COMMAND selenite_dyn_sol_test)
endif()

add_executable(selenite_dyn_sol_test_luau
    dyn_sol_resolve_test.cpp
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
)
target_compile_definitions(selenite_dyn_sol_test_luau PRIVATE
    DYN_SOL_ENABLE
    DYN_SOL_USE_LUAU
)
target_include_directories(selenite_dyn_sol_test_luau PRIVATE
    ${PROJECT_SOURCE_DIR}/third_party
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/luau
)
target_compile_features(selenite_dyn_sol_test_luau PRIVATE cxx_std_20)
set_target_properties(selenite_dyn_sol_test_luau PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_dyn_sol_test_luau PRIVATE ${CMAKE_DL_LIBS})
endif()
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_dyn_sol_test_luau PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(SELENITE_TEST_LUAU)
    add_test(NAME dyn_sol_symbol_resolution_luau
        COMMAND selenite_dyn_sol_test_luau --lua "${SELENITE_TEST_LUAU}"
    )
else()
    add_test(NAME dyn_sol_symbol_resolution_luau COMMAND selenite_dyn_sol_test_luau)
endif()

foreach(target selenite_v51 selenite_v52 selenite_v53 selenite_v54 selenite_v55 selenite_vjit selenite_vluau)
    add_test(NAME artifact_${target}
        COMMAND ${CMAKE_COMMAND}
            -DARTIFACT=$<TARGET_FILE:${target}>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_artifact.cmake
    )
endforeach()

add_executable(selenite_sql_crypto_test
    sql_crypto_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_sql_crypto.cpp
)
target_compile_features(selenite_sql_crypto_test PRIVATE cxx_std_20)
set_target_properties(selenite_sql_crypto_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_sql_crypto_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
add_test(NAME sql_crypto_test COMMAND selenite_sql_crypto_test)
set_tests_properties(sql_crypto_test PROPERTIES TIMEOUT 30)

add_executable(selenite_sql_postgres_protocol_test
    sql_postgres_protocol_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_sql_postgres_protocol.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_sql_crypto.cpp
)
target_include_directories(selenite_sql_postgres_protocol_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(selenite_sql_postgres_protocol_test PRIVATE cxx_std_20)
set_target_properties(selenite_sql_postgres_protocol_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_sql_postgres_protocol_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
add_test(NAME sql_postgres_protocol_test COMMAND selenite_sql_postgres_protocol_test)
set_tests_properties(sql_postgres_protocol_test PROPERTIES TIMEOUT 30)

add_executable(selenite_sql_mysql_protocol_test
    sql_mysql_protocol_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_sql_mysql_protocol.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_sql_crypto.cpp
)
target_include_directories(selenite_sql_mysql_protocol_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_compile_features(selenite_sql_mysql_protocol_test PRIVATE cxx_std_20)
set_target_properties(selenite_sql_mysql_protocol_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_sql_mysql_protocol_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
add_test(NAME sql_mysql_protocol_test COMMAND selenite_sql_mysql_protocol_test)
set_tests_properties(sql_mysql_protocol_test PROPERTIES TIMEOUT 30)

if(SELENITE_ENABLE_TLS)
    add_executable(selenite_alpn_test
        alpn_test.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_socket_stream.cpp
    )

    target_compile_definitions(selenite_alpn_test PRIVATE
        SELENITE_ENABLE_TLS=1
        SELENITE_ENABLE_HTTP2=$<BOOL:${SELENITE_ENABLE_HTTP2}>
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
    )
    if(WIN32)
        target_compile_definitions(selenite_alpn_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    endif()
    target_include_directories(selenite_alpn_test PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party/asio/include
    )
    target_compile_features(selenite_alpn_test PRIVATE cxx_std_20)
    set_target_properties(selenite_alpn_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
    if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET selenite_alpn_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    target_link_libraries(selenite_alpn_test PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    if(WIN32)
        target_link_libraries(selenite_alpn_test PRIVATE ws2_32 mswsock bcrypt)
    endif()

    add_test(NAME alpn_negotiation
        COMMAND selenite_alpn_test
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    set_tests_properties(alpn_negotiation PROPERTIES TIMEOUT 30)

    add_executable(selenite_socket_tls_upgrade_test
        socket_tls_upgrade_test.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_socket_stream.cpp
    )
    target_compile_definitions(selenite_socket_tls_upgrade_test PRIVATE
        SELENITE_ENABLE_TLS=1
        SELENITE_ENABLE_HTTP2=0
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
    )
    if(WIN32)
        target_compile_definitions(selenite_socket_tls_upgrade_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    endif()
    target_include_directories(selenite_socket_tls_upgrade_test PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party/asio/include
    )
    target_compile_features(selenite_socket_tls_upgrade_test PRIVATE cxx_std_20)
    set_target_properties(selenite_socket_tls_upgrade_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
    if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET selenite_socket_tls_upgrade_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    target_link_libraries(selenite_socket_tls_upgrade_test PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    if(WIN32)
        target_link_libraries(selenite_socket_tls_upgrade_test PRIVATE ws2_32 mswsock bcrypt)
    endif()

    add_test(NAME socket_tls_upgrade
        COMMAND selenite_socket_tls_upgrade_test
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    set_tests_properties(socket_tls_upgrade PROPERTIES TIMEOUT 30)
endif()

if(SELENITE_ENABLE_TLS AND SELENITE_ENABLE_HTTP2)
    add_executable(selenite_h2_client_test
        h2_client_test.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_server.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_connection.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_common.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_compression.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_stream.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http1_stream.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http2.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_socket_stream.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
        ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/api.c
        ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/http.c
        ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/llhttp.c
    )

    target_compile_definitions(selenite_h2_client_test PRIVATE
        SELENITE_ENABLE_TLS=1
        SELENITE_ENABLE_HTTP2=1
        SELENITE_ENABLE_ZLIB=$<BOOL:${SELENITE_ENABLE_ZLIB}>
        SELENITE_ENABLE_BROTLI=$<BOOL:${SELENITE_ENABLE_BROTLI}>
        SELENITE_ENABLE_ZSTD=$<BOOL:${SELENITE_ENABLE_ZSTD}>
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
    )
    if(WIN32)
        target_compile_definitions(selenite_h2_client_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
        if(SELENITE_STATIC_DEPS)
            target_compile_definitions(selenite_h2_client_test PRIVATE NGHTTP2_STATICLIB)
        endif()
    endif()
    target_include_directories(selenite_h2_client_test PRIVATE
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party/asio/include
        ${PROJECT_SOURCE_DIR}/third_party/llhttp/include
        ${SELENITE_NGHTTP2_INCLUDE_DIR}
    )
    target_compile_features(selenite_h2_client_test PRIVATE cxx_std_20)
    set_target_properties(selenite_h2_client_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
    if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET selenite_h2_client_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    target_link_libraries(selenite_h2_client_test PRIVATE
        ${SELENITE_NGHTTP2_LIBRARY}
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    if(SELENITE_ENABLE_ZLIB)
        target_include_directories(selenite_h2_client_test PRIVATE ${SELENITE_ZLIB_INCLUDE_DIR})
        target_link_libraries(selenite_h2_client_test PRIVATE ${SELENITE_ZLIB_LIBRARY})
    endif()
    if(SELENITE_ENABLE_BROTLI)
        target_include_directories(selenite_h2_client_test PRIVATE ${SELENITE_BROTLI_INCLUDE_DIR})
        target_link_libraries(selenite_h2_client_test PRIVATE ${SELENITE_BROTLI_ENCODER_LIBRARY} ${SELENITE_BROTLI_COMMON_LIBRARY})
    endif()
    if(SELENITE_ENABLE_ZSTD)
        target_include_directories(selenite_h2_client_test PRIVATE ${SELENITE_ZSTD_INCLUDE_DIR})
        target_link_libraries(selenite_h2_client_test PRIVATE ${SELENITE_ZSTD_LIBRARY})
    endif()
    if(WIN32)
        target_link_libraries(selenite_h2_client_test PRIVATE ws2_32 mswsock bcrypt)
    endif()
    if(UNIX AND NOT APPLE)
        target_link_libraries(selenite_h2_client_test PRIVATE ${CMAKE_DL_LIBS})
    endif()

    add_test(NAME h2_client_behaviors
        COMMAND selenite_h2_client_test
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem"
            "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    set_tests_properties(h2_client_behaviors PROPERTIES TIMEOUT 60)
endif()

add_executable(selenite_http_stream_lifecycle_test
    http_stream_lifecycle_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_server.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_connection.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_common.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_compression.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_stream.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http1_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http2.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_socket_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/api.c
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/http.c
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/llhttp.c
)

target_compile_definitions(selenite_http_stream_lifecycle_test PRIVATE
    SELENITE_ENABLE_TLS=0
    SELENITE_ENABLE_HTTP2=0
    SELENITE_ENABLE_ZLIB=$<BOOL:${SELENITE_ENABLE_ZLIB}>
    SELENITE_ENABLE_BROTLI=$<BOOL:${SELENITE_ENABLE_BROTLI}>
    SELENITE_ENABLE_ZSTD=$<BOOL:${SELENITE_ENABLE_ZSTD}>
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
)
if(WIN32)
    target_compile_definitions(selenite_http_stream_lifecycle_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
endif()
target_include_directories(selenite_http_stream_lifecycle_test PRIVATE
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party/asio/include
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/include
)
target_compile_features(selenite_http_stream_lifecycle_test PRIVATE cxx_std_20)
set_target_properties(selenite_http_stream_lifecycle_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_http_stream_lifecycle_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
target_link_libraries(selenite_http_stream_lifecycle_test PRIVATE Threads::Threads)
if(SELENITE_ENABLE_ZLIB)
    target_include_directories(selenite_http_stream_lifecycle_test PRIVATE ${SELENITE_ZLIB_INCLUDE_DIR})
    target_link_libraries(selenite_http_stream_lifecycle_test PRIVATE ${SELENITE_ZLIB_LIBRARY})
endif()
if(SELENITE_ENABLE_BROTLI)
    target_include_directories(selenite_http_stream_lifecycle_test PRIVATE ${SELENITE_BROTLI_INCLUDE_DIR})
    target_link_libraries(selenite_http_stream_lifecycle_test PRIVATE ${SELENITE_BROTLI_ENCODER_LIBRARY} ${SELENITE_BROTLI_COMMON_LIBRARY})
endif()
if(SELENITE_ENABLE_ZSTD)
    target_include_directories(selenite_http_stream_lifecycle_test PRIVATE ${SELENITE_ZSTD_INCLUDE_DIR})
    target_link_libraries(selenite_http_stream_lifecycle_test PRIVATE ${SELENITE_ZSTD_LIBRARY})
endif()
if(WIN32)
    target_link_libraries(selenite_http_stream_lifecycle_test PRIVATE ws2_32 mswsock)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_http_stream_lifecycle_test PRIVATE ${CMAKE_DL_LIBS})
endif()

add_test(NAME http_stream_lifecycle
    COMMAND selenite_http_stream_lifecycle_test
)
set_tests_properties(http_stream_lifecycle PROPERTIES TIMEOUT 30)

if(SELENITE_ENABLE_ZLIB OR SELENITE_ENABLE_BROTLI OR SELENITE_ENABLE_ZSTD)
add_executable(selenite_http_stream_compression_test
    http_stream_compression_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_server.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_connection.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_common.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_compression.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http_stream.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_http1_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http2.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_socket_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/api.c
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/http.c
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/llhttp.c
)
target_compile_definitions(selenite_http_stream_compression_test PRIVATE
    SELENITE_ENABLE_TLS=0
    SELENITE_ENABLE_HTTP2=0
    SELENITE_ENABLE_ZLIB=$<BOOL:${SELENITE_ENABLE_ZLIB}>
    SELENITE_ENABLE_BROTLI=$<BOOL:${SELENITE_ENABLE_BROTLI}>
    SELENITE_ENABLE_ZSTD=$<BOOL:${SELENITE_ENABLE_ZSTD}>
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
)
if(WIN32)
    target_compile_definitions(selenite_http_stream_compression_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
endif()
target_include_directories(selenite_http_stream_compression_test PRIVATE
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party/asio/include
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/include
)
target_compile_features(selenite_http_stream_compression_test PRIVATE cxx_std_20)
set_target_properties(selenite_http_stream_compression_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_http_stream_compression_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
target_link_libraries(selenite_http_stream_compression_test PRIVATE Threads::Threads)
if(SELENITE_ENABLE_ZLIB)
    target_include_directories(selenite_http_stream_compression_test PRIVATE ${SELENITE_ZLIB_INCLUDE_DIR})
    target_link_libraries(selenite_http_stream_compression_test PRIVATE ${SELENITE_ZLIB_LIBRARY})
endif()
if(SELENITE_ENABLE_BROTLI)
    target_include_directories(selenite_http_stream_compression_test PRIVATE ${SELENITE_BROTLI_INCLUDE_DIR})
    target_link_libraries(selenite_http_stream_compression_test PRIVATE ${SELENITE_BROTLI_ENCODER_LIBRARY} ${SELENITE_BROTLI_DECODER_LIBRARY} ${SELENITE_BROTLI_COMMON_LIBRARY})
endif()
if(SELENITE_ENABLE_ZSTD)
    target_include_directories(selenite_http_stream_compression_test PRIVATE ${SELENITE_ZSTD_INCLUDE_DIR})
    target_link_libraries(selenite_http_stream_compression_test PRIVATE ${SELENITE_ZSTD_LIBRARY})
endif()
if(WIN32)
    target_link_libraries(selenite_http_stream_compression_test PRIVATE ws2_32 mswsock)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_http_stream_compression_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME http_stream_compression
    COMMAND selenite_http_stream_compression_test
)
set_tests_properties(http_stream_compression PROPERTIES TIMEOUT 60)
endif()

add_executable(selenite_runtime_event_test
    runtime_event_layer_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_core.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_lua.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_async.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_event.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_raw.cpp
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
)

target_compile_definitions(selenite_runtime_event_test PRIVATE
    DYN_SOL_ENABLE
    DYN_SOL_USE_HEADERS
    DYN_SOL_USE_DEFINES
    DYN_SOL_USE_LUAJIT
    SELENITE_ENABLE_TLS=0
    SELENITE_ENABLE_HTTP2=0
    SELENITE_ENABLE_ZLIB=0
    SELENITE_ENABLE_SODIUM=0
    SELENITE_ENABLE_RTC=0
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
)
if(WIN32)
    target_compile_definitions(selenite_runtime_event_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
endif()
target_include_directories(selenite_runtime_event_test PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/jit
    ${PROJECT_SOURCE_DIR}/third_party/asio/include
)
target_compile_features(selenite_runtime_event_test PRIVATE cxx_std_20)
set_target_properties(selenite_runtime_event_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_runtime_event_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(WIN32)
    target_link_libraries(selenite_runtime_event_test PRIVATE ws2_32 mswsock)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_runtime_event_test PRIVATE ${CMAKE_DL_LIBS})
endif()
target_link_libraries(selenite_runtime_event_test PRIVATE Threads::Threads)

if(SELENITE_TEST_LUA)
    add_test(NAME runtime_event_layer
        COMMAND selenite_runtime_event_test --lua "${SELENITE_TEST_LUA}"
    )
else()
    add_test(NAME runtime_event_layer COMMAND selenite_runtime_event_test)
endif()
set_tests_properties(runtime_event_layer PROPERTIES TIMEOUT 30)

add_executable(selenite_runtime_io_pool_test
    runtime_io_pool_test.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_core.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_lua.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_async.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_event.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_raw.cpp
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
)

target_compile_definitions(selenite_runtime_io_pool_test PRIVATE
    DYN_SOL_ENABLE
    DYN_SOL_USE_HEADERS
    DYN_SOL_USE_DEFINES
    DYN_SOL_USE_LUAJIT
    SELENITE_ENABLE_TLS=0
    SELENITE_ENABLE_HTTP2=0
    SELENITE_ENABLE_ZLIB=0
    SELENITE_ENABLE_SODIUM=0
    SELENITE_ENABLE_RTC=0
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
)
if(WIN32)
    target_compile_definitions(selenite_runtime_io_pool_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
endif()
target_include_directories(selenite_runtime_io_pool_test PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/jit
    ${PROJECT_SOURCE_DIR}/third_party/asio/include
)
target_compile_features(selenite_runtime_io_pool_test PRIVATE cxx_std_20)
set_target_properties(selenite_runtime_io_pool_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)
if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_runtime_io_pool_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(WIN32)
    target_link_libraries(selenite_runtime_io_pool_test PRIVATE ws2_32 mswsock)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_runtime_io_pool_test PRIVATE ${CMAKE_DL_LIBS})
endif()
target_link_libraries(selenite_runtime_io_pool_test PRIVATE Threads::Threads)

add_test(NAME runtime_io_pool COMMAND selenite_runtime_io_pool_test)
set_tests_properties(runtime_io_pool PROPERTIES TIMEOUT 30)

function(selenite_add_runtime_test_variant target source_file lua_define lua_includedir test_name)
    add_executable(${target}
        ${source_file}
        ${PROJECT_SOURCE_DIR}/src/selenite_runtime.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_runtime_core.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_runtime_lua.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_runtime_async.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_event.cpp
        ${PROJECT_SOURCE_DIR}/src/selenite_raw.cpp
        ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
    )
    target_compile_definitions(${target} PRIVATE
        DYN_SOL_ENABLE
        DYN_SOL_USE_HEADERS
        DYN_SOL_USE_DEFINES
        ${lua_define}
        SELENITE_ENABLE_TLS=0
        SELENITE_ENABLE_HTTP2=0
        SELENITE_ENABLE_ZLIB=0
        SELENITE_ENABLE_SODIUM=0
        SELENITE_ENABLE_RTC=0
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
    )
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    endif()
    target_include_directories(${target} PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/src
        ${PROJECT_SOURCE_DIR}/third_party
        ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/${lua_includedir}
        ${PROJECT_SOURCE_DIR}/third_party/asio/include
    )
    target_compile_features(${target} PRIVATE cxx_std_20)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
    if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    if(WIN32)
        target_link_libraries(${target} PRIVATE ws2_32 mswsock)
    endif()
    if(UNIX AND NOT APPLE)
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    endif()
    target_link_libraries(${target} PRIVATE Threads::Threads)
    if(SELENITE_TEST_LUAU)
        add_test(NAME ${test_name}
            COMMAND ${target} --lua "${SELENITE_TEST_LUAU}"
        )
    else()
        add_test(NAME ${test_name} COMMAND ${target})
    endif()
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 30)
endfunction()

selenite_add_runtime_test_variant(selenite_runtime_event_test_luau runtime_event_layer_test.cpp DYN_SOL_USE_LUAU luau runtime_event_layer_luau)
selenite_add_runtime_test_variant(selenite_runtime_io_pool_test_luau runtime_io_pool_test.cpp DYN_SOL_USE_LUAU luau runtime_io_pool_luau)

function(selenite_add_e2e_host target lua_define lua_includedir host_version)
    add_executable(${target}
        e2e_host_test.cpp
        ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
    )

    target_compile_definitions(${target} PRIVATE
        DYN_SOL_ENABLE
        DYN_SOL_USE_HEADERS
        DYN_SOL_USE_DEFINES
        ${lua_define}
        SELENITE_HOST_VERSION=${host_version}
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
    )
    target_include_directories(${target} PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/third_party
        ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/${lua_includedir}
        ${PROJECT_SOURCE_DIR}/third_party/asio/include
    )
    target_compile_features(${target} PRIVATE cxx_std_20)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN)
    endif()
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    )
    if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    if(WIN32)
        target_link_libraries(${target} PRIVATE ws2_32)
    endif()
    if(UNIX AND NOT APPLE)
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
    endif()
    target_link_libraries(${target} PRIVATE Threads::Threads)
endfunction()

selenite_add_e2e_host(selenite_e2e_host DYN_SOL_USE_LUAJIT jit 51)
selenite_add_e2e_host(selenite_e2e_host_luau DYN_SOL_USE_LUAU luau 750)
selenite_add_e2e_host(selenite_e2e_host_v51 DYN_SOL_USE_LUA51 5.1 51)
selenite_add_e2e_host(selenite_e2e_host_v52 DYN_SOL_USE_LUA52 5.2 52)
selenite_add_e2e_host(selenite_e2e_host_v53 DYN_SOL_USE_LUA53 5.3 53)
selenite_add_e2e_host(selenite_e2e_host_v54 DYN_SOL_USE_LUA54 5.4 54)
selenite_add_e2e_host(selenite_e2e_host_v55 DYN_SOL_USE_LUA55 5.5 55)

function(selenite_add_build_group group)
    add_custom_target(selenite_group_${group})
    foreach(target IN LISTS ARGN)
        if(TARGET ${target})
            add_dependencies(selenite_group_${group} ${target})
        endif()
    endforeach()
endfunction()

selenite_add_build_group(v51 selenite_v51 selenite_e2e_host_v51)
selenite_add_build_group(v52 selenite_v52 selenite_e2e_host_v52)
selenite_add_build_group(v53 selenite_v53 selenite_e2e_host_v53)
selenite_add_build_group(v54 selenite_v54 selenite_e2e_host_v54)
selenite_add_build_group(v55 selenite_v55 selenite_e2e_host_v55)
selenite_add_build_group(vjit selenite_vjit selenite_e2e_host)
selenite_add_build_group(vluau
    selenite_vluau
    selenite_e2e_host_luau
    selenite_dyn_sol_test_luau
    selenite_runtime_event_test_luau
    selenite_runtime_io_pool_test_luau
)
selenite_add_build_group(common
    selenite_dyn_sol_test
    selenite_runtime_event_test
    selenite_runtime_io_pool_test
    selenite_http_stream_lifecycle_test
    selenite_http_stream_compression_test
    selenite_h2_client_test
    selenite_alpn_test
    selenite_sql_crypto_test
    selenite_sql_postgres_protocol_test
    selenite_sql_mysql_protocol_test
    selenite_socket_tls_upgrade_test
)

if(SELENITE_TEST_LUA)
    add_test(NAME e2e_raw_echo
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_echo.lua"
    )
    add_test(NAME e2e_raw_unix
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_unix.lua"
    )
    set_tests_properties(e2e_raw_unix PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_http
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http.lua"
    )
    add_test(NAME e2e_websocket
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws.lua"
    )
    add_test(NAME e2e_http_websocket
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_ws.lua"
    )
    add_test(NAME e2e_ws_handshake
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_handshake.lua"
    )
    add_test(NAME e2e_shutdown
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown.lua"
    )
    add_test(NAME e2e_shutdown_gmod
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --gmod-close
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown.lua"
    )
    set_tests_properties(e2e_shutdown e2e_shutdown_gmod PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_late_events
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_late_events.lua"
    )
    set_tests_properties(e2e_late_events PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_stress
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_stress.lua"
    )
    set_tests_properties(e2e_stress PROPERTIES TIMEOUT 90)
    add_test(NAME e2e_runtime_io
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_runtime_io.lua"
    )
    set_tests_properties(e2e_runtime_io PROPERTIES TIMEOUT 60)
    add_test(NAME e2e_endpoint_cache
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_endpoint_cache.lua"
    )
    set_tests_properties(e2e_endpoint_cache PROPERTIES TIMEOUT 60)
    add_test(NAME e2e_raw_sharded
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_sharded.lua"
    )
    set_tests_properties(e2e_raw_sharded PROPERTIES TIMEOUT 120)
    add_test(NAME e2e_raw_stress
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_stress.lua"
    )
    set_tests_properties(e2e_raw_stress PROPERTIES TIMEOUT 120)
    add_test(NAME e2e_http_sharded
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_sharded.lua"
    )
    add_test(NAME e2e_ws_sharded
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_sharded.lua"
    )
    add_test(NAME e2e_rpc_sharded
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc_sharded.lua"
    )
    add_test(NAME e2e_sharded_stress
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_stress.lua"
    )
    set_tests_properties(e2e_http_sharded e2e_ws_sharded e2e_rpc_sharded PROPERTIES TIMEOUT 120)
    set_tests_properties(e2e_sharded_stress PROPERTIES
        TIMEOUT 180
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    foreach(_workers 1 2 4)
        add_test(NAME e2e_sharded_shutdown_w${_workers}
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_shutdown.lua"
        )
        set_tests_properties(e2e_sharded_shutdown_w${_workers} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "SELENITE_IO_THREADS=${_workers};SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endforeach()
    foreach(_workers 1 2 4)
        add_test(NAME e2e_sharded_shutdown_gmod_w${_workers}
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --gmod-close
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_shutdown.lua"
        )
        set_tests_properties(e2e_sharded_shutdown_gmod_w${_workers} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "SELENITE_IO_THREADS=${_workers};SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endforeach()
    foreach(_workers 1 2 4)
        add_test(NAME e2e_raw_shutdown_w${_workers}
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_shutdown.lua"
        )
        set_tests_properties(e2e_raw_shutdown_w${_workers} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "SELENITE_IO_THREADS=${_workers}"
        )
    endforeach()
    add_test(NAME e2e_raw_shutdown_gmod_w4
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --gmod-close
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_shutdown.lua"
    )
    set_tests_properties(e2e_raw_shutdown_gmod_w4 PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "SELENITE_IO_THREADS=4"
    )
    add_test(NAME e2e_shutdown_pending
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown_pending.lua"
    )
    add_test(NAME e2e_shutdown_pending_gmod
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --gmod-close
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown_pending.lua"
    )
    set_tests_properties(e2e_shutdown_pending e2e_shutdown_pending_gmod PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_release
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_release.lua"
    )
    add_test(NAME e2e_errors
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_errors.lua"
    )
    add_test(NAME e2e_await
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_await.lua"
    )
    add_test(NAME e2e_stream
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --stream-server
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_stream.lua"
    )
    add_test(NAME e2e_rpc
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc.lua"
    )
    add_test(NAME e2e_rpc_async
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc_async.lua"
    )
    set_tests_properties(e2e_rpc_async PROPERTIES TIMEOUT 60)
    add_test(NAME e2e_mq
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_mq.lua"
    )
    add_test(NAME e2e_mq_reconnect
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_mq_reconnect.lua"
    )
    add_test(NAME e2e_nats
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats.lua"
    )
    add_test(NAME e2e_nats_js
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats_js.lua"
    )
    add_test(NAME e2e_nats_reconnect
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats_reconnect.lua"
    )
    add_test(NAME e2e_nats_auth
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats_auth.lua"
    )
    add_test(NAME e2e_redis
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_redis.lua"
    )
    set_tests_properties(e2e_redis PROPERTIES TIMEOUT 120)
    if(SELENITE_ENABLE_POSTGRES)
        add_test(NAME e2e_postgres
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_postgres.lua"
        )
        set_tests_properties(e2e_postgres PROPERTIES TIMEOUT 120)
    endif()
    if(SELENITE_ENABLE_MYSQL)
        add_test(NAME e2e_mysql
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_mysql.lua"
        )
        set_tests_properties(e2e_mysql PROPERTIES TIMEOUT 120)
    endif()
    add_test(NAME e2e_buffer
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_buffer.lua"
    )
    add_test(NAME e2e_codecs
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_codecs.lua"
    )
    add_test(NAME e2e_hash
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_hash.lua"
    )
    add_test(NAME e2e_compression
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_compression.lua"
    )
    add_test(NAME e2e_archive
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_archive.lua"
    )
    add_test(NAME e2e_util
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_util.lua"
    )
    add_test(NAME e2e_security
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_security.lua"
    )
    add_test(NAME e2e_robustness
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_robustness.lua"
    )
    set_tests_properties(e2e_robustness PROPERTIES
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    add_test(NAME e2e_ws_ordering
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_ordering.lua"
    )
    add_test(NAME e2e_http_protocol
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_protocol.lua"
    )
    add_test(NAME e2e_http_limits
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_limits.lua"
    )
    add_test(NAME e2e_http_async
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_async.lua"
    )
    add_test(NAME e2e_http_middleware
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_middleware.lua"
    )
    add_test(NAME e2e_http_router
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_router.lua"
    )
    add_test(NAME e2e_removal
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_removal.lua"
    )
    add_test(NAME e2e_http_body
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_body.lua"
    )
    add_test(NAME e2e_http_compression
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_compression.lua"
    )
    set_tests_properties(e2e_http_compression PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    add_test(NAME e2e_http_sessions
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_sessions.lua"
    )
    set_tests_properties(e2e_http_sessions PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    add_test(NAME e2e_ws_protocol
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_protocol.lua"
    )
    add_test(NAME e2e_ws_tls
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_tls.lua"
    )
    add_test(NAME e2e_ws_compression
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_compression.lua"
    )
    add_test(NAME e2e_ws_reconnect
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_reconnect.lua"
    )
    add_test(NAME e2e_rpc_tls
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc_tls.lua"
    )
    if(SELENITE_ENABLE_TLS AND SELENITE_ENABLE_HTTP2)
        add_test(NAME e2e_http2
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2.lua"
        )
        add_test(NAME e2e_http2_sharded
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_sharded.lua"
        )
        add_test(NAME e2e_http2_ws
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_ws.lua"
        )
        set_tests_properties(e2e_http2 PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
        set_tests_properties(e2e_http2_sharded PROPERTIES
            TIMEOUT 120
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
        set_tests_properties(e2e_http2_ws PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endif()
    if(SELENITE_ENABLE_TLS AND NOT SELENITE_ENABLE_HTTP2)
        add_test(NAME e2e_http2_off
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_off.lua"
        )
        set_tests_properties(e2e_http2_off PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endif()
    if(NOT SELENITE_ENABLE_HTTP3)
        add_test(NAME e2e_http3_unavailable
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http3_unavailable.lua"
        )
        set_tests_properties(e2e_http3_unavailable PROPERTIES TIMEOUT 30)
    endif()
    add_test(NAME e2e_promise
        COMMAND selenite_e2e_host
            --lua "${SELENITE_TEST_LUA}"
            --module $<TARGET_FILE:selenite_vjit>
            --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_promise.lua"
    )
    set_tests_properties(e2e_promise PROPERTIES TIMEOUT 60)
    set_tests_properties(e2e_ws_tls e2e_rpc_tls PROPERTIES
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    set_tests_properties(e2e_http_async e2e_http_middleware e2e_http_router e2e_removal e2e_http_limits PROPERTIES TIMEOUT 60)
    if(SELENITE_ENABLE_SODIUM)
        add_test(NAME e2e_sodium
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sodium.lua"
        )
    endif()
    if(SELENITE_ENABLE_RTC)
        add_test(NAME e2e_rtc
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rtc.lua"
        )
        add_test(NAME e2e_rtc_cycles
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --cycles 3
                --gmod-close
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rtc_cycles.lua"
        )
        set_tests_properties(e2e_rtc_cycles PROPERTIES
            TIMEOUT 120
            ENVIRONMENT "SELENITE_RTC_CYCLES=3"
        )
    endif()
    if(NOT SELENITE_ENABLE_TLS)
        add_test(NAME e2e_raw_tls_unavailable
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_tls_unavailable.lua"
        )
    else()
        add_test(NAME e2e_raw_tls_echo
            COMMAND selenite_e2e_host
                --lua "${SELENITE_TEST_LUA}"
                --module $<TARGET_FILE:selenite_vjit>
                --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_tls_echo.lua"
        )
        set_tests_properties(e2e_raw_tls_echo PROPERTIES
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem;SELENITE_TEST_TLS_PORT=47923"
        )
    endif()
else()
    add_test(NAME e2e_raw_echo COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_echo.lua")
    add_test(NAME e2e_raw_unix COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_unix.lua")
    set_tests_properties(e2e_raw_unix PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_http COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http.lua")
    add_test(NAME e2e_websocket COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws.lua")
    add_test(NAME e2e_http_websocket COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_ws.lua")
    add_test(NAME e2e_ws_handshake COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_handshake.lua")
    add_test(NAME e2e_shutdown COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown.lua")
    add_test(NAME e2e_shutdown_gmod COMMAND selenite_e2e_host --gmod-close --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown.lua")
    set_tests_properties(e2e_shutdown e2e_shutdown_gmod PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_late_events COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_late_events.lua")
    set_tests_properties(e2e_late_events PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_stress COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_stress.lua")
    set_tests_properties(e2e_stress PROPERTIES TIMEOUT 90)
    add_test(NAME e2e_runtime_io COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_runtime_io.lua")
    set_tests_properties(e2e_runtime_io PROPERTIES TIMEOUT 60)
    add_test(NAME e2e_endpoint_cache COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_endpoint_cache.lua")
    set_tests_properties(e2e_endpoint_cache PROPERTIES TIMEOUT 60)
    add_test(NAME e2e_raw_sharded COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_sharded.lua")
    set_tests_properties(e2e_raw_sharded PROPERTIES TIMEOUT 120)
    add_test(NAME e2e_raw_stress COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_stress.lua")
    set_tests_properties(e2e_raw_stress PROPERTIES TIMEOUT 120)
    add_test(NAME e2e_http_sharded COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_sharded.lua")
    add_test(NAME e2e_ws_sharded COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_sharded.lua")
    add_test(NAME e2e_rpc_sharded COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc_sharded.lua")
    set_tests_properties(e2e_http_sharded e2e_ws_sharded e2e_rpc_sharded PROPERTIES TIMEOUT 120)
    add_test(NAME e2e_sharded_stress COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_stress.lua")
    set_tests_properties(e2e_sharded_stress PROPERTIES
        TIMEOUT 180
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    foreach(_workers 1 2 4)
        add_test(NAME e2e_sharded_shutdown_w${_workers} COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_shutdown.lua")
        set_tests_properties(e2e_sharded_shutdown_w${_workers} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "SELENITE_IO_THREADS=${_workers};SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endforeach()
    foreach(_workers 1 2 4)
        add_test(NAME e2e_sharded_shutdown_gmod_w${_workers} COMMAND selenite_e2e_host --gmod-close --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_shutdown.lua")
        set_tests_properties(e2e_sharded_shutdown_gmod_w${_workers} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "SELENITE_IO_THREADS=${_workers};SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endforeach()
    foreach(_workers 1 2 4)
        add_test(NAME e2e_raw_shutdown_w${_workers} COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_shutdown.lua")
        set_tests_properties(e2e_raw_shutdown_w${_workers} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "SELENITE_IO_THREADS=${_workers}"
        )
    endforeach()
    add_test(NAME e2e_raw_shutdown_gmod_w4
        COMMAND selenite_e2e_host --gmod-close --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_shutdown.lua")
    set_tests_properties(e2e_raw_shutdown_gmod_w4 PROPERTIES
        TIMEOUT 30
        ENVIRONMENT "SELENITE_IO_THREADS=4"
    )
    add_test(NAME e2e_shutdown_pending COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown_pending.lua")
    add_test(NAME e2e_shutdown_pending_gmod COMMAND selenite_e2e_host --gmod-close --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_shutdown_pending.lua")
    set_tests_properties(e2e_shutdown_pending e2e_shutdown_pending_gmod PROPERTIES TIMEOUT 30)
    add_test(NAME e2e_release COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_release.lua")
    add_test(NAME e2e_errors COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_errors.lua")
    add_test(NAME e2e_await COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_await.lua")
    add_test(NAME e2e_stream COMMAND selenite_e2e_host --stream-server --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_stream.lua")
    add_test(NAME e2e_rpc COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc.lua")
    add_test(NAME e2e_rpc_async COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc_async.lua")
    set_tests_properties(e2e_rpc_async PROPERTIES TIMEOUT 60)
    add_test(NAME e2e_mq COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_mq.lua")
    add_test(NAME e2e_mq_reconnect COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_mq_reconnect.lua")
    add_test(NAME e2e_nats COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats.lua")
    add_test(NAME e2e_nats_js COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats_js.lua")
    add_test(NAME e2e_nats_reconnect COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats_reconnect.lua")
    add_test(NAME e2e_nats_auth COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_nats_auth.lua")
    add_test(NAME e2e_redis COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_redis.lua")
    set_tests_properties(e2e_redis PROPERTIES TIMEOUT 120)
    if(SELENITE_ENABLE_POSTGRES)
        add_test(NAME e2e_postgres COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_postgres.lua")
        set_tests_properties(e2e_postgres PROPERTIES TIMEOUT 120)
    endif()
    if(SELENITE_ENABLE_MYSQL)
        add_test(NAME e2e_mysql COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_mysql.lua")
        set_tests_properties(e2e_mysql PROPERTIES TIMEOUT 120)
    endif()
    add_test(NAME e2e_buffer COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_buffer.lua")
    add_test(NAME e2e_codecs COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_codecs.lua")
    add_test(NAME e2e_hash COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_hash.lua")
    add_test(NAME e2e_compression COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_compression.lua")
    add_test(NAME e2e_archive COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_archive.lua")
    add_test(NAME e2e_util COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_util.lua")
    add_test(NAME e2e_security COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_security.lua")
    add_test(NAME e2e_robustness COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_robustness.lua")
    set_tests_properties(e2e_robustness PROPERTIES
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    add_test(NAME e2e_ws_ordering COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_ordering.lua")
    add_test(NAME e2e_http_protocol COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_protocol.lua")
    add_test(NAME e2e_http_limits COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_limits.lua")
    add_test(NAME e2e_http_async COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_async.lua")
    add_test(NAME e2e_http_middleware COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_middleware.lua")
    add_test(NAME e2e_http_router COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_router.lua")
    add_test(NAME e2e_removal COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_removal.lua")
    add_test(NAME e2e_http_body COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_body.lua")
    add_test(NAME e2e_http_compression COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_compression.lua")
    set_tests_properties(e2e_http_compression PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    add_test(NAME e2e_http_sessions COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http_sessions.lua")
    set_tests_properties(e2e_http_sessions PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    add_test(NAME e2e_ws_protocol COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_protocol.lua")
    add_test(NAME e2e_ws_tls COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_tls.lua")
    add_test(NAME e2e_ws_compression COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_compression.lua")
    add_test(NAME e2e_ws_reconnect COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_ws_reconnect.lua")
    add_test(NAME e2e_rpc_tls COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rpc_tls.lua")
    if(SELENITE_ENABLE_TLS AND SELENITE_ENABLE_HTTP2)
        add_test(NAME e2e_http2 COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2.lua")
        add_test(NAME e2e_http2_sharded COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_sharded.lua")
        add_test(NAME e2e_http2_ws COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_ws.lua")
        set_tests_properties(e2e_http2 PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
        set_tests_properties(e2e_http2_sharded PROPERTIES
            TIMEOUT 120
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
        set_tests_properties(e2e_http2_ws PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endif()
    if(SELENITE_ENABLE_TLS AND NOT SELENITE_ENABLE_HTTP2)
        add_test(NAME e2e_http2_off COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_off.lua")
        set_tests_properties(e2e_http2_off PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
        )
    endif()
    if(NOT SELENITE_ENABLE_HTTP3)
        add_test(NAME e2e_http3_unavailable COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http3_unavailable.lua")
    endif()
    add_test(NAME e2e_promise COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_promise.lua")
    set_tests_properties(e2e_ws_tls e2e_rpc_tls PROPERTIES
        ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
    )
    set_tests_properties(e2e_http_async e2e_http_middleware e2e_http_router e2e_removal e2e_http_limits PROPERTIES TIMEOUT 60)
    if(SELENITE_ENABLE_SODIUM)
        add_test(NAME e2e_sodium COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sodium.lua")
    endif()
    if(SELENITE_ENABLE_RTC)
        add_test(NAME e2e_rtc COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rtc.lua")
        add_test(NAME e2e_rtc_cycles
            COMMAND selenite_e2e_host --cycles 3 --gmod-close --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_rtc_cycles.lua")
        set_tests_properties(e2e_rtc_cycles PROPERTIES
            TIMEOUT 120
            ENVIRONMENT "SELENITE_RTC_CYCLES=3"
        )
    endif()
    if(NOT SELENITE_ENABLE_TLS)
        add_test(NAME e2e_raw_tls_unavailable COMMAND selenite_e2e_host --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_raw_tls_unavailable.lua")
    endif()
endif()

    set(_selenite_e2e_cases
        "raw_echo|e2e_echo.lua|none"
        "raw_unix|e2e_unix.lua|none"
        "http|e2e_http.lua|none"
        "http_protocol|e2e_http_protocol.lua|none"
        "http_limits|e2e_http_limits.lua|none"
        "http_async|e2e_http_async.lua|none"
        "http_middleware|e2e_http_middleware.lua|none"
        "http_router|e2e_http_router.lua|none"
        "removal|e2e_removal.lua|none"
        "http_body|e2e_http_body.lua|none"
        "http_compression|e2e_http_compression.lua|none"
        "http_sessions|e2e_http_sessions.lua|none"
        "promise|e2e_promise.lua|none"
        "buffer|e2e_buffer.lua|none"
        "codecs|e2e_codecs.lua|none"
        "hash|e2e_hash.lua|none"
        "compression|e2e_compression.lua|none"
        "archive|e2e_archive.lua|none"
        "util|e2e_util.lua|none"
        "rpc|e2e_rpc.lua|none"
        "rpc_async|e2e_rpc_async.lua|none"
        "ws|e2e_ws.lua|none"
        "ws_protocol|e2e_ws_protocol.lua|none"
        "ws_compression|e2e_ws_compression.lua|none"
        "ws_reconnect|e2e_ws_reconnect.lua|none"
        "await|e2e_await.lua|none"
        "stream|e2e_stream.lua|--stream-server"
        "late_events|e2e_late_events.lua|none"
        "stress|e2e_stress.lua|none"
        "http_sharded|e2e_http_sharded.lua|none"
        "ws_sharded|e2e_ws_sharded.lua|none"
        "rpc_sharded|e2e_rpc_sharded.lua|none"
        "sharded_stress|e2e_sharded_stress.lua|none"
        "shutdown_pending|e2e_shutdown_pending.lua|none"
    )

    foreach(_version 51 52 53 54 55)
        set(_runtime_var "SELENITE_TEST_LUA${_version}")
        set(_runtime "${${_runtime_var}}")
        if(EXISTS "${_runtime}")
            message(STATUS "e2e v${_version} runtime: ${_runtime}")
            foreach(_case IN LISTS _selenite_e2e_cases)
                string(REPLACE "|" ";" _parts "${_case}")
                list(GET _parts 0 _name)
                list(GET _parts 1 _script)
                list(GET _parts 2 _extra)
                if(_extra STREQUAL "none")
                    add_test(NAME e2e_v${_version}_${_name}
                        COMMAND selenite_e2e_host_v${_version}
                            --lua "${_runtime}"
                            --module $<TARGET_FILE:selenite_v${_version}>
                            --script "${CMAKE_CURRENT_SOURCE_DIR}/${_script}"
                    )
                else()
                    add_test(NAME e2e_v${_version}_${_name}
                        COMMAND selenite_e2e_host_v${_version}
                            --lua "${_runtime}"
                            --module $<TARGET_FILE:selenite_v${_version}>
                            ${_extra}
                            --script "${CMAKE_CURRENT_SOURCE_DIR}/${_script}"
                    )
                endif()
            endforeach()
        else()
            message(STATUS "e2e v${_version} runtime not found at ${_runtime}; per-version tests disabled for this version")
        endif()
    endforeach()

    foreach(_version 51 52 53 54 55)
        set(_runtime_var "SELENITE_TEST_LUA${_version}")
        set(_runtime "${${_runtime_var}}")
        if(EXISTS "${_runtime}")
            if(TEST e2e_v${_version}_http_compression)
                set_tests_properties(e2e_v${_version}_http_compression PROPERTIES
                    TIMEOUT 120
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
            endif()
            if(TEST e2e_v${_version}_http_sessions)
                set_tests_properties(e2e_v${_version}_http_sessions PROPERTIES
                    TIMEOUT 120
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
            endif()
            if(TEST e2e_v${_version}_sharded_stress)
                set_tests_properties(e2e_v${_version}_sharded_stress PROPERTIES
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
            endif()
            foreach(_workers 1 2 4)
                add_test(NAME e2e_v${_version}_sharded_shutdown_w${_workers}
                    COMMAND selenite_e2e_host_v${_version}
                        --lua "${${_runtime_var}}"
                        --module $<TARGET_FILE:selenite_v${_version}>
                        --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_sharded_shutdown.lua"
                )
                set_tests_properties(e2e_v${_version}_sharded_shutdown_w${_workers} PROPERTIES
                    TIMEOUT 30
                    ENVIRONMENT "SELENITE_IO_THREADS=${_workers};SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
            endforeach()
        endif()
    endforeach()

    if(SELENITE_ENABLE_TLS AND SELENITE_ENABLE_HTTP2)
        foreach(_version 51 52 53 54 55)
            set(_runtime_var "SELENITE_TEST_LUA${_version}")
            set(_runtime "${${_runtime_var}}")
            if(EXISTS "${_runtime}")
                add_test(NAME e2e_v${_version}_http2
                    COMMAND selenite_e2e_host_v${_version}
                        --lua "${_runtime}"
                        --module $<TARGET_FILE:selenite_v${_version}>
                        --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2.lua"
                )
                set_tests_properties(e2e_v${_version}_http2 PROPERTIES
                    TIMEOUT 60
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
                add_test(NAME e2e_v${_version}_http2_sharded
                    COMMAND selenite_e2e_host_v${_version}
                        --lua "${_runtime}"
                        --module $<TARGET_FILE:selenite_v${_version}>
                        --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_sharded.lua"
                )
                add_test(NAME e2e_v${_version}_http2_ws
                    COMMAND selenite_e2e_host_v${_version}
                        --lua "${_runtime}"
                        --module $<TARGET_FILE:selenite_v${_version}>
                        --script "${CMAKE_CURRENT_SOURCE_DIR}/e2e_http2_ws.lua"
                )
                set_tests_properties(e2e_v${_version}_http2_ws PROPERTIES
                    TIMEOUT 60
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
                set_tests_properties(e2e_v${_version}_http2_sharded PROPERTIES
                    TIMEOUT 120
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
            endif()
        endforeach()
    endif()

    if(EXISTS "${SELENITE_TEST_LUAU}")
        message(STATUS "e2e Luau runtime: ${SELENITE_TEST_LUAU}")
        function(selenite_add_luau_e2e name script)
            add_test(NAME e2e_luau_${name}
                COMMAND selenite_e2e_host_luau
                    --lua "${SELENITE_TEST_LUAU}"
                    --module $<TARGET_FILE:selenite_vluau>
                    ${ARGN}
                    --script "${CMAKE_CURRENT_SOURCE_DIR}/${script}"
            )
        endfunction()

        foreach(_case IN LISTS _selenite_e2e_cases)
            string(REPLACE "|" ";" _parts "${_case}")
            list(GET _parts 0 _name)
            list(GET _parts 1 _script)
            list(GET _parts 2 _extra)
            if(_extra STREQUAL "none")
                selenite_add_luau_e2e(${_name} ${_script})
            else()
                selenite_add_luau_e2e(${_name} ${_script} ${_extra})
            endif()
        endforeach()

        selenite_add_luau_e2e(shutdown e2e_shutdown.lua)
        selenite_add_luau_e2e(shutdown_gmod e2e_shutdown.lua --gmod-close)
        selenite_add_luau_e2e(raw_shutdown e2e_raw_shutdown.lua)
        selenite_add_luau_e2e(raw_shutdown_gmod e2e_raw_shutdown.lua --gmod-close)
        selenite_add_luau_e2e(raw_stress e2e_raw_stress.lua)
        selenite_add_luau_e2e(release e2e_release.lua)
        selenite_add_luau_e2e(runtime_io e2e_runtime_io.lua)
        selenite_add_luau_e2e(endpoint_cache e2e_endpoint_cache.lua)
        selenite_add_luau_e2e(errors e2e_errors.lua)
        selenite_add_luau_e2e(security e2e_security.lua)
        selenite_add_luau_e2e(robustness e2e_robustness.lua)
        selenite_add_luau_e2e(ws_handshake e2e_ws_handshake.lua)
        selenite_add_luau_e2e(ws_ordering e2e_ws_ordering.lua)
        selenite_add_luau_e2e(http_ws e2e_http_ws.lua)
        selenite_add_luau_e2e(mq e2e_mq.lua)
        selenite_add_luau_e2e(mq_reconnect e2e_mq_reconnect.lua)
        selenite_add_luau_e2e(nats e2e_nats.lua)
        selenite_add_luau_e2e(nats_js e2e_nats_js.lua)
        selenite_add_luau_e2e(nats_reconnect e2e_nats_reconnect.lua)
        selenite_add_luau_e2e(nats_auth e2e_nats_auth.lua)
        selenite_add_luau_e2e(redis e2e_redis.lua)
        if(SELENITE_ENABLE_POSTGRES)
            selenite_add_luau_e2e(postgres e2e_postgres.lua)
        endif()
        if(SELENITE_ENABLE_MYSQL)
            selenite_add_luau_e2e(mysql e2e_mysql.lua)
        endif()
        selenite_add_luau_e2e(raw_sharded e2e_raw_sharded.lua)
        selenite_add_luau_e2e(ws_tls e2e_ws_tls.lua)
        selenite_add_luau_e2e(rpc_tls e2e_rpc_tls.lua)

        foreach(_name http_compression http_sessions sharded_stress robustness ws_tls rpc_tls)
            if(TEST e2e_luau_${_name})
                set_tests_properties(e2e_luau_${_name} PROPERTIES
                    TIMEOUT 120
                    ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
                )
            endif()
        endforeach()

        set_tests_properties(e2e_luau_raw_stress PROPERTIES TIMEOUT 120)
        set_tests_properties(e2e_luau_runtime_io e2e_luau_endpoint_cache PROPERTIES TIMEOUT 60)
        set_tests_properties(e2e_luau_shutdown e2e_luau_shutdown_gmod e2e_luau_raw_shutdown e2e_luau_raw_shutdown_gmod PROPERTIES TIMEOUT 30)
        set_tests_properties(e2e_luau_mq e2e_luau_mq_reconnect e2e_luau_nats e2e_luau_nats_js e2e_luau_nats_reconnect e2e_luau_nats_auth e2e_luau_redis PROPERTIES TIMEOUT 120)
        if(TEST e2e_luau_postgres)
            set_tests_properties(e2e_luau_postgres PROPERTIES TIMEOUT 120)
        endif()
        if(TEST e2e_luau_mysql)
            set_tests_properties(e2e_luau_mysql PROPERTIES TIMEOUT 120)
        endif()

        foreach(_workers 1 2 4)
            selenite_add_luau_e2e(sharded_shutdown_w${_workers} e2e_sharded_shutdown.lua)
            set_tests_properties(e2e_luau_sharded_shutdown_w${_workers} PROPERTIES
                TIMEOUT 30
                ENVIRONMENT "SELENITE_IO_THREADS=${_workers};SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
            )
        endforeach()

        if(SELENITE_ENABLE_TLS AND SELENITE_ENABLE_HTTP2)
            selenite_add_luau_e2e(http2 e2e_http2.lua)
            selenite_add_luau_e2e(http2_sharded e2e_http2_sharded.lua)
            selenite_add_luau_e2e(http2_ws e2e_http2_ws.lua)
            set_tests_properties(e2e_luau_http2 PROPERTIES
                TIMEOUT 60
                ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
            )
            set_tests_properties(e2e_luau_http2_sharded PROPERTIES
                TIMEOUT 120
                ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
            )
            set_tests_properties(e2e_luau_http2_ws PROPERTIES
                TIMEOUT 60
                ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
            )
        endif()
        if(SELENITE_ENABLE_TLS AND NOT SELENITE_ENABLE_HTTP2)
            selenite_add_luau_e2e(http2_off e2e_http2_off.lua)
            set_tests_properties(e2e_luau_http2_off PROPERTIES
                TIMEOUT 60
                ENVIRONMENT "SELENITE_TEST_TLS_CERT=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_cert.pem;SELENITE_TEST_TLS_KEY=${CMAKE_CURRENT_SOURCE_DIR}/fixtures/tls_key.pem"
            )
        endif()
        if(NOT SELENITE_ENABLE_HTTP3)
            selenite_add_luau_e2e(http3_unavailable e2e_http3_unavailable.lua)
            set_tests_properties(e2e_luau_http3_unavailable PROPERTIES TIMEOUT 30)
        endif()
        if(SELENITE_ENABLE_SODIUM)
            selenite_add_luau_e2e(sodium e2e_sodium.lua)
        endif()
        if(SELENITE_ENABLE_RTC)
            selenite_add_luau_e2e(rtc e2e_rtc.lua)
            selenite_add_luau_e2e(rtc_cycles e2e_rtc_cycles.lua --cycles 3 --gmod-close)
            set_tests_properties(e2e_luau_rtc PROPERTIES TIMEOUT 60)
            set_tests_properties(e2e_luau_rtc_cycles PROPERTIES TIMEOUT 120)
        endif()
    else()
        message(STATUS "e2e Luau runtime not found at ${SELENITE_TEST_LUAU}; Luau e2e tests disabled")
    endif()
