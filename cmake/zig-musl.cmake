# Linux x86-64-v3 static toolchain for Zig 0.14.0. Use a fresh build tree.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
find_program(CHTTP_ZIG zig REQUIRED)
set(CMAKE_C_COMPILER "${CHTTP_ZIG}" cc -target x86_64-linux-musl)
set(CMAKE_CXX_COMPILER "${CHTTP_ZIG}" c++ -target x86_64-linux-musl)
find_program(CHTTP_AR NAMES llvm-ar-19 llvm-ar REQUIRED)
find_program(CHTTP_RANLIB NAMES llvm-ranlib-19 llvm-ranlib REQUIRED)
set(CMAKE_AR "${CHTTP_AR}")
set(CMAKE_RANLIB "${CHTTP_RANLIB}")
set(CMAKE_C_FLAGS_INIT "-mcpu=x86_64_v3")
# Zig 0.14's Clang 19 requires EVEX512 even on target-attributed simdjson
# Ice Lake functions. Retain AVX2, with the same setting in consumer TUs.
set(CMAKE_CXX_FLAGS_INIT "-mcpu=x86_64_v3 -DSIMDJSON_IMPLEMENTATION_ICELAKE=0")
# Zig's driver does not forward GNU ld --dependency-file. Leave link
# dependencies to CMake while keeping normal compiler depfiles enabled.
set(CMAKE_LINK_DEPENDS_USE_LINKER FALSE)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
set(CHTTP_STATIC_MUSL ON CACHE BOOL "Static musl")
set(CHTTP_NATIVE_ARCH OFF CACHE BOOL "Use the explicit Zig CPU baseline")
# Do not search host glibc for optional target libraries.
set(CHTTP_ENABLE_URING OFF CACHE BOOL "Target has liburing")
set(CHTTP_ENABLE_TLS OFF CACHE BOOL "Target has OpenSSL")
set(CHTTP_MINIMAL_RAM ON CACHE BOOL "Drop unused unwind metadata")
