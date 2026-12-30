cmake_minimum_required(VERSION 3.16)
project(bench_seastar LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Seastar REQUIRED)

add_executable(bench_seastar main.cc)
target_link_libraries(bench_seastar PRIVATE Seastar::seastar)
target_compile_options(bench_seastar PRIVATE -O3 -DNDEBUG)
