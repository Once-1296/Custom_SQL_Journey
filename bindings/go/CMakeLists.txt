# The Go binding: a database/sql driver over cgo. Its tests and the Go example link the static
# library built here (the mapsql_static build tag), found through CPATH and LIBRARY_PATH; without
# a tag, the module compiles MapSQL from the amalgamation, as `go get` users get it.

find_program(MAPSQL_GO go)
if(NOT MAPSQL_GO)
    message(STATUS "Go binding: skipped (no go)")
    return()
endif()
if(WIN32)
    # cgo needs GCC (MinGW) on Windows, which can't link MSVC's libraries. CI's packages job tests
    # the module there as published, compiling MapSQL with MinGW.
    message(STATUS "Go binding: skipped on Windows (CI tests the bundled module there)")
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
