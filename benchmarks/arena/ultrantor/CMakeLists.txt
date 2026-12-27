cmake_minimum_required(VERSION 3.16)
project(bench_ultrantor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# DrogonTargets.cmake references UUID_lib / ZSTD_lib without shipping FindUUID/FindZSTD modules.
find_library(UUID_SYSTEM_LIB NAMES uuid REQUIRED)
find_library(ZSTD_SYSTEM_LIB NAMES zstd REQUIRED)
if(NOT TARGET UUID_lib)
    add_library(UUID_lib UNKNOWN IMPORTED)
    set_target_properties(UUID_lib PROPERTIES IMPORTED_LOCATION "${UUID_SYSTEM_LIB}")
endif()
if(NOT TARGET ZSTD_lib)
    add_library(ZSTD_lib UNKNOWN IMPORTED)
    set_target_properties(ZSTD_lib PROPERTIES IMPORTED_LOCATION "${ZSTD_SYSTEM_LIB}")
endif()

find_package(Drogon CONFIG REQUIRED)

add_executable(bench_ultrantor main.cpp)
target_include_directories(bench_ultrantor PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../deps/drogon-web/networking")
target_link_libraries(bench_ultrantor PRIVATE Drogon::Drogon)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bench_ultrantor PRIVATE $<$<CONFIG:Release>:-O3>)
    # drogon-web leaves dead refs to ORM (HealthCheck::makeDbChecker) and HTTP/3
    # (HttpClientImpl::sendRequestInLoop) when built with BUILD_ORM=OFF / HTTP3=OFF.
    target_link_options(bench_ultrantor PRIVATE -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-in-object-files)
endif()
