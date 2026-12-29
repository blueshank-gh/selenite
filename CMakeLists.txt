cmake_minimum_required(VERSION 3.25)

project(selenite VERSION 0.10.0 LANGUAGES C CXX)
set(SELENITE_VERSION "0.10.0-pre")

option(SELENITE_ENABLE_TLS "Enable TLS support. http/https and ws/wss remain runtime scheme choices; OpenSSL is linked only when this is ON. Default ON; disabled with a warning if OpenSSL is not found." ON)
option(SELENITE_ENABLE_SODIUM "Enable selenite.sodium backed by libsodium. When ON, libsodium is located and linked; when OFF, the module is absent. Default ON; disabled with a warning if libsodium is not found." ON)
option(SELENITE_ENABLE_RTC "Enable selenite.rtc backed by libdatachannel (data channels only). Default ON; disabled with a warning if libdatachannel is not found." ON)
option(SELENITE_ENABLE_POSTGRES "Enable selenite.sql.postgres wire-protocol client. Default ON." ON)
option(SELENITE_ENABLE_MYSQL "Enable selenite.sql.mysql wire-protocol client. Default ON." ON)
option(SELENITE_ENABLE_HTTP2 "Enable HTTP/2 server support when TLS and nghttp2 are available. Default ON; disabled with a warning when TLS or nghttp2 is unavailable." ON)
option(SELENITE_ENABLE_HTTP3 "Enable experimental HTTP/3 server support when TLS, a QUIC-capable TLS backend, ngtcp2, and nghttp3 are available. Default OFF; disabled with a warning when unavailable." OFF)
option(SELENITE_ENABLE_ZLIB "Enable zlib dependency discovery for HTTP compression. Default ON; disabled with a warning when zlib is unavailable." ON)
option(SELENITE_ENABLE_BROTLI "Enable Brotli dependency discovery for HTTP response compression. Default ON; disabled with a warning when Brotli is unavailable." ON)
option(SELENITE_ENABLE_ZSTD "Enable Zstandard dependency discovery for HTTP response compression. Default ON; disabled with a warning when Zstandard is unavailable." ON)
option(SELENITE_REQUIRE_TLS "Fail configuration when SELENITE_ENABLE_TLS is ON and OpenSSL is not found." OFF)
option(SELENITE_REQUIRE_SODIUM "Fail configuration when SELENITE_ENABLE_SODIUM is ON and libsodium is not found." OFF)
option(SELENITE_REQUIRE_RTC "Fail configuration when SELENITE_ENABLE_RTC is ON and libdatachannel is not found." OFF)
option(SELENITE_REQUIRE_HTTP2 "Fail configuration when SELENITE_ENABLE_HTTP2 is ON and TLS or nghttp2 is unavailable." OFF)
option(SELENITE_REQUIRE_HTTP3 "Fail configuration when SELENITE_ENABLE_HTTP3 is ON and TLS, a QUIC-capable TLS backend, ngtcp2, or nghttp3 is unavailable." OFF)
option(SELENITE_REQUIRE_ZLIB "Fail configuration when SELENITE_ENABLE_ZLIB is ON and zlib is not found." OFF)
option(SELENITE_REQUIRE_BROTLI "Fail configuration when SELENITE_ENABLE_BROTLI is ON and Brotli is not found." OFF)
option(SELENITE_REQUIRE_ZSTD "Fail configuration when SELENITE_ENABLE_ZSTD is ON and zstd is not found." OFF)
option(SELENITE_STATIC_DEPS "Prefer static native dependencies. Static archives must be position-independent when building a shared module." ON)
option(SELENITE_STATIC_STDLIB "Link the GNU C++ runtime and libgcc statically into the module." ON)
option(SELENITE_MSVC_STATIC_RUNTIME "Link the MSVC C runtime statically (/MT). Keep this ON when the host process was built against the static CRT; mixing CRTs across the module boundary is unsafe." ON)
option(SELENITE_BUILD_BENCHMARKS "Build the standalone benchmark executable under tools/bench." ON)
set(SELENITE_SODIUM_ROOT "" CACHE PATH "Prefix of a libsodium installation, for example a vcpkg static triplet root such as .../vcpkg/installed/x64-windows-static")
set(SELENITE_RTC_ROOT "" CACHE PATH "Prefix of a libdatachannel installation")
set(SELENITE_CURL_ROOT "" CACHE PATH "Prefix of a libcurl installation, for example a vcpkg static triplet root")
set(SELENITE_NGHTTP2_ROOT "" CACHE PATH "Prefix of a libnghttp2 installation, for example a vcpkg static triplet root")
set(SELENITE_NGTCP2_ROOT "" CACHE PATH "Prefix of an ngtcp2 installation, for example a vcpkg static triplet root")
set(SELENITE_NGHTTP3_ROOT "" CACHE PATH "Prefix of an nghttp3 installation, for example a vcpkg static triplet root")
set(SELENITE_ZLIB_ROOT "" CACHE PATH "Prefix of a zlib installation, for example a vcpkg static triplet root")
set(SELENITE_BROTLI_ROOT "" CACHE PATH "Prefix of a Brotli installation, for example a vcpkg static triplet root")
set(SELENITE_ZSTD_ROOT "" CACHE PATH "Prefix of a Zstandard installation, for example a vcpkg static triplet root")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_definitions(ASIO_DISABLE_STD_ALIGNED_ALLOC)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(WIN32)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(SELENITE_ARCH win64)
    else()
        set(SELENITE_ARCH win86)
    endif()
