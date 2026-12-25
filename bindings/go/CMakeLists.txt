# The Go binding: a database/sql driver over cgo. Its tests and the Go example link the static
# library (the mapsql_static build tag), found through CPATH and LIBRARY_PATH.

find_program(MAPSQL_GO go)
if(NOT MAPSQL_GO)
    message(STATUS "Go binding: skipped (no go)")
    return()
endif()
if(WIN32)
    # cgo needs GCC (MinGW) on Windows, which can't link MSVC's libraries; Part 11 packages it.
    message(STATUS "Go binding: skipped on Windows (cgo needs MinGW)")
    return()
endif()
if(MAPSQL_SANITIZERS)
    message(STATUS "Go binding: skipped in sanitizer builds")
    return()
endif()

# cgo's flags split on spaces, so the paths go through the compiler's own variables.
set(MAPSQL_GO_ENV
    CPATH=${PROJECT_SOURCE_DIR}/include
    LIBRARY_PATH=$<TARGET_FILE_DIR:mapsql_core>
    GOFLAGS=-buildvcs=false
    CGO_ENABLED=1
    PARENT_SCOPE)
set(go_env
    CPATH=${PROJECT_SOURCE_DIR}/include
    LIBRARY_PATH=$<TARGET_FILE_DIR:mapsql_core>
    GOFLAGS=-buildvcs=false
    CGO_ENABLED=1)

if(MAPSQL_BUILD_TESTS)
    add_test(NAME GoBindingTest
             COMMAND ${CMAKE_COMMAND} -E env ${go_env}
                     ${MAPSQL_GO} test -tags mapsql_static -count=1 ./...
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set(MAPSQL_GO ${MAPSQL_GO} PARENT_SCOPE)
endif()
