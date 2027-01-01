cmake_minimum_required(VERSION 3.16)
project(ultrantor_arena_bench LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Path to the ultrantor source directory. Override with -DULTRANTOR_DIR=/path/to/ultrantor
set(ULTRANTOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../ultrantor" CACHE PATH "Path to ultrantor source tree")

if(NOT EXISTS "${ULTRANTOR_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "ultrantor CMakeLists.txt not found at: ${ULTRANTOR_DIR}. Pass -DULTRANTOR_DIR=...")
endif()

add_subdirectory("${ULTRANTOR_DIR}" "${CMAKE_BINARY_DIR}/ultrantor_build")

add_executable(ultrantor_bench main.cpp)
target_link_libraries(ultrantor_bench PRIVATE ultrantor::ultrantor)
