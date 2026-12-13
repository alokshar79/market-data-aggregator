cmake_minimum_required(VERSION 3.21)
project(market_data_aggregator VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MDA_BUILD_TESTS "Build unit and integration tests" ON)
set(MDA_SANITIZER "" CACHE STRING "Sanitizer build: '', 'address' (ASan+UBSan) or 'thread' (TSan)")
set_property(CACHE MDA_SANITIZER PROPERTY STRINGS "" address thread)

find_package(Threads REQUIRED)

# Warnings as errors for our own targets only (not for third-party code such as GoogleTest).
add_library(mda_warnings INTERFACE)
target_compile_options(mda_warnings INTERFACE -Wall -Wextra -Wpedantic -Werror)

include(cmake/Sanitizers.cmake)
include(cmake/ToolchainChecks.cmake)

add_subdirectory(src)
add_subdirectory(apps)

if(MDA_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
