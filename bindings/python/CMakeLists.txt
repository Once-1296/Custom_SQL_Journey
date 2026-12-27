# The Python binding: the extension module mapsql._mapsql (src/_mapsql.c) and the package around
# it (mapsql/), staged together in the build tree so the tests can import them.
#
# Built on its own (pip, through pyproject.toml), this file compiles MapSQL from the amalgamation
# into the module instead, so a wheel needs nothing else installed.

cmake_minimum_required(VERSION 3.21)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    project(mapsql_python LANGUAGES C CXX)
    set(amalgamation ${CMAKE_CURRENT_SOURCE_DIR}/amalgamation)
    if(NOT EXISTS ${amalgamation}/mapsql.cpp)
        message(FATAL_ERROR "The package compiles MapSQL from ${amalgamation}/mapsql.cpp, which "
                            "isn't there: run tools/package/prepare.py python first")
    endif()
    find_package(Python 3.11 REQUIRED COMPONENTS Interpreter Development.Module)
    find_package(Threads REQUIRED)
    if(MSVC)
        # The C runtime linked in, as Node's addons do: Python doesn't ship msvcp140.dll.
        set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
    endif()
    Python_add_library(_mapsql MODULE WITH_SOABI src/_mapsql.c ${amalgamation}/mapsql.cpp)
    target_include_directories(_mapsql PRIVATE ${amalgamation})
    target_compile_features(_mapsql PRIVATE c_std_11 cxx_std_20)
    set_target_properties(_mapsql PROPERTIES
        C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
        LINKER_LANGUAGE CXX)
    target_link_libraries(_mapsql PRIVATE Threads::Threads)
    if(WIN32)
        target_link_libraries(_mapsql PRIVATE bcrypt ws2_32)
    endif()
    if(MSVC)
        target_compile_options(_mapsql PRIVATE /utf-8 /bigobj /permissive-
                                               $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus /EHsc>)
        target_compile_definitions(_mapsql PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    install(TARGETS _mapsql LIBRARY DESTINATION mapsql RUNTIME DESTINATION mapsql)
    return()
endif()

find_package(Python3 3.11 COMPONENTS Interpreter Development.Module)
if(NOT Python3_Development.Module_FOUND)
    message(STATUS "Python binding: skipped (no Python 3.11+ development files)")
    return()
endif()

if(MSVC AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    # A debug build makes Python's headers link python3XX_d.lib, which only a debug Python has;
    # the wheels (pyproject.toml) are release builds.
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
