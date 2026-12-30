# The sources, compiled once: into mapsql_core, the static library the tools and tests link, and
# into mapsql, the shared library for C programs, which exports only the C API.
add_library(mapsql_objects OBJECT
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
    common/int128.cpp
    common/chacha20_poly1305.cpp
    common/crypto.cpp
    common/scram.cpp
    common/x25519.cpp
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
    engine/privileges.cpp
    engine/session.cpp
    execution/cast.cpp
    execution/executor.cpp
    execution/expression_executor.cpp
    execution/functions.cpp
    execution/vector.cpp
    index/btree.cpp
    index/hash_index.cpp
    index/key.cpp
    index/table_index.cpp
    layout/layout.cpp
    net/noise.cpp
    net/protocol.cpp
    net/secure_channel.cpp
    net/socket.cpp
    parser/ast.cpp
    parser/lexer.cpp
    parser/parser.cpp
    parser/syntax_tree.cpp
    parser/token.cpp
    planner/logical_plan.cpp
    planner/optimizer.cpp
    server/server.cpp
    server/server_connection.cpp
    storage/buffer_pool.cpp
    storage/file.cpp
    storage/overflow.cpp
    storage/page_file.cpp
    storage/page_store.cpp
    storage/pager.cpp
    storage/record.cpp
    storage/slotted_page.cpp
    storage/value_codec.cpp
    storage/wal.cpp
    table/column_page.cpp
    table/stored_field.cpp
    table/table_store.cpp
    types/datetime.cpp
    types/number.cpp
    types/type.cpp
    types/value.cpp
)
# Position-independent so they can go into the shared library; hidden so that only the functions
# marked MAPSQL_API (mapsql.h) leave it.
set_target_properties(mapsql_objects PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

# Internal headers are included relative to src/, e.g. #include "common/version.h".
target_include_directories(mapsql_objects PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    # The public C API, mapsql.h.
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
)

target_compile_definitions(mapsql_objects PRIVATE
    MAPSQL_VERSION_STRING="${MAPSQL_VERSION_STRING}"
    MAPSQL_BUILDING # mapsql.h: export the API from a DLL
)

mapsql_configure_target(mapsql_objects)

# MAPSQL_OMIT_NETWORK: an embedded-only library, without the server, the client for mapsql://
# URIs, the wire protocol and Noise's X25519 and ChaCha20-Poly1305. The C API keeps every
# function; those of the network answer MAPSQL_NOT_SUPPORTED.
if(MAPSQL_OMIT_NETWORK)
    get_target_property(mapsql_sources mapsql_objects SOURCES)
    list(REMOVE_ITEM mapsql_sources
        client/remote.cpp common/chacha20_poly1305.cpp common/x25519.cpp
        net/noise.cpp net/protocol.cpp net/secure_channel.cpp net/socket.cpp
        server/server.cpp server/server_connection.cpp)
    set_property(TARGET mapsql_objects PROPERTY SOURCES ${mapsql_sources})
    target_compile_definitions(mapsql_objects PUBLIC MAPSQL_OMIT_NETWORK)
endif()
# Each function and object in a section of its own, so that linking the shared library (and the
# programs) drops what nothing calls: the C API reaches less than the whole of src/.
if(NOT MSVC)
    target_compile_options(mapsql_objects PRIVATE -ffunction-sections -fdata-sections)
endif()

# Secure random bytes come from the system: BCrypt on Windows (common/crypto.cpp).
# Sockets are Winsock on Windows; the server runs on a thread of its own.
if(WIN32)
    target_link_libraries(mapsql_objects PUBLIC bcrypt ws2_32)
endif()
find_package(Threads REQUIRED)
target_link_libraries(mapsql_objects PUBLIC Threads::Threads)

add_library(mapsql_core STATIC)
target_link_libraries(mapsql_core PUBLIC mapsql_objects)
add_library(mapsql::core ALIAS mapsql_core)

add_library(mapsql_shared SHARED)
target_link_libraries(mapsql_shared PRIVATE mapsql_objects)
target_include_directories(mapsql_shared PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>)
# A C program using the DLL on Windows defines MAPSQL_DLL (mapsql.h); this passes it on.
target_compile_definitions(mapsql_shared INTERFACE $<$<PLATFORM_ID:Windows>:MAPSQL_DLL>)
set_target_properties(mapsql_shared PROPERTIES
    OUTPUT_NAME mapsql
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    # The C++ standard library comes along inside it.
    LINKER_LANGUAGE CXX)
# Visibility alone still lets the C++ standard library's template instances out; the linker keeps
# them in.
if(APPLE)
    target_link_options(mapsql_shared PRIVATE
        -Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.txt -Wl,-dead_strip)
elseif(UNIX)
    target_link_options(mapsql_shared PRIVATE
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.map -Wl,--gc-sections)
endif()
set_property(TARGET mapsql_shared APPEND PROPERTY LINK_DEPENDS
             ${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.map ${CMAKE_CURRENT_SOURCE_DIR}/capi/exports.txt)
add_library(mapsql::shared ALIAS mapsql_shared)
