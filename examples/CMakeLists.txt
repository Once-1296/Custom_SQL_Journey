# The shop example in every language, each run in embedded and server mode and checked against
# expected.txt by tools/examples/run_example.py (examples/README.md).

find_package(Python3 COMPONENTS Interpreter)
if(NOT Python3_FOUND OR NOT TARGET mapsqld)
    message(STATUS "Examples: skipped (they need Python 3 and mapsqld)")
    return()
endif()

set(MAPSQL_EXAMPLES_DIR ${CMAKE_CURRENT_BINARY_DIR}/run)

# mapsql_add_example(LANGUAGE COMMAND...): COMMAND runs the example, with {uri} for the URI.
function(mapsql_add_example language)
    foreach(mode IN ITEMS embedded server)
        add_test(NAME Example.${language}.${mode}
                 COMMAND Python3::Interpreter
                         ${PROJECT_SOURCE_DIR}/tools/examples/run_example.py
                         --mapsqld $<TARGET_FILE:mapsqld>
                         --expected ${CMAKE_CURRENT_SOURCE_DIR}/expected.txt
                         --dir ${MAPSQL_EXAMPLES_DIR}/${language}
                         --mode ${mode}
                         -- ${ARGN})
    endforeach()
endfunction()

add_executable(mapsql_example_c c/shop.c)
set_target_properties(mapsql_example_c PROPERTIES C_STANDARD 11 LINKER_LANGUAGE CXX)
target_link_libraries(mapsql_example_c PRIVATE mapsql::core)
mapsql_configure_target(mapsql_example_c)
mapsql_add_example(c $<TARGET_FILE:mapsql_example_c> {uri})

add_executable(mapsql_example_cpp cpp/shop.cpp)
target_link_libraries(mapsql_example_cpp PRIVATE mapsql::core)
mapsql_configure_target(mapsql_example_cpp)
mapsql_add_example(cpp $<TARGET_FILE:mapsql_example_cpp> {uri})
