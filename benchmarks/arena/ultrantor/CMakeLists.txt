cmake_minimum_required(VERSION 3.16)
project(bench_ultrantor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Drogon CONFIG REQUIRED)

add_executable(bench_ultrantor main.cpp)
target_include_directories(bench_ultrantor PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../deps/drogon-web/networking")
target_link_libraries(bench_ultrantor PRIVATE Drogon::Drogon)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bench_ultrantor PRIVATE $<$<CONFIG:Release>:-O3>)
endif()
