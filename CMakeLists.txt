cmake_minimum_required(VERSION 3.21)

project(MapSQL
    VERSION 3.0.0
    DESCRIPTION "A SQL database whose physical storage layout you map with JSON"
    HOMEPAGE_URL "https://github.com/Once-1296/Custom_SQL_Journey"
    LANGUAGES C CXX)

# Extract downloaded archives with the current time as timestamps (avoids stale rebuilds).
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

option(MAPSQL_BUILD_TESTS "Build the MapSQL test suites" ${PROJECT_IS_TOP_LEVEL})
option(MAPSQL_BUILD_CLI "Build the mapsql command-line shell and the mapsqld server" ${PROJECT_IS_TOP_LEVEL})
option(MAPSQL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(MAPSQL_BUILD_FUZZERS "Build the libFuzzer targets (Clang only)" OFF)
option(MAPSQL_OMIT_NETWORK "Build without the server, mapsql:// connections and their cryptography (an embedded-only library)" OFF)
option(MAPSQL_BENCH_RIVALS "Run DuckDB and PostgreSQL in mapsql_bench too (needs libduckdb and libpq)" OFF)
set(MAPSQL_SANITIZERS "" CACHE STRING "Sanitizers to build with, e.g. \"address;undefined\"")
set(MAPSQL_VERSION_SUFFIX "" CACHE STRING "Pre-release suffix of the version; empty for releases")

set(MAPSQL_VERSION_STRING "${PROJECT_VERSION}")
if(MAPSQL_VERSION_SUFFIX)
    string(APPEND MAPSQL_VERSION_STRING "-${MAPSQL_VERSION_SUFFIX}")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(MapsqlOptions)

add_subdirectory(src)

# The shell library is needed by the shell and by its tests.
if(MAPSQL_BUILD_CLI OR MAPSQL_BUILD_TESTS)
    add_subdirectory(tools/cli)
endif()
if(MAPSQL_BUILD_CLI AND NOT MAPSQL_OMIT_NETWORK)
    add_subdirectory(tools/server)
endif()

if(MAPSQL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# The language bindings (Part 7). Their tests and the examples need the test build.
option(MAPSQL_BUILD_BINDINGS "Build the language bindings whose tools are installed" ${PROJECT_IS_TOP_LEVEL})
if(MAPSQL_BUILD_BINDINGS)
    add_subdirectory(bindings/python)
    add_subdirectory(bindings/node)
    add_subdirectory(bindings/go)
    add_subdirectory(bindings/rust)
endif()
if(MAPSQL_BUILD_TESTS)
    add_subdirectory(examples)
endif()

if(MAPSQL_BUILD_FUZZERS)
    add_subdirectory(tests/fuzz)
endif()
