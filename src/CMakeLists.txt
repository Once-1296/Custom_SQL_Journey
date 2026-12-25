add_library(mapsql_core
    binder/binder.cpp
    binder/bound_expr.cpp
    binder/expression_binder.cpp
    binder/type_rules.cpp
    capi/mapsql.cpp
    capi/uri.cpp
    catalog/database.cpp
    client/connection.cpp
    client/remote.cpp
    common/arena.cpp
    common/crc32c.cpp
    common/crypto.cpp
    common/scram.cpp
    common/diagnostic.cpp
    common/float_text.cpp
    common/interner.cpp
    common/json.cpp
    common/source_text.cpp
    common/sql_text.cpp
    common/status.cpp
    common/utf8.cpp
    common/version.cpp
    engine/changes.cpp
    engine/interpreter.cpp
    engine/parameters.cpp
    engine/session.cpp
    execution/cast.cpp
    execution/executor.cpp
    execution/expression_executor.cpp
    execution/functions.cpp
    execution/vector.cpp
    layout/layout.cpp
    net/protocol.cpp
    net/socket.cpp
    parser/ast.cpp
    parser/lexer.cpp
    parser/parser.cpp
    parser/syntax_tree.cpp
    parser/token.cpp
    planner/logical_plan.cpp
    planner/optimizer.cpp
    server/server.cpp
    storage/buffer_pool.cpp
    storage/file.cpp
    storage/overflow.cpp
    storage/page_file.cpp
    storage/pager.cpp
    storage/record.cpp
    storage/slotted_page.cpp
    storage/value_codec.cpp
    table/column_page.cpp
    table/table_store.cpp
    types/datetime.cpp
    types/number.cpp
    types/type.cpp
    types/value.cpp
)
add_library(mapsql::core ALIAS mapsql_core)

# Internal headers are included relative to src/, e.g. #include "common/version.h".
target_include_directories(mapsql_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    # The public C API, mapsql.h.
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
)

target_compile_definitions(mapsql_core PRIVATE
    MAPSQL_VERSION_STRING="${MAPSQL_VERSION_STRING}"
)

mapsql_configure_target(mapsql_core)

# Secure random bytes come from the system: BCrypt on Windows (common/crypto.cpp).
# Sockets are Winsock on Windows; the server runs on a thread of its own.
if(WIN32)
    target_link_libraries(mapsql_core PRIVATE bcrypt ws2_32)
endif()
find_package(Threads REQUIRED)
target_link_libraries(mapsql_core PUBLIC Threads::Threads)
