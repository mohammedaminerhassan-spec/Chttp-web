cmake_minimum_required(VERSION 3.16)
project(chttp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Linux-only framework (epoll/io_uring). Default to Release so a bare
# `cmake -S . -B build` never accidentally produces an unoptimized binary.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(CHTTP_MAX_PERFORMANCE "Reserve more reactor storage and worker caches for high concurrency" OFF)
option(CHTTP_NETWORK_ONLY "Only build the TCP/UDP reactor and its tests" OFF)
option(CHTTP_ENABLE_HTTP3 "Enable the OpenSSL QUIC and nghttp3 client" OFF)
option(CHTTP_ENABLE_TLS "Enable OpenSSL TLS 1.3 + ALPN support" ON)
option(CHTTP_ENABLE_URING "Enable optional io_uring backend on Linux" ON)
option(CHTTP_ENABLE_HTTP2_CLIENT "Enable HTTP/2 client over TLS (ALPN h2)" ON)
option(CHTTP_ENABLE_SECURITY "Enable SipHash-2-4, lock-free TokenBucketLimiter, and IpConnLimiter" ON)
option(CHTTP_ENABLE_WS_PUBSUB "Enable WebSocket TopicTree hierarchical pub/sub" ON)
option(CHTTP_ENABLE_HTTP_UTILS "Enable URL codec, Cookie parser/builder, and Multipart parser" ON)
option(CHTTP_ENABLE_JSON_EXTRA "Enable extra zero-allocation JsonWriter helpers" ON)
option(CHTTP_ENABLE_COMPRESSION "Enable optional gzip HTTP compression (requires zlib)" OFF)
option(CHTTP_BUILD_TESTS "Build unit and integration tests" ON)
option(CHTTP_BUILD_BENCHMARKS "Build microbenchmarks" ON)
option(CHTTP_NATIVE_ARCH "Optimize for host CPU (x86-64-v3 baseline + native tuning)" ON)
option(CHTTP_ENABLE_LTO "Enable Link-Time Optimization in Release builds" ON)
option(CHTTP_MINIMAL_RAM "Minimize static binary size & idle RSS (-fno-exceptions, no unwind tables, strip)" OFF)
option(CHTTP_ENABLE_PGO "Build with -fprofile-use (set CHTTP_PGO_DIR to the .gcda dir from an instrumented run)" OFF)
set(CHTTP_PGO_DIR "" CACHE PATH "Directory containing .gcda profile data for -fprofile-use")

# Architecture flags: on x86-64 use the portable x86-64-v3 baseline (AVX2/BMI2,
# covers every explicit SIMD path in this codebase) with native tuning.
# -march=native additionally spams GCC ≥15 with '-mavx10.1 is aliased to 512
# bit' warnings on AVX10 hosts and bakes in a non-portable ISA.
# On ARM64 (Oracle Ampere A1 etc.) build for the host: -march=native.
set(CHTTP_ARCH_FLAGS "")
if(CHTTP_NATIVE_ARCH AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64|i[3-6]86")
        set(CHTTP_ARCH_FLAGS -march=x86-64-v3 -mtune=native)
    else()
        set(CHTTP_ARCH_FLAGS -march=native)
    endif()
endif()
set(CHTTP_ARCH_FLAGS_RELEASE "")
foreach(_f IN LISTS CHTTP_ARCH_FLAGS)
    list(APPEND CHTTP_ARCH_FLAGS_RELEASE "$<$<CONFIG:Release>:${_f}>")
endforeach()

# GCC: -flto=auto parallelizes LTRANS jobs (no more serial-compilation note).
# Clang has no =auto jobserver mode; plain -flto there.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CHTTP_LTO_FLAG -flto=auto)
else()
    set(CHTTP_LTO_FLAG -flto)
endif()

find_package(Threads REQUIRED)
set(CHTTP_NET_SOURCES src/core/socket.cpp src/core/udp_socket.cpp src/core/event_loop.cpp)
# The standalone target has no HTTP, JSON, TLS or liburing dependencies.
add_library(chttp_net STATIC EXCLUDE_FROM_ALL ${CHTTP_NET_SOURCES})
add_library(chttp::net ALIAS chttp_net)
target_include_directories(chttp_net PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(chttp_net PUBLIC cxx_std_20)
if(CHTTP_MAX_PERFORMANCE)
    target_compile_definitions(chttp_net PUBLIC CHTTP_MAX_PERFORMANCE=1)
endif()
target_link_libraries(chttp_net PUBLIC Threads::Threads)
target_compile_options(chttp_net PUBLIC ${CHTTP_ARCH_FLAGS_RELEASE})
if(CHTTP_BUILD_TESTS)
    enable_testing()
    add_executable(chttp_net_tests tests/test_net.cpp)
    target_link_libraries(chttp_net_tests PRIVATE chttp::net)
    add_test(NAME network COMMAND chttp_net_tests)
endif()
if(CHTTP_NETWORK_ONLY)
    set_target_properties(chttp_net PROPERTIES EXCLUDE_FROM_ALL FALSE)
    return()
endif()

# ============================================================================
# simdjson (vendored singleheader)
# ============================================================================
add_library(chttp_simdjson STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/simdjson/simdjson.cpp"
)
target_include_directories(chttp_simdjson PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/simdjson"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp_simdjson PRIVATE -O3 ${CHTTP_ARCH_FLAGS_RELEASE} $<$<CONFIG:Release>:-ffunction-sections -fdata-sections>)
endif()

# ============================================================================
# yyjson (vendored C library for ultra-fast small-DOM parsing & serialization)
# ============================================================================
add_library(chttp_yyjson STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson/yyjson.c"
)
target_include_directories(chttp_yyjson PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson"
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp_yyjson PRIVATE -O3 ${CHTTP_ARCH_FLAGS_RELEASE} $<$<CONFIG:Release>:-ffunction-sections -fdata-sections>)
endif()

# ============================================================================
# Chttp Core Library
# ============================================================================
add_library(chttp STATIC
    ${CHTTP_NET_SOURCES}
    src/tls/tls_context.cpp
    src/http/http1_parser.cpp
    src/http/http2_codec.cpp
    src/http/http2_session.cpp
    src/http/router.cpp
    src/http/http_server.cpp
    src/http/http_client.cpp
    src/http/async_client.cpp
    src/ws/websocket.cpp
    src/ws/ws_client.cpp
)

# Runtime-dispatched AVX-512 kernels (Linux x86-64 only): compiled in their
# own TU with -mavx512f -mavx512bw and gated behind cpu_has_avx512() at runtime,
# so the rest of the library stays portable at x86-64-v3 while Xeon / Zen 4+
# servers automatically get 64-byte vectors for large scans and WS unmasking.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_sources(chttp PRIVATE src/core/simd512.cpp)
    if(CHTTP_ZIG)
        set_source_files_properties(src/core/simd512.cpp PROPERTIES COMPILE_OPTIONS "-mcpu=x86_64_v4")
    else()
        set_source_files_properties(src/core/simd512.cpp PROPERTIES
            COMPILE_OPTIONS "-mavx512f;-mavx512bw")
    endif()
    target_compile_definitions(chttp PUBLIC CHTTP_HAS_AVX512_DISPATCH=1)
endif()

# Worker storage is declared in a public header. Consumers need the same layout.
if(CHTTP_MAX_PERFORMANCE)
    target_compile_definitions(chttp PUBLIC CHTTP_MAX_PERFORMANCE=1)
    message(STATUS "Chttp profile: performance")
else()
    message(STATUS "Chttp profile: balanced")
endif()
target_include_directories(chttp PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# LTO in Release: cross-TU inlining (parser/router/builder) for consumers that
# link chttp. The arena bench CMake also passes -flto (duplicates are harmless).
if(CHTTP_ENABLE_LTO AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PRIVATE $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    target_link_options(chttp INTERFACE $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    target_compile_options(chttp_simdjson PRIVATE $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(chttp_yyjson PRIVATE $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    endif()
endif()

# Let the linker garbage-collect unreferenced sections (the -ffunction-sections
# compile flags are useless without this): shrinks binary + touched text pages.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(chttp PUBLIC $<$<CONFIG:Release>:-Wl,--gc-sections>)
endif()

target_link_libraries(chttp PUBLIC chttp_simdjson chttp_yyjson)

# GCC 14/15 false-positive -Wstringop-overflow in Http1Builder::write_raw's
# word-copy loop (bounds are proven by the pos_+n>cap_ entry check; the
# analyzer cannot track pos_ across inlined build_response). The in-header
# pragma does not survive LTO, so silence it at compile + link (LTO phase).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(chttp PUBLIC -Wno-stringop-overflow)
    target_link_options(chttp PUBLIC -Wno-stringop-overflow)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PRIVATE
        -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3 -fno-rtti -ffunction-sections -fdata-sections -fstack-protector-strong -D_FORTIFY_SOURCE=3>
    )
    if(CHTTP_MINIMAL_RAM)
        target_compile_options(chttp PRIVATE
            $<$<CONFIG:Release>:-fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables>
        )
        target_compile_options(chttp_simdjson PRIVATE
            $<$<CONFIG:Release>:-fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables>
        )
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(chttp_yyjson PRIVATE
                $<$<CONFIG:Release>:-fno-asynchronous-unwind-tables -fno-unwind-tables>
            )
        endif()
    endif()
    # PUBLIC (not PRIVATE): hot inline code lives in headers (builder, JSON
    # writer, SIMD helpers) and is compiled into consumer TUs — they need the
    # same ISA baseline to reach the AVX2/NEON paths.
    if(CHTTP_NATIVE_ARCH)
        target_compile_options(chttp PUBLIC ${CHTTP_ARCH_FLAGS_RELEASE})
    endif()
    if(CHTTP_ENABLE_PGO)
        if(NOT CHTTP_PGO_DIR)
            message(WARNING "CHTTP_ENABLE_PGO=ON but CHTTP_PGO_DIR is empty — run an instrumented build first (-fprofile-generate), collect .gcda, then set it")
        else()
            target_compile_options(chttp PRIVATE $<$<CONFIG:Release>:-fprofile-use=${CHTTP_PGO_DIR} -fprofile-correction>)
        endif()
    endif()
endif()

target_link_libraries(chttp PUBLIC Threads::Threads)
# Optional io_uring backend (Linux): batched recv across connections.
# Missing liburing (or kernel without io_uring) falls back to epoll.
# Prefer the static archive: consumers may link fully static binaries
# (the arena bench does), where a shared liburing.so cannot be used.
if(CHTTP_ENABLE_URING)
    set(_chttp_uring_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a;.so")
    find_library(CHTTP_URING_LIBRARY NAMES uring)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_chttp_uring_suffixes})
    find_path(CHTTP_URING_INCLUDE_DIR liburing.h)
    if(CHTTP_URING_LIBRARY AND CHTTP_URING_INCLUDE_DIR)
        target_include_directories(chttp SYSTEM PUBLIC ${CHTTP_URING_INCLUDE_DIR})
        message(STATUS "Chttp: liburing found (${CHTTP_URING_LIBRARY}) — io_uring backend enabled")
        target_link_libraries(chttp PUBLIC ${CHTTP_URING_LIBRARY})
        target_compile_definitions(chttp PUBLIC CHTTP_HAS_LIBURING=1)
    else()
        message(STATUS "Chttp: liburing not found — epoll backend only")
    endif()
else()
    message(STATUS "Chttp: io_uring backend disabled (CHTTP_ENABLE_URING=OFF)")
endif()

if(CHTTP_ENABLE_HTTP3)
    if(NOT CHTTP_ENABLE_TLS)
        message(FATAL_ERROR "CHTTP_ENABLE_HTTP3 requires TLS")
    endif()
    find_package(OpenSSL 3.5 REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NGHTTP3 REQUIRED IMPORTED_TARGET libnghttp3>=1.6)
    target_sources(chttp PRIVATE src/http/http3_client.cpp src/http/http3_server.cpp)
    target_link_libraries(chttp PUBLIC PkgConfig::NGHTTP3)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_HTTP3=1)
endif()

if(CHTTP_ENABLE_HTTP2_CLIENT)
    target_sources(chttp PRIVATE src/http/http2_client.cpp)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_HTTP2_CLIENT=1)
    message(STATUS "Chttp: HTTP/2 client enabled")
endif()

if(CHTTP_ENABLE_TLS)
    find_package(OpenSSL QUIET)
    if(OpenSSL_FOUND)
        message(STATUS "Chttp: OpenSSL found (${OPENSSL_VERSION}) — TLS 1.3 + ALPN enabled")
        target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_TLS=1)
        target_link_libraries(chttp PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    else()
        message(STATUS "Chttp: OpenSSL not found — building without TLS")
    endif()
endif()

# Modular feature toggles (each header is zero-overhead when OFF)
if(CHTTP_ENABLE_SECURITY)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_SECURITY=1)
    message(STATUS "Chttp: Security module enabled (SipHash, RateLimiter, IpConnLimiter)")
endif()
if(CHTTP_ENABLE_WS_PUBSUB)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_WS_PUBSUB=1)
    message(STATUS "Chttp: WebSocket TopicTree pub/sub enabled")
endif()
if(CHTTP_ENABLE_HTTP_UTILS)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_HTTP_UTILS=1)
    message(STATUS "Chttp: HTTP utils enabled (URL codec, Cookies, Multipart)")
endif()
if(CHTTP_ENABLE_JSON_EXTRA)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_JSON_EXTRA=1)
    message(STATUS "Chttp: Extra JSON zero-alloc helpers enabled")
endif()
if(CHTTP_ENABLE_COMPRESSION)
    find_package(ZLIB REQUIRED)
    target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_COMPRESSION=1)
    target_link_libraries(chttp PUBLIC ZLIB::ZLIB)
    message(STATUS "Chttp: gzip compression enabled (zlib ${ZLIB_VERSION_STRING})")
