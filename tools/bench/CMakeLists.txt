add_executable(selenite_bench
    bench_main.cpp
    bench_common.cpp
    bench_net.cpp
    bench_runtime.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_server.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_connection.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_common.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_compression.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http1_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http2.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_socket_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_ws.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_http.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_core.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_lua.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_runtime_async.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_io_pool.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_event.cpp
    ${PROJECT_SOURCE_DIR}/src/selenite_raw.cpp
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/api.c
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/http.c
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/src/llhttp.c
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/dyn_sol_core.cpp
)

target_compile_definitions(selenite_bench PRIVATE
    DYN_SOL_ENABLE
    DYN_SOL_USE_HEADERS
    DYN_SOL_USE_DEFINES
    DYN_SOL_USE_LUAJIT
    SELENITE_VERSION="${PROJECT_VERSION}"
    SELENITE_ENABLE_TLS=$<BOOL:${SELENITE_ENABLE_TLS}>
    SELENITE_ENABLE_HTTP2=$<BOOL:${SELENITE_ENABLE_HTTP2}>
    SELENITE_ENABLE_HTTP3=$<BOOL:${SELENITE_ENABLE_HTTP3}>
    SELENITE_ENABLE_ZLIB=$<BOOL:${SELENITE_ENABLE_ZLIB}>
    SELENITE_ENABLE_BROTLI=$<BOOL:${SELENITE_ENABLE_BROTLI}>
    SELENITE_ENABLE_ZSTD=$<BOOL:${SELENITE_ENABLE_ZSTD}>
    SELENITE_ENABLE_SODIUM=$<BOOL:${SELENITE_ENABLE_SODIUM}>
    SELENITE_ENABLE_RTC=$<BOOL:${SELENITE_ENABLE_RTC}>
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
    SELENITE_BENCH_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/tests/fixtures"
)

if(WIN32)
    target_compile_definitions(selenite_bench PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    if(SELENITE_STATIC_DEPS)
        target_compile_definitions(selenite_bench PRIVATE NGHTTP2_STATICLIB)
    endif()
endif()

target_include_directories(selenite_bench PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party
    ${PROJECT_SOURCE_DIR}/third_party/dyn_sol/lua/jit
    ${PROJECT_SOURCE_DIR}/third_party/asio/include
    ${PROJECT_SOURCE_DIR}/third_party/llhttp/include
    ${PROJECT_SOURCE_DIR}/third_party/nlohmann_json/include
)

target_compile_features(selenite_bench PRIVATE cxx_std_20)

set_target_properties(selenite_bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
)

if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
    set_property(TARGET selenite_bench PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

target_link_libraries(selenite_bench PRIVATE Threads::Threads)

if(WIN32)
    target_link_libraries(selenite_bench PRIVATE ws2_32 mswsock bcrypt)
endif()

if(UNIX AND NOT APPLE)
    target_link_libraries(selenite_bench PRIVATE ${CMAKE_DL_LIBS})
endif()

if(TARGET CURL::libcurl)
    target_link_libraries(selenite_bench PRIVATE CURL::libcurl)
else()
    target_include_directories(selenite_bench PRIVATE ${CURL_INCLUDE_DIRS})
    target_link_libraries(selenite_bench PRIVATE ${CURL_LIBRARIES})
    if(WIN32 AND SELENITE_STATIC_DEPS)
        target_compile_definitions(selenite_bench PRIVATE CURL_STATICLIB)
    endif()
endif()

if(SELENITE_ENABLE_TLS)
    target_link_libraries(selenite_bench PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif()

if(SELENITE_ENABLE_HTTP2)
    target_include_directories(selenite_bench PRIVATE ${SELENITE_NGHTTP2_INCLUDE_DIR})
    target_link_libraries(selenite_bench PRIVATE ${SELENITE_NGHTTP2_LIBRARY})
endif()

if(SELENITE_ENABLE_ZLIB)
    target_include_directories(selenite_bench PRIVATE ${SELENITE_ZLIB_INCLUDE_DIR})
    target_link_libraries(selenite_bench PRIVATE ${SELENITE_ZLIB_LIBRARY})
endif()

if(SELENITE_ENABLE_BROTLI)
    target_include_directories(selenite_bench PRIVATE ${SELENITE_BROTLI_INCLUDE_DIR})
    target_link_libraries(selenite_bench PRIVATE ${SELENITE_BROTLI_ENCODER_LIBRARY} ${SELENITE_BROTLI_COMMON_LIBRARY})
endif()

if(SELENITE_ENABLE_ZSTD)
    target_include_directories(selenite_bench PRIVATE ${SELENITE_ZSTD_INCLUDE_DIR})
    target_link_libraries(selenite_bench PRIVATE ${SELENITE_ZSTD_LIBRARY})
endif()
