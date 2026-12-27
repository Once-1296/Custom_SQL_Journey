# The shop example in every language, each run in embedded and server mode and checked against
# expected.txt by tools/examples/run_example.py (examples/README.md).

find_package(Python3 COMPONENTS Interpreter)
if(NOT Python3_FOUND OR NOT TARGET mapsqld)
    message(STATUS "Examples: skipped (they need Python 3 and mapsqld)")
    return()
endif()

set(MAPSQL_EXAMPLES_DIR ${CMAKE_CURRENT_BINARY_DIR}/run)

# mapsql_add_example(LANGUAGE [ENVIRONMENT VAR=VALUE...] COMMAND ...): COMMAND runs the example,
# with {uri} for the URI.
function(mapsql_add_example language)
    cmake_parse_arguments(PARSE_ARGV 1 example "" "" "ENVIRONMENT;COMMAND")
    foreach(mode IN ITEMS embedded server)
        add_test(NAME Example.${language}.${mode}
                 COMMAND Python3::Interpreter
                         ${PROJECT_SOURCE_DIR}/tools/examples/run_example.py
                         --mapsqld $<TARGET_FILE:mapsqld>
                         --expected ${CMAKE_CURRENT_SOURCE_DIR}/expected.txt
                         --dir ${MAPSQL_EXAMPLES_DIR}/${language}
                         --mode ${mode}
                         -- ${example_COMMAND})
        if(example_ENVIRONMENT)
            set_tests_properties(Example.${language}.${mode} PROPERTIES
                ENVIRONMENT "${example_ENVIRONMENT}")
        endif()
    endforeach()
endfunction()

add_executable(mapsql_example_c c/shop.c)
set_target_properties(mapsql_example_c PROPERTIES C_STANDARD 11 LINKER_LANGUAGE CXX)
target_link_libraries(mapsql_example_c PRIVATE mapsql::core)
mapsql_configure_target(mapsql_example_c)
mapsql_add_example(c COMMAND $<TARGET_FILE:mapsql_example_c> {uri})

add_executable(mapsql_example_cpp cpp/shop.cpp)
target_link_libraries(mapsql_example_cpp PRIVATE mapsql::core)
mapsql_configure_target(mapsql_example_cpp)
mapsql_add_example(cpp COMMAND $<TARGET_FILE:mapsql_example_cpp> {uri})

if(TARGET mapsql_python AND MAPSQL_PYTHON_STAGE)
    mapsql_add_example(python ENVIRONMENT PYTHONPATH=${MAPSQL_PYTHON_STAGE}
                       COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/python/shop.py {uri})
endif()

if(MAPSQL_NODE_STAGE)
    mapsql_add_example(javascript ENVIRONMENT MAPSQL_NODE_PACKAGE=${MAPSQL_NODE_STAGE}
                       COMMAND ${MAPSQL_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/javascript/shop.js {uri})
endif()

if(MAPSQL_GO AND MAPSQL_GO_ENV)
    set(go_shop ${CMAKE_CURRENT_BINARY_DIR}/go/shop${CMAKE_EXECUTABLE_SUFFIX})
    # Go doesn't notice when only the C library changed, so it would keep an old program: removing
    # it makes Go link again.
    add_custom_target(mapsql_example_go ALL
        COMMAND ${CMAKE_COMMAND} -E rm -f ${go_shop}
        COMMAND ${CMAKE_COMMAND} -E env ${MAPSQL_GO_ENV}
                ${MAPSQL_GO} build -tags mapsql_static -o ${go_shop} .
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/go
        COMMENT "Building the Go example"
        VERBATIM)
    add_dependencies(mapsql_example_go mapsql_core)
    mapsql_add_example(go COMMAND ${go_shop} {uri})
endif()

if(MAPSQL_CARGO AND MAPSQL_RUST_ENV)
    add_custom_target(mapsql_example_rust ALL
        COMMAND ${CMAKE_COMMAND} -E env ${MAPSQL_RUST_ENV}
                ${MAPSQL_CARGO} build --offline --no-default-features --features static
                --manifest-path ${CMAKE_CURRENT_SOURCE_DIR}/rust/Cargo.toml
        COMMENT "Building the Rust example"
        VERBATIM)
    add_dependencies(mapsql_example_rust mapsql_core)
    mapsql_add_example(rust COMMAND ${MAPSQL_RUST_TARGET}/debug/shop {uri})
endif()