elseif(APPLE)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(SELENITE_ARCH mac64)
    else()
        set(SELENITE_ARCH mac86)
    endif()
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _selenite_system_processor)
    if(_selenite_system_processor MATCHES "^(aarch64|arm64)$")
        set(SELENITE_ARCH linuxarm64)
    elseif(_selenite_system_processor MATCHES "^arm")
        set(SELENITE_ARCH linuxarm)
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(SELENITE_ARCH linux64)
    else()
        set(SELENITE_ARCH linux86)
    endif()
endif()

set(_selenite_linux_32bit_x86 FALSE)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    if(NOT _selenite_system_processor MATCHES "^arm")
        set(_selenite_linux_32bit_x86 TRUE)
    endif()
endif()

if(DEFINED ENV{VCPKG_ROOT})
    set(_selenite_vcpkg_triplet "")
    if(WIN32)
        if(CMAKE_SIZEOF_VOID_P EQUAL 8)
            set(_selenite_vcpkg_triplet "x64-windows-static")
        else()
            set(_selenite_vcpkg_triplet "x86-windows-static")
        endif()
    endif()
    if(_selenite_vcpkg_triplet)
        set(_selenite_vcpkg_prefix "$ENV{VCPKG_ROOT}/installed/${_selenite_vcpkg_triplet}")
        if(EXISTS "${_selenite_vcpkg_prefix}/include")
            list(APPEND CMAKE_PREFIX_PATH "${_selenite_vcpkg_prefix}")
            if(NOT SELENITE_SODIUM_ROOT)
                set(SELENITE_SODIUM_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_CURL_ROOT)
                set(SELENITE_CURL_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_NGHTTP2_ROOT)
                set(SELENITE_NGHTTP2_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_NGTCP2_ROOT)
                set(SELENITE_NGTCP2_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_NGHTTP3_ROOT)
                set(SELENITE_NGHTTP3_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_ZLIB_ROOT)
                set(SELENITE_ZLIB_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_BROTLI_ROOT)
                set(SELENITE_BROTLI_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT SELENITE_ZSTD_ROOT)
                set(SELENITE_ZSTD_ROOT "${_selenite_vcpkg_prefix}")
            endif()
            if(NOT OPENSSL_ROOT_DIR)
                set(OPENSSL_ROOT_DIR "${_selenite_vcpkg_prefix}")
            endif()
            message(STATUS "vcpkg static prefix: ${_selenite_vcpkg_prefix}")
        endif()
    endif()
endif()