endif()

# ============================================================================
# Tests & Benchmarks
# ============================================================================
if(CHTTP_BUILD_TESTS)
    add_executable(chttp_tests tests/test_all.cpp)
    target_link_libraries(chttp_tests PRIVATE chttp)
    add_test(NAME framework COMMAND chttp_tests)
    add_executable(chttp_stream_bench EXCLUDE_FROM_ALL benchmarks/stream_client.cpp)
    target_link_libraries(chttp_stream_bench PRIVATE chttp)
    add_executable(chttp_stream_tests tests/test_stream.cpp)
    target_link_libraries(chttp_stream_tests PRIVATE chttp)
    add_test(NAME stream COMMAND chttp_stream_tests)
    add_executable(chttp_ext_tests tests/test_extensions.cpp)
    target_link_libraries(chttp_ext_tests PRIVATE chttp)
    add_test(NAME extensions COMMAND chttp_ext_tests)
    if(CHTTP_ENABLE_HTTP3)
        add_executable(chttp_h3_test tests/test_http3.cpp)
        target_link_libraries(chttp_h3_test PRIVATE chttp)
    endif()
    set_tests_properties(stream PROPERTIES TIMEOUT 30)
endif()

if(CHTTP_BUILD_BENCHMARKS)
    add_executable(chttp_bench benchmarks/bench_all.cpp)
    target_link_libraries(chttp_bench PRIVATE chttp)
endif()
