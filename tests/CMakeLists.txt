include(FetchContent)

# GoogleTest is built from source so it gets the same no-RTTI setting as MapSQL.
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE) # match MSVC's default /MD runtime
FetchContent_MakeAvailable(googletest)

foreach(gtest_target IN ITEMS gtest gtest_main gmock gmock_main)
    mapsql_disable_rtti(${gtest_target})
    # GoogleTest's own sources are third-party code: any warning in the build log should be ours.
    if(MSVC)
        target_compile_options(${gtest_target} PRIVATE /w)
    else()
        target_compile_options(${gtest_target} PRIVATE -w)
    endif()
    # Treat GoogleTest's headers as system headers so MapSQL's strict warnings skip them.
    get_target_property(gtest_includes ${gtest_target} INTERFACE_INCLUDE_DIRECTORIES)
    set_target_properties(${gtest_target} PROPERTIES
        INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${gtest_includes}")
endforeach()

include(GoogleTest)

# SQLite, the reference the differential tests compare MapSQL with. Only the test binary links it:
# the core library stays free of dependencies. It is the official amalgamation, built as C with
# its own defaults (no warnings: third-party code), optimized with GCC and Clang so long campaigns
# run fast. (MSVC's Debug flags include /RTC1, which /O2 can't be combined with.)
enable_language(C)
FetchContent_Declare(sqlite
    URL https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip
    URL_HASH SHA256=c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782
)
FetchContent_MakeAvailable(sqlite)
add_library(mapsql_test_sqlite STATIC ${sqlite_SOURCE_DIR}/sqlite3.c)
target_include_directories(mapsql_test_sqlite SYSTEM PUBLIC ${sqlite_SOURCE_DIR})
target_compile_definitions(mapsql_test_sqlite PRIVATE
    SQLITE_THREADSAFE=0 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DEFAULT_MEMSTATUS=0)
if(MSVC)
    target_compile_options(mapsql_test_sqlite PRIVATE /w)
else()
    target_compile_options(mapsql_test_sqlite PRIVATE -w -O2)
    find_library(MATH_LIBRARY m)
    if(MATH_LIBRARY)
        target_link_libraries(mapsql_test_sqlite PUBLIC ${MATH_LIBRARY})
    endif()
endif()

add_executable(mapsql_unit_tests
    unit/binder/expression_golden_test.cpp
    unit/catalog/database_test.cpp
    unit/cpp/wrapper_test.cpp
    unit/common/arena_test.cpp
    unit/common/casting_test.cpp
    unit/common/checked_math_test.cpp
    unit/common/int128_test.cpp
    unit/common/crc32c_test.cpp
    unit/common/chacha20_poly1305_test.cpp
    unit/common/crypto_test.cpp
    unit/common/function_ref_test.cpp
    unit/common/scram_test.cpp
    unit/common/diagnostic_test.cpp
    unit/common/float_text_test.cpp
    unit/common/endian_test.cpp
    unit/common/interner_test.cpp
    unit/common/json_test.cpp
    unit/common/source_text_test.cpp
    unit/common/sql_text_test.cpp
    unit/common/status_test.cpp
    unit/common/strong_id_test.cpp
    unit/common/utf8_test.cpp
    unit/common/x25519_test.cpp
    unit/common/version_test.cpp
    unit/differential/sqlite_differential_test.cpp
    unit/engine/crash_recovery_test.cpp
    unit/engine/format_compat_test.cpp
    unit/engine/parallel_scan_test.cpp
    unit/engine/parameters_test.cpp
    unit/engine/plan_cache_test.cpp
    unit/engine/totals_test.cpp
    unit/engine/batch_test.cpp
    unit/engine/vacuum_test.cpp
    unit/engine/privilege_matrix_test.cpp
    unit/engine/session_test.cpp
    unit/engine/statement_limit_test.cpp
    unit/execution/expression_executor_test.cpp
    unit/execution/vector_test.cpp
    unit/index/btree_test.cpp
    unit/index/hash_index_test.cpp
    unit/index/index_equivalence_test.cpp
    unit/index/key_test.cpp
    unit/layout/layout_docs_test.cpp
    unit/layout/layout_test.cpp
    unit/net/noise_test.cpp
    unit/net/protocol_test.cpp
    unit/net/secure_channel_test.cpp
    unit/parser/ast_test.cpp
    unit/parser/lexer_golden_test.cpp
    unit/parser/lexer_test.cpp
    unit/parser/parser_golden_test.cpp
    unit/parser/parser_test.cpp
    unit/parser/syntax_tree_test.cpp
    unit/parser/token_test.cpp
    unit/server/server_test.cpp
    unit/shell/shell_test.cpp
    unit/sql/sql_logic_test.cpp
    unit/storage/buffer_pool_test.cpp
    unit/storage/file_test.cpp
    unit/storage/overflow_test.cpp
    unit/storage/page_table_test.cpp
    unit/storage/pager_test.cpp
    unit/storage/record_test.cpp
    unit/storage/slotted_page_test.cpp
    unit/storage/wal_test.cpp
    unit/table/column_page_test.cpp
    unit/table/table_store_test.cpp
    unit/types/datetime_test.cpp
    unit/types/number_test.cpp
    unit/types/type_test.cpp
    unit/types/value_test.cpp
)
# Without the network (MAPSQL_OMIT_NETWORK), its tests go; the C API's suite runs embedded only.
set(mapsql_capi_modes embedded server)
if(MAPSQL_OMIT_NETWORK)
    get_target_property(mapsql_test_sources mapsql_unit_tests SOURCES)
    list(REMOVE_ITEM mapsql_test_sources
        unit/common/chacha20_poly1305_test.cpp unit/common/x25519_test.cpp
        unit/net/noise_test.cpp unit/net/protocol_test.cpp unit/net/secure_channel_test.cpp
        unit/server/server_test.cpp)
    set_property(TARGET mapsql_unit_tests PROPERTY SOURCES ${mapsql_test_sources})
    set(mapsql_capi_modes embedded)
endif()
# Shared test helpers are included as "support/...".
target_include_directories(mapsql_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# Some tests read files from the repository, such as the spec in docs/.
target_compile_definitions(mapsql_unit_tests PRIVATE MAPSQL_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_link_libraries(mapsql_unit_tests PRIVATE mapsql::core mapsql_shell mapsql_test_sqlite
                      GTest::gtest_main)
mapsql_configure_target(mapsql_unit_tests)
# Discover tests when CTest runs, so a case added to tests/lexer/ shows up without a rebuild.
gtest_discover_tests(mapsql_unit_tests DISCOVERY_MODE PRE_TEST)

# The C API's tests, in C: the same suite against an embedded database and against a server.
# The master benchmark (docs/results/benchmarks.md): MapSQL in each layout against SQLite.
add_executable(mapsql_bench bench/bench.cpp)
target_link_libraries(mapsql_bench PRIVATE mapsql::core mapsql_test_sqlite)
mapsql_configure_target(mapsql_bench)
# The profiling driver: one workload in a loop, for perf and Cachegrind (tools/perf).
add_executable(mapsql_profile bench/profile.cpp)
target_link_libraries(mapsql_profile PRIVATE mapsql::core mapsql_test_sqlite)
mapsql_configure_target(mapsql_profile)
# The real-data benchmark's driver (tools/perf/realdata): one engine loads a dataset or runs a
# query.
add_executable(mapsql_realbench bench/real_bench.cpp)
target_link_libraries(mapsql_realbench PRIVATE mapsql::core mapsql_test_sqlite)
mapsql_configure_target(mapsql_realbench)
# The heavier rivals, for local runs only: DuckDB from the system's package (libduckdb and
# duckdb.h) and PostgreSQL through libpq, whose server tools (initdb, pg_ctl) must be on PATH.
if(MAPSQL_BENCH_RIVALS)
    find_library(MAPSQL_DUCKDB_LIBRARY duckdb REQUIRED)
    find_path(MAPSQL_DUCKDB_INCLUDE duckdb.h REQUIRED)
    find_package(PostgreSQL REQUIRED)
    foreach(target IN ITEMS mapsql_bench mapsql_realbench)
        target_include_directories(${target} SYSTEM PRIVATE ${MAPSQL_DUCKDB_INCLUDE})
        target_link_libraries(${target} PRIVATE ${MAPSQL_DUCKDB_LIBRARY} PostgreSQL::PostgreSQL)
        target_compile_definitions(${target} PRIVATE MAPSQL_BENCH_DUCKDB MAPSQL_BENCH_POSTGRES)
    endforeach()
endif()
# And through the server: what group commit and Batch messages buy (Part 13). Its SQLite
# reference writes from several threads, each with a connection of its own, so it gets a build
# of SQLite that allows that (the tests' build has no locking between threads).
find_package(Threads REQUIRED)
add_library(mapsql_bench_sqlite STATIC ${sqlite_SOURCE_DIR}/sqlite3.c)
target_include_directories(mapsql_bench_sqlite SYSTEM PUBLIC ${sqlite_SOURCE_DIR})
target_compile_definitions(mapsql_bench_sqlite PRIVATE
    SQLITE_THREADSAFE=2 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DEFAULT_MEMSTATUS=0)
if(MSVC)
    target_compile_options(mapsql_bench_sqlite PRIVATE /w)
else()
    target_compile_options(mapsql_bench_sqlite PRIVATE -w -O2)
    target_link_libraries(mapsql_bench_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    find_library(MATH_LIBRARY m)
    if(MATH_LIBRARY)
        target_link_libraries(mapsql_bench_sqlite PUBLIC ${MATH_LIBRARY})
    endif()
endif()
if(NOT MAPSQL_OMIT_NETWORK)
    add_executable(mapsql_server_bench bench/server_bench.cpp)
    target_link_libraries(mapsql_server_bench PRIVATE mapsql::core mapsql_bench_sqlite)
    mapsql_configure_target(mapsql_server_bench)
endif()

add_executable(mapsql_capi_test capi/capi_test.c)
set_target_properties(mapsql_capi_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON
                                                  LINKER_LANGUAGE CXX)
target_link_libraries(mapsql_capi_test PRIVATE mapsql::core)
mapsql_configure_target(mapsql_capi_test)
foreach(mode IN LISTS mapsql_capi_modes)
    add_test(NAME CapiTest.${mode}
             COMMAND mapsql_capi_test ${mode} ${CMAKE_CURRENT_BINARY_DIR})
endforeach()

# And against the shared library, which shows it exports the whole API.
add_executable(mapsql_capi_shared_test capi/capi_test.c)
set_target_properties(mapsql_capi_shared_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(mapsql_capi_shared_test PRIVATE mapsql::shared)
mapsql_configure_target(mapsql_capi_shared_test)
if(WIN32)
    add_custom_command(TARGET mapsql_capi_shared_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:mapsql_capi_shared_test>
                $<TARGET_FILE_DIR:mapsql_capi_shared_test>
        COMMAND_EXPAND_LISTS)
endif()
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/shared_test)
foreach(mode IN LISTS mapsql_capi_modes)
    add_test(NAME CapiSharedTest.${mode}
             COMMAND mapsql_capi_shared_test ${mode} ${CMAKE_CURRENT_BINARY_DIR}/shared_test)
endforeach()

# The amalgamation (tools/amalgamate), checked by running the C API's suite against it too, so it
# keeps building as the sources change. Needs Python 3; skipped without it.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    set(amalgamation_dir ${CMAKE_BINARY_DIR}/amalgamation)
    file(GLOB_RECURSE amalgamation_inputs CONFIGURE_DEPENDS
         ${PROJECT_SOURCE_DIR}/src/*.h ${PROJECT_SOURCE_DIR}/src/*.cpp
         ${PROJECT_SOURCE_DIR}/src/*.def ${PROJECT_SOURCE_DIR}/include/*.h)
    add_custom_command(
        OUTPUT ${amalgamation_dir}/mapsql.cpp ${amalgamation_dir}/mapsql.h
        COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/amalgamate/amalgamate.py
                ${PROJECT_SOURCE_DIR} ${amalgamation_dir}
        DEPENDS ${PROJECT_SOURCE_DIR}/tools/amalgamate/amalgamate.py
                ${PROJECT_SOURCE_DIR}/src/CMakeLists.txt ${amalgamation_inputs}
        COMMENT "Building the amalgamation")
    add_library(mapsql_amalgamation STATIC ${amalgamation_dir}/mapsql.cpp)
    target_include_directories(mapsql_amalgamation PUBLIC ${amalgamation_dir})
    target_compile_features(mapsql_amalgamation PUBLIC cxx_std_20)
    find_package(Threads REQUIRED)
    target_link_libraries(mapsql_amalgamation PUBLIC Threads::Threads)
    if(WIN32)
        target_link_libraries(mapsql_amalgamation PUBLIC bcrypt ws2_32)
    endif()
    if(MSVC)
        target_compile_options(mapsql_amalgamation PRIVATE /bigobj)
    endif()
    mapsql_configure_target(mapsql_amalgamation)

    add_executable(mapsql_capi_amalgamation_test capi/capi_test.c)
    set_target_properties(mapsql_capi_amalgamation_test PROPERTIES
        C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
    target_link_libraries(mapsql_capi_amalgamation_test PRIVATE mapsql_amalgamation)
    mapsql_configure_target(mapsql_capi_amalgamation_test)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/amalgamation_test)
    foreach(mode IN ITEMS embedded server)
        add_test(NAME CapiAmalgamationTest.${mode}
                 COMMAND mapsql_capi_amalgamation_test ${mode}
                         ${CMAKE_CURRENT_BINARY_DIR}/amalgamation_test)
    endforeach()
endif()