if(SELENITE_CURL_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_CURL_ROOT}")
endif()
if(SELENITE_NGHTTP2_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_NGHTTP2_ROOT}")
endif()
if(SELENITE_NGTCP2_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_NGTCP2_ROOT}")
endif()
if(SELENITE_NGHTTP3_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_NGHTTP3_ROOT}")
endif()
if(SELENITE_ZLIB_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_ZLIB_ROOT}")
endif()
if(SELENITE_BROTLI_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_BROTLI_ROOT}")
endif()
if(SELENITE_ZSTD_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${SELENITE_ZSTD_ROOT}")
endif()

if(SELENITE_ENABLE_TLS)
    if(SELENITE_STATIC_DEPS)
        set(OPENSSL_USE_STATIC_LIBS TRUE)
    endif()
    if(_selenite_linux_32bit_x86 AND NOT OPENSSL_ROOT_DIR)
        set(_selenite_saved_library_architecture "${CMAKE_LIBRARY_ARCHITECTURE}")
        set(CMAKE_LIBRARY_ARCHITECTURE "i386-linux-gnu")
        find_package(OpenSSL QUIET MODULE)
        set(CMAKE_LIBRARY_ARCHITECTURE "${_selenite_saved_library_architecture}")
    else()
        find_package(OpenSSL QUIET)
    endif()
    if(NOT OpenSSL_FOUND AND SELENITE_STATIC_DEPS)
        set(OPENSSL_USE_STATIC_LIBS FALSE)
        if(_selenite_linux_32bit_x86 AND NOT OPENSSL_ROOT_DIR)
            set(_selenite_saved_library_architecture "${CMAKE_LIBRARY_ARCHITECTURE}")
            set(CMAKE_LIBRARY_ARCHITECTURE "i386-linux-gnu")
            find_package(OpenSSL QUIET MODULE)
            set(CMAKE_LIBRARY_ARCHITECTURE "${_selenite_saved_library_architecture}")
        else()
            find_package(OpenSSL QUIET)
        endif()
    endif()
    if(NOT OpenSSL_FOUND)
        if(SELENITE_REQUIRE_TLS)
            message(FATAL_ERROR "SELENITE_ENABLE_TLS and SELENITE_REQUIRE_TLS are ON, but OpenSSL was not found. Set OPENSSL_ROOT_DIR or install OpenSSL.")
        endif()
        message(WARNING "SELENITE_ENABLE_TLS is ON but OpenSSL was not found. TLS will be disabled. Set OPENSSL_ROOT_DIR or pass -DSELENITE_ENABLE_TLS=OFF.")
        set(SELENITE_ENABLE_TLS OFF)
    endif()
endif()

if(SELENITE_ENABLE_HTTP2)
    if(NOT SELENITE_ENABLE_TLS)
        if(SELENITE_REQUIRE_HTTP2)
            message(FATAL_ERROR "SELENITE_ENABLE_HTTP2 and SELENITE_REQUIRE_HTTP2 are ON, but TLS is disabled. HTTP/2 requires SELENITE_ENABLE_TLS=ON.")
        endif()
        message(WARNING "SELENITE_ENABLE_HTTP2 is ON but TLS is disabled. HTTP/2 will be disabled; TLS ALPN advertises http/1.1 only.")
        set(SELENITE_ENABLE_HTTP2 OFF)
    else()
        if(SELENITE_STATIC_DEPS AND SELENITE_NGHTTP2_ROOT)
            set(_selenite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
            if(WIN32)
                set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
            else()
                set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
            endif()
        endif()
        if(SELENITE_NGHTTP2_ROOT)
            find_path(SELENITE_NGHTTP2_INCLUDE_DIR
                NAMES nghttp2/nghttp2.h
                HINTS "${SELENITE_NGHTTP2_ROOT}" "${SELENITE_NGHTTP2_ROOT}/include"
                NO_DEFAULT_PATH
            )
            find_library(SELENITE_NGHTTP2_LIBRARY
                NAMES nghttp2 libnghttp2
                HINTS "${SELENITE_NGHTTP2_ROOT}" "${SELENITE_NGHTTP2_ROOT}/lib"
                NO_DEFAULT_PATH
            )
        else()
            find_path(SELENITE_NGHTTP2_INCLUDE_DIR
                NAMES nghttp2/nghttp2.h
            )
            find_library(SELENITE_NGHTTP2_LIBRARY
                NAMES nghttp2 libnghttp2
            )
        endif()
        if(SELENITE_STATIC_DEPS AND SELENITE_NGHTTP2_ROOT)
            set(CMAKE_FIND_LIBRARY_SUFFIXES "${_selenite_saved_library_suffixes}")
        endif()
        if(NOT SELENITE_NGHTTP2_INCLUDE_DIR OR NOT SELENITE_NGHTTP2_LIBRARY)
            if(SELENITE_REQUIRE_HTTP2)
                message(FATAL_ERROR "SELENITE_ENABLE_HTTP2 and SELENITE_REQUIRE_HTTP2 are ON, but libnghttp2 was not found. Set SELENITE_NGHTTP2_ROOT or install nghttp2.")
            endif()
            message(WARNING "SELENITE_ENABLE_HTTP2 is ON but libnghttp2 was not found. HTTP/2 will be disabled; TLS ALPN advertises http/1.1 only. Set SELENITE_NGHTTP2_ROOT or pass -DSELENITE_ENABLE_HTTP2=OFF.")
            set(SELENITE_ENABLE_HTTP2 OFF)
        else()
            message(STATUS "nghttp2 include: ${SELENITE_NGHTTP2_INCLUDE_DIR}")
            message(STATUS "nghttp2 library: ${SELENITE_NGHTTP2_LIBRARY}")
        endif()
    endif()
endif()

if(SELENITE_ENABLE_HTTP3)
    set(_selenite_http3_unavailable_reason "")
    if(NOT SELENITE_ENABLE_TLS)
        set(_selenite_http3_unavailable_reason "TLS is disabled")
    elseif(OpenSSL_VERSION VERSION_LESS "3.5.0")
        set(_selenite_http3_unavailable_reason "OpenSSL ${OpenSSL_VERSION} is older than 3.5.0 and lacks ngtcp2 QUIC support")
    endif()
    if(_selenite_http3_unavailable_reason)
        if(SELENITE_REQUIRE_HTTP3)
            message(FATAL_ERROR "SELENITE_ENABLE_HTTP3 and SELENITE_REQUIRE_HTTP3 are ON, but ${_selenite_http3_unavailable_reason}.")
        endif()
        message(WARNING "SELENITE_ENABLE_HTTP3 is ON but ${_selenite_http3_unavailable_reason}. HTTP/3 will be disabled.")
        set(SELENITE_ENABLE_HTTP3 OFF)
    else()
        if(SELENITE_STATIC_DEPS AND (SELENITE_NGTCP2_ROOT OR SELENITE_NGHTTP3_ROOT))
            set(_selenite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
            if(WIN32)
                set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
            else()
                set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
            endif()
        endif()
        if(SELENITE_NGTCP2_ROOT)
            find_path(SELENITE_NGTCP2_INCLUDE_DIR
                NAMES ngtcp2/ngtcp2.h
                HINTS "${SELENITE_NGTCP2_ROOT}" "${SELENITE_NGTCP2_ROOT}/include"
                NO_DEFAULT_PATH
            )
            find_library(SELENITE_NGTCP2_LIBRARY
                NAMES ngtcp2 libngtcp2
                HINTS "${SELENITE_NGTCP2_ROOT}" "${SELENITE_NGTCP2_ROOT}/lib"
                NO_DEFAULT_PATH
            )
        else()
            find_path(SELENITE_NGTCP2_INCLUDE_DIR
                NAMES ngtcp2/ngtcp2.h
            )
            find_library(SELENITE_NGTCP2_LIBRARY
                NAMES ngtcp2 libngtcp2
            )
        endif()
        if(SELENITE_NGHTTP3_ROOT)
            find_path(SELENITE_NGHTTP3_INCLUDE_DIR
                NAMES nghttp3/nghttp3.h
                HINTS "${SELENITE_NGHTTP3_ROOT}" "${SELENITE_NGHTTP3_ROOT}/include"
                NO_DEFAULT_PATH
            )
            find_library(SELENITE_NGHTTP3_LIBRARY
                NAMES nghttp3 libnghttp3
                HINTS "${SELENITE_NGHTTP3_ROOT}" "${SELENITE_NGHTTP3_ROOT}/lib"
                NO_DEFAULT_PATH
            )
        else()
            find_path(SELENITE_NGHTTP3_INCLUDE_DIR
                NAMES nghttp3/nghttp3.h
            )
            find_library(SELENITE_NGHTTP3_LIBRARY
                NAMES nghttp3 libnghttp3
            )
        endif()
        if(SELENITE_STATIC_DEPS AND (SELENITE_NGTCP2_ROOT OR SELENITE_NGHTTP3_ROOT))
            set(CMAKE_FIND_LIBRARY_SUFFIXES "${_selenite_saved_library_suffixes}")
        endif()
        set(_selenite_http3_missing "")
        if(NOT SELENITE_NGTCP2_INCLUDE_DIR OR NOT SELENITE_NGTCP2_LIBRARY)
            list(APPEND _selenite_http3_missing "ngtcp2")
        endif()
        if(NOT SELENITE_NGHTTP3_INCLUDE_DIR OR NOT SELENITE_NGHTTP3_LIBRARY)
            list(APPEND _selenite_http3_missing "nghttp3")
        endif()
        if(_selenite_http3_missing)
            string(REPLACE ";" ", " _selenite_http3_missing_text "${_selenite_http3_missing}")
            if(SELENITE_REQUIRE_HTTP3)
                message(FATAL_ERROR "SELENITE_ENABLE_HTTP3 and SELENITE_REQUIRE_HTTP3 are ON, but ${_selenite_http3_missing_text} was not found. Set SELENITE_NGTCP2_ROOT and SELENITE_NGHTTP3_ROOT or install the libraries.")
            endif()
            message(WARNING "SELENITE_ENABLE_HTTP3 is ON but ${_selenite_http3_missing_text} was not found. HTTP/3 will be disabled. Set SELENITE_NGTCP2_ROOT and SELENITE_NGHTTP3_ROOT or pass -DSELENITE_ENABLE_HTTP3=OFF.")
            set(SELENITE_ENABLE_HTTP3 OFF)
        else()
            message(STATUS "ngtcp2 include: ${SELENITE_NGTCP2_INCLUDE_DIR}")
            message(STATUS "ngtcp2 library: ${SELENITE_NGTCP2_LIBRARY}")
            message(STATUS "nghttp3 include: ${SELENITE_NGHTTP3_INCLUDE_DIR}")
            message(STATUS "nghttp3 library: ${SELENITE_NGHTTP3_LIBRARY}")
        endif()
    endif()
endif()

if(SELENITE_ENABLE_ZLIB)
    if(SELENITE_STATIC_DEPS AND SELENITE_ZLIB_ROOT)
        set(_selenite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    if(SELENITE_ZLIB_ROOT)
        find_path(SELENITE_ZLIB_INCLUDE_DIR
            NAMES zlib.h
            PATHS "${SELENITE_ZLIB_ROOT}/include"
            NO_DEFAULT_PATH
        )
        find_library(SELENITE_ZLIB_LIBRARY
            NAMES zlib z zlibstatic libz zs libzs
            PATHS "${SELENITE_ZLIB_ROOT}/lib"
            NO_DEFAULT_PATH
        )
    else()
        find_path(SELENITE_ZLIB_INCLUDE_DIR
            NAMES zlib.h
        )
        find_library(SELENITE_ZLIB_LIBRARY
            NAMES zlib z zlibstatic libz zs libzs
        )
    endif()
    if(SELENITE_STATIC_DEPS AND SELENITE_ZLIB_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_selenite_saved_library_suffixes}")
    endif()
    if(NOT SELENITE_ZLIB_INCLUDE_DIR OR NOT SELENITE_ZLIB_LIBRARY)
        if(SELENITE_REQUIRE_ZLIB)
            message(FATAL_ERROR "SELENITE_ENABLE_ZLIB and SELENITE_REQUIRE_ZLIB are ON, but zlib was not found. Set SELENITE_ZLIB_ROOT or install zlib.")
        endif()
        message(WARNING "SELENITE_ENABLE_ZLIB is ON but zlib was not found. HTTP compression support will be disabled. Set SELENITE_ZLIB_ROOT or pass -DSELENITE_ENABLE_ZLIB=OFF.")
        set(SELENITE_ENABLE_ZLIB OFF)
    else()
        message(STATUS "zlib include: ${SELENITE_ZLIB_INCLUDE_DIR}")
        message(STATUS "zlib library: ${SELENITE_ZLIB_LIBRARY}")
        set(ZLIB_INCLUDE_DIR "${SELENITE_ZLIB_INCLUDE_DIR}" CACHE PATH "zlib include directory" FORCE)
        set(ZLIB_LIBRARY "${SELENITE_ZLIB_LIBRARY}" CACHE FILEPATH "zlib library" FORCE)
        set(ZLIB_LIBRARY_RELEASE "${SELENITE_ZLIB_LIBRARY}" CACHE FILEPATH "zlib release library" FORCE)
        set(ZLIB_LIBRARY_DEBUG "${SELENITE_ZLIB_LIBRARY}" CACHE FILEPATH "zlib debug library" FORCE)
    endif()
endif()

if(SELENITE_ENABLE_BROTLI)
    if(SELENITE_STATIC_DEPS AND SELENITE_BROTLI_ROOT)
        set(_selenite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    if(SELENITE_BROTLI_ROOT)
        find_path(SELENITE_BROTLI_INCLUDE_DIR
            NAMES brotli/encode.h
            PATHS "${SELENITE_BROTLI_ROOT}/include"
            NO_DEFAULT_PATH
        )
        find_library(SELENITE_BROTLI_ENCODER_LIBRARY
            NAMES brotlienc libbrotlienc
            PATHS "${SELENITE_BROTLI_ROOT}/lib"
            NO_DEFAULT_PATH
        )
        find_library(SELENITE_BROTLI_DECODER_LIBRARY
            NAMES brotlidec libbrotlidec
            PATHS "${SELENITE_BROTLI_ROOT}/lib"
            NO_DEFAULT_PATH
        )
        find_library(SELENITE_BROTLI_COMMON_LIBRARY
            NAMES brotlicommon libbrotlicommon
            PATHS "${SELENITE_BROTLI_ROOT}/lib"
            NO_DEFAULT_PATH
        )
    else()
        find_path(SELENITE_BROTLI_INCLUDE_DIR
            NAMES brotli/encode.h
        )
        find_library(SELENITE_BROTLI_ENCODER_LIBRARY
            NAMES brotlienc libbrotlienc
        )
        find_library(SELENITE_BROTLI_DECODER_LIBRARY
            NAMES brotlidec libbrotlidec
        )
        find_library(SELENITE_BROTLI_COMMON_LIBRARY
            NAMES brotlicommon libbrotlicommon
        )
    endif()
    if(SELENITE_STATIC_DEPS AND SELENITE_BROTLI_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_selenite_saved_library_suffixes}")
    endif()
    if(NOT SELENITE_BROTLI_INCLUDE_DIR OR NOT SELENITE_BROTLI_ENCODER_LIBRARY OR NOT SELENITE_BROTLI_DECODER_LIBRARY
        OR NOT SELENITE_BROTLI_COMMON_LIBRARY)
        if(SELENITE_REQUIRE_BROTLI)
            message(FATAL_ERROR "SELENITE_ENABLE_BROTLI and SELENITE_REQUIRE_BROTLI are ON, but Brotli was not found. Set SELENITE_BROTLI_ROOT or install Brotli.")
        endif()
        message(WARNING "SELENITE_ENABLE_BROTLI is ON but Brotli was not found. Brotli response compression will be disabled. Set SELENITE_BROTLI_ROOT or pass -DSELENITE_ENABLE_BROTLI=OFF.")
        set(SELENITE_ENABLE_BROTLI OFF)
    else()
        message(STATUS "Brotli include: ${SELENITE_BROTLI_INCLUDE_DIR}")
        message(STATUS "Brotli encoder: ${SELENITE_BROTLI_ENCODER_LIBRARY}")
        message(STATUS "Brotli decoder: ${SELENITE_BROTLI_DECODER_LIBRARY}")
        message(STATUS "Brotli common: ${SELENITE_BROTLI_COMMON_LIBRARY}")
    endif()
endif()

if(SELENITE_ENABLE_ZSTD)
    if(SELENITE_STATIC_DEPS AND SELENITE_ZSTD_ROOT)
        set(_selenite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    if(SELENITE_ZSTD_ROOT)
        find_path(SELENITE_ZSTD_INCLUDE_DIR
            NAMES zstd.h
            PATHS "${SELENITE_ZSTD_ROOT}/include"
            NO_DEFAULT_PATH
        )
        find_library(SELENITE_ZSTD_LIBRARY
            NAMES zstd libzstd
            PATHS "${SELENITE_ZSTD_ROOT}/lib"
            NO_DEFAULT_PATH
        )
    else()
        find_path(SELENITE_ZSTD_INCLUDE_DIR
            NAMES zstd.h
        )
        find_library(SELENITE_ZSTD_LIBRARY
            NAMES zstd libzstd
        )
    endif()
    if(SELENITE_STATIC_DEPS AND SELENITE_ZSTD_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_selenite_saved_library_suffixes}")
    endif()
    if(NOT SELENITE_ZSTD_INCLUDE_DIR OR NOT SELENITE_ZSTD_LIBRARY)
        if(SELENITE_REQUIRE_ZSTD)
            message(FATAL_ERROR "SELENITE_ENABLE_ZSTD and SELENITE_REQUIRE_ZSTD are ON, but zstd was not found. Set SELENITE_ZSTD_ROOT or install Zstandard.")
        endif()
        message(WARNING "SELENITE_ENABLE_ZSTD is ON but zstd was not found. Zstandard response compression will be disabled. Set SELENITE_ZSTD_ROOT or pass -DSELENITE_ENABLE_ZSTD=OFF.")
        set(SELENITE_ENABLE_ZSTD OFF)
    else()
        message(STATUS "zstd include: ${SELENITE_ZSTD_INCLUDE_DIR}")
        message(STATUS "zstd library: ${SELENITE_ZSTD_LIBRARY}")
    endif()
endif()

if(SELENITE_ENABLE_SODIUM)
    if(SELENITE_STATIC_DEPS AND SELENITE_SODIUM_ROOT)
        set(_selenite_saved_library_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        if(WIN32)
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".lib")
        else()
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        endif()
    endif()
    find_path(SELENITE_SODIUM_INCLUDE_DIR
        NAMES sodium.h
        HINTS "${SELENITE_SODIUM_ROOT}" "${SELENITE_SODIUM_ROOT}/include"
    )
    find_library(SELENITE_SODIUM_LIBRARY
        NAMES sodium libsodium
        HINTS "${SELENITE_SODIUM_ROOT}" "${SELENITE_SODIUM_ROOT}/lib"
    )
    if(SELENITE_STATIC_DEPS AND SELENITE_SODIUM_ROOT)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_selenite_saved_library_suffixes}")
    endif()
    if(NOT SELENITE_SODIUM_INCLUDE_DIR OR NOT SELENITE_SODIUM_LIBRARY)
        if(SELENITE_REQUIRE_SODIUM)
            message(FATAL_ERROR "SELENITE_ENABLE_SODIUM and SELENITE_REQUIRE_SODIUM are ON, but libsodium was not found. Set SELENITE_SODIUM_ROOT or install libsodium.")
        endif()
        message(WARNING "SELENITE_ENABLE_SODIUM is ON but libsodium was not found. selenite.sodium will be disabled. Set SELENITE_SODIUM_ROOT or pass -DSELENITE_ENABLE_SODIUM=OFF.")
        set(SELENITE_ENABLE_SODIUM OFF)
    else()
        message(STATUS "libsodium include: ${SELENITE_SODIUM_INCLUDE_DIR}")
        message(STATUS "libsodium library: ${SELENITE_SODIUM_LIBRARY}")
    endif()
endif()

if(SELENITE_ENABLE_RTC)
    if(SELENITE_RTC_ROOT)
        list(APPEND CMAKE_PREFIX_PATH "${SELENITE_RTC_ROOT}")
    endif()
    if(_selenite_vcpkg_prefix)
        list(APPEND CMAKE_PREFIX_PATH "${_selenite_vcpkg_prefix}")
    endif()
    find_package(LibDataChannel CONFIG QUIET)
    if(NOT LibDataChannel_FOUND)
        if(SELENITE_REQUIRE_RTC)
            message(FATAL_ERROR "SELENITE_ENABLE_RTC and SELENITE_REQUIRE_RTC are ON, but libdatachannel was not found. Set SELENITE_RTC_ROOT or install libdatachannel.")
        endif()
        message(WARNING "SELENITE_ENABLE_RTC is ON but libdatachannel was not found. selenite.rtc will be disabled. Set SELENITE_RTC_ROOT or pass -DSELENITE_ENABLE_RTC=OFF.")
        set(SELENITE_ENABLE_RTC OFF)
    else()
        message(STATUS "libdatachannel found for selenite.rtc")
    endif()
endif()

find_package(CURL CONFIG QUIET)
if(NOT CURL_FOUND)
    if(SELENITE_STATIC_DEPS)
        set(CURL_USE_STATIC_LIBS TRUE)
    endif()
    find_package(CURL REQUIRED)
endif()
if(NOT CURL_FOUND)
    message(FATAL_ERROR "libcurl was not found. Set SELENITE_CURL_ROOT or install libcurl.")
endif()
message(STATUS "libcurl libraries: ${CURL_LIBRARIES}")

find_package(Threads REQUIRED)

set(SELENITE_OUTPUT_DIR "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

set(SELENITE_SODIUM_SOURCES "")
if(SELENITE_ENABLE_SODIUM)
    list(APPEND SELENITE_SODIUM_SOURCES src/selenite_sodium.cpp)
endif()

set(SELENITE_SQL_SOURCES "")
if(SELENITE_ENABLE_POSTGRES OR SELENITE_ENABLE_MYSQL)
    list(APPEND SELENITE_SQL_SOURCES
        src/selenite_sql.cpp
        src/selenite_sql_client.cpp
        src/selenite_sql_lua.cpp
        src/selenite_sql_crypto.cpp
    )
endif()
if(SELENITE_ENABLE_POSTGRES)
    list(APPEND SELENITE_SQL_SOURCES
        src/selenite_sql_postgres.cpp
        src/selenite_sql_postgres_protocol.cpp
    )
endif()
if(SELENITE_ENABLE_MYSQL)
    list(APPEND SELENITE_SQL_SOURCES
        src/selenite_sql_mysql.cpp
        src/selenite_sql_mysql_protocol.cpp
    )
endif()

function(selenite_add_target target lua_define lua_includedir)
    if(LUNAPACK_BUNDLED)
        set(_selenite_target_type OBJECT)
    else()
        set(_selenite_target_type SHARED)
    endif()
    add_library(${target} ${_selenite_target_type}
        src/entry_point.cpp
        src/selenite_binding.cpp
        src/selenite_runtime.cpp
        src/selenite_runtime_core.cpp
        src/selenite_runtime_lua.cpp
        src/selenite_runtime_async.cpp
        src/selenite_io_pool.cpp
        src/selenite_event.cpp
        src/selenite_util.cpp
        src/selenite_raw.cpp
        src/selenite_buffer.cpp
        src/selenite_codecs.cpp
        src/selenite_codecs_toml.cpp
        src/selenite_codecs_yaml.cpp
        src/selenite_hash.cpp
        src/selenite_compression.cpp
        src/selenite_archive.cpp
        src/selenite_net.cpp
        src/selenite_net_util.cpp
        src/selenite_http_options.cpp
        src/selenite_http_request.cpp
        src/selenite_http_lua_client.cpp
        src/selenite_http_lua_response.cpp
        src/selenite_http_lua_chain.cpp
        src/selenite_http_lua_router.cpp
        src/selenite_http_lua_server.cpp
        src/selenite_ws_lua.cpp
        src/selenite_sessions.cpp
        src/selenite_socket_stream.cpp
        src/selenite_http_common.cpp
        src/selenite_http_compression.cpp
        src/selenite_http_stream.cpp
        src/selenite_http1_stream.cpp
        src/selenite_http_connection.cpp
        src/selenite_http2.cpp
        src/selenite_http_server.cpp
        src/selenite_ws.cpp
        src/selenite_http.cpp
        src/selenite_rpc.cpp
        src/selenite_rpc_util.cpp
        src/selenite_rpc_client.cpp
        src/selenite_rpc_server.cpp
        third_party/llhttp/src/api.c
        third_party/llhttp/src/http.c
        third_party/llhttp/src/llhttp.c
        src/selenite_mq_protocol.cpp
        src/selenite_mq.cpp
        src/selenite_nats.cpp
        src/selenite_nats_protocol.cpp
        src/selenite_nats_auth.cpp
        src/selenite_nats_client.cpp
        src/selenite_nats_jetstream.cpp
        src/selenite_nats_kv.cpp
        src/selenite_nats_object.cpp
        src/selenite_redis_protocol.cpp
        src/selenite_redis.cpp
        src/selenite_rtc.cpp
        third_party/dyn_sol/dyn_sol_core.cpp
        ${SELENITE_SODIUM_SOURCES}
        ${SELENITE_SQL_SOURCES}
    )

    target_compile_definitions(${target} PRIVATE
        DYN_SOL_ENABLE
        DYN_SOL_USE_HEADERS
        DYN_SOL_USE_DEFINES
        ${lua_define}
        SELENITE_VERSION="${SELENITE_VERSION}"
        SELENITE_ENABLE_TLS=$<BOOL:${SELENITE_ENABLE_TLS}>
        SELENITE_ENABLE_HTTP2=$<BOOL:${SELENITE_ENABLE_HTTP2}>
        SELENITE_ENABLE_HTTP3=$<BOOL:${SELENITE_ENABLE_HTTP3}>
        SELENITE_ENABLE_ZLIB=$<BOOL:${SELENITE_ENABLE_ZLIB}>
        SELENITE_ENABLE_BROTLI=$<BOOL:${SELENITE_ENABLE_BROTLI}>
        SELENITE_ENABLE_ZSTD=$<BOOL:${SELENITE_ENABLE_ZSTD}>
        SELENITE_ENABLE_SODIUM=$<BOOL:${SELENITE_ENABLE_SODIUM}>
        SELENITE_ENABLE_RTC=$<BOOL:${SELENITE_ENABLE_RTC}>
        SELENITE_ENABLE_POSTGRES=$<BOOL:${SELENITE_ENABLE_POSTGRES}>
        SELENITE_ENABLE_MYSQL=$<BOOL:${SELENITE_ENABLE_MYSQL}>
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
    )

    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    endif()

    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dyn_sol/${lua_includedir}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/asio/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/llhttp/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann_json/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tomlplusplus/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fkyaml/include
    )

    target_compile_features(${target} PRIVATE cxx_std_20)
    target_link_libraries(${target} PRIVATE Threads::Threads)

    if(WIN32)
        target_link_libraries(${target} PRIVATE ws2_32 mswsock bcrypt)
        if(SELENITE_ENABLE_TLS)
            target_link_libraries(${target} PRIVATE crypt32)
        endif()
    endif()

    set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES
        POSITION_INDEPENDENT_CODE ON
    )
    if(NOT _selenite_target_type STREQUAL "OBJECT")
        set_target_properties(${target} PROPERTIES
            OUTPUT_NAME "${target}_${SELENITE_ARCH}"
            PREFIX ""
            RUNTIME_OUTPUT_DIRECTORY "${SELENITE_OUTPUT_DIR}"
            LIBRARY_OUTPUT_DIRECTORY "${SELENITE_OUTPUT_DIR}"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>"
            PDB_OUTPUT_DIRECTORY "${SELENITE_OUTPUT_DIR}"
        )
    endif()

    if(MSVC AND SELENITE_MSVC_STATIC_RUNTIME)
        set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()

    if(TARGET CURL::libcurl)
        target_link_libraries(${target} PRIVATE CURL::libcurl)
    else()
        target_include_directories(${target} PRIVATE ${CURL_INCLUDE_DIRS})
        target_link_libraries(${target} PRIVATE ${CURL_LIBRARIES})
        if(WIN32 AND SELENITE_STATIC_DEPS)
            target_compile_definitions(${target} PRIVATE CURL_STATICLIB)
        endif()
    endif()

    if(SELENITE_ENABLE_TLS)
        target_link_libraries(${target} PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    endif()

    if(SELENITE_ENABLE_HTTP2)
        target_include_directories(${target} PRIVATE ${SELENITE_NGHTTP2_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${SELENITE_NGHTTP2_LIBRARY})
        if(WIN32 AND SELENITE_STATIC_DEPS)
            target_compile_definitions(${target} PRIVATE NGHTTP2_STATICLIB)
        endif()
    endif()

    if(SELENITE_ENABLE_HTTP3)
        target_include_directories(${target} PRIVATE
            ${SELENITE_NGTCP2_INCLUDE_DIR}
            ${SELENITE_NGHTTP3_INCLUDE_DIR}
        )
        target_link_libraries(${target} PRIVATE
            ${SELENITE_NGTCP2_LIBRARY}
            ${SELENITE_NGHTTP3_LIBRARY}
        )
    endif()

    if(SELENITE_ENABLE_ZLIB)
        target_include_directories(${target} PRIVATE ${SELENITE_ZLIB_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${SELENITE_ZLIB_LIBRARY})
    endif()

    if(SELENITE_ENABLE_BROTLI)
        target_include_directories(${target} PRIVATE ${SELENITE_BROTLI_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${SELENITE_BROTLI_ENCODER_LIBRARY} ${SELENITE_BROTLI_DECODER_LIBRARY} ${SELENITE_BROTLI_COMMON_LIBRARY})
    endif()

    if(SELENITE_ENABLE_ZSTD)
        target_include_directories(${target} PRIVATE ${SELENITE_ZSTD_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${SELENITE_ZSTD_LIBRARY})
    endif()

    if(SELENITE_ENABLE_SODIUM)
        target_include_directories(${target} PRIVATE ${SELENITE_SODIUM_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${SELENITE_SODIUM_LIBRARY})
    endif()

    if(SELENITE_ENABLE_RTC)
        if(TARGET LibDataChannel::LibDataChannel)
            target_link_libraries(${target} PRIVATE LibDataChannel::LibDataChannel)
        elseif(TARGET LibDataChannel::LibDataChannelStatic)
            target_link_libraries(${target} PRIVATE LibDataChannel::LibDataChannelStatic)
        else()
            message(FATAL_ERROR "LibDataChannel was found but exports no known target")
        endif()
    endif()

    if(MSVC AND NOT _selenite_target_type STREQUAL "OBJECT")
        set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:/Gw>")
        target_compile_options(${target} PRIVATE "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:CXX>>:/Zc:inline>")
    endif()

    if(UNIX AND NOT APPLE)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:-g0>")
            target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:-ffunction-sections>" "$<$<CONFIG:Release>:-fdata-sections>")
            target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:-Wl,--gc-sections>")
        endif()
        target_link_libraries(${target} PRIVATE ${CMAKE_DL_LIBS})
        target_link_options(${target} PRIVATE "-Wl,--exclude-libs,ALL")
        target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:-Wl,-s>")
        if(SELENITE_ARCH STREQUAL "linuxarm")
            find_library(SELENITE_ATOMIC_LIBRARY NAMES atomic)
            if(SELENITE_ATOMIC_LIBRARY)
                target_link_libraries(${target} PRIVATE ${SELENITE_ATOMIC_LIBRARY})
            endif()
        endif()
        if(SELENITE_STATIC_STDLIB AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_link_options(${target} PRIVATE "-static-libstdc++" "-static-libgcc")
        endif()
    endif()
endfunction()

selenite_add_target(selenite_v51 DYN_SOL_USE_LUA51 lua/5.1)
selenite_add_target(selenite_v52 DYN_SOL_USE_LUA52 lua/5.2)
selenite_add_target(selenite_v53 DYN_SOL_USE_LUA53 lua/5.3)
selenite_add_target(selenite_v54 DYN_SOL_USE_LUA54 lua/5.4)
selenite_add_target(selenite_v55 DYN_SOL_USE_LUA55 lua/5.5)
selenite_add_target(selenite_vjit DYN_SOL_USE_LUAJIT lua/jit)
selenite_add_target(selenite_vluau DYN_SOL_USE_LUAU lua/luau)

include(CTest)
if(BUILD_TESTING AND NOT LUNAPACK_BUNDLED)
    add_subdirectory(tests)
endif()

if(SELENITE_BUILD_BENCHMARKS AND NOT LUNAPACK_BUNDLED)
    add_subdirectory(tools/bench)
endif()
