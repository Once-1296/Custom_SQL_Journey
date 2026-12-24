add_library(mapsql_core
    common/arena.cpp
    common/diagnostic.cpp
    common/interner.cpp
    common/source_text.cpp
    common/status.cpp
    common/utf8.cpp
    common/version.cpp
    parser/ast.cpp
    parser/lexer.cpp
    parser/parser.cpp
    parser/syntax_tree.cpp
    parser/token.cpp
)
add_library(mapsql::core ALIAS mapsql_core)

# Internal headers are included relative to src/, e.g. #include "common/version.h".
target_include_directories(mapsql_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)

target_compile_definitions(mapsql_core PRIVATE
    MAPSQL_VERSION_STRING="${MAPSQL_VERSION_STRING}"
)

mapsql_configure_target(mapsql_core)
