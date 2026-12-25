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

add_executable(mapsql_unit_tests
    unit/binder/expression_golden_test.cpp
    unit/catalog/database_test.cpp
    unit/common/arena_test.cpp
    unit/common/casting_test.cpp
    unit/common/checked_math_test.cpp
    unit/common/crc32c_test.cpp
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
    unit/common/version_test.cpp
    unit/engine/session_test.cpp
    unit/execution/expression_executor_test.cpp
    unit/layout/layout_docs_test.cpp
    unit/layout/layout_test.cpp
    unit/parser/ast_test.cpp
    unit/parser/lexer_golden_test.cpp
    unit/parser/lexer_test.cpp
    unit/parser/parser_golden_test.cpp
    unit/parser/parser_test.cpp
    unit/parser/syntax_tree_test.cpp
    unit/parser/token_test.cpp
    unit/shell/shell_test.cpp
    unit/sql/sql_logic_test.cpp
    unit/storage/buffer_pool_test.cpp
    unit/storage/file_test.cpp
    unit/storage/overflow_test.cpp
    unit/storage/pager_test.cpp
    unit/storage/record_test.cpp
    unit/storage/slotted_page_test.cpp
    unit/table/column_page_test.cpp
    unit/table/table_store_test.cpp
    unit/types/datetime_test.cpp
    unit/types/number_test.cpp
    unit/types/type_test.cpp
    unit/types/value_test.cpp
)
# Shared test helpers are included as "support/...".
target_include_directories(mapsql_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# Some tests read files from the repository, such as the spec in docs/.
target_compile_definitions(mapsql_unit_tests PRIVATE MAPSQL_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_link_libraries(mapsql_unit_tests PRIVATE mapsql::core mapsql_shell GTest::gtest_main)
mapsql_configure_target(mapsql_unit_tests)
# Discover tests when CTest runs, so a case added to tests/lexer/ shows up without a rebuild.
gtest_discover_tests(mapsql_unit_tests DISCOVERY_MODE PRE_TEST)
