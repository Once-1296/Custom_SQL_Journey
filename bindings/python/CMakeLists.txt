# The Python binding: the extension module mapsql._mapsql (src/_mapsql.c) and the package around
# it (mapsql/), staged together in the build tree so the tests can import them.

find_package(Python3 3.11 COMPONENTS Interpreter Development.Module)
if(NOT Python3_Development.Module_FOUND)
    message(STATUS "Python binding: skipped (no Python 3.11+ development files)")
    return()
endif()

if(MSVC AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    # A debug build makes Python's headers link python3XX_d.lib, which only a debug Python has;
    # Part 11 packages the Windows wheels from release builds.
    message(STATUS "Python binding: skipped in MSVC Debug builds")
    return()
endif()

set(MAPSQL_PYTHON_STAGE ${CMAKE_CURRENT_BINARY_DIR}/stage)

Python3_add_library(mapsql_python MODULE WITH_SOABI src/_mapsql.c)
set_target_properties(mapsql_python PROPERTIES
    OUTPUT_NAME _mapsql
    LIBRARY_OUTPUT_DIRECTORY ${MAPSQL_PYTHON_STAGE}/mapsql
    # MSVC puts a module in the "runtime" directory.
    RUNTIME_OUTPUT_DIRECTORY ${MAPSQL_PYTHON_STAGE}/mapsql
    C_STANDARD 11
    LINKER_LANGUAGE CXX)
foreach(config IN ITEMS Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${config} upper)
    set_target_properties(mapsql_python PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY_${upper} ${MAPSQL_PYTHON_STAGE}/mapsql
        RUNTIME_OUTPUT_DIRECTORY_${upper} ${MAPSQL_PYTHON_STAGE}/mapsql)
endforeach()
target_link_libraries(mapsql_python PRIVATE mapsql::core)
mapsql_configure_target(mapsql_python)
# Python's headers don't pass every warning MapSQL asks for.
if(NOT MSVC)
    target_compile_options(mapsql_python PRIVATE -Wno-sign-conversion -Wno-conversion
                                                 -Wno-missing-field-initializers)
endif()
add_custom_command(TARGET mapsql_python POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_CURRENT_SOURCE_DIR}/mapsql/__init__.py ${MAPSQL_PYTHON_STAGE}/mapsql/__init__.py)

if(MAPSQL_BUILD_TESTS AND NOT MAPSQL_SANITIZERS)
    # (Python itself isn't built with the sanitizers, so those builds leave these out.)
    add_test(NAME PythonBindingTest
             COMMAND Python3::Interpreter -m unittest discover -v
                     -s ${CMAKE_CURRENT_SOURCE_DIR}/tests -t ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    set_tests_properties(PythonBindingTest PROPERTIES
        ENVIRONMENT "PYTHONPATH=${MAPSQL_PYTHON_STAGE}")
    set(MAPSQL_PYTHON_STAGE ${MAPSQL_PYTHON_STAGE} PARENT_SCOPE)
endif()
