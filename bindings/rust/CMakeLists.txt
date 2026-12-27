# The Rust binding: mapsql-sys (the C API, declared by hand) and mapsql (a safe API). The tests
# and the Rust example link the static library built here (the crates' `static` feature, without
# the default `bundled` one that compiles MapSQL into the crate as the published crates do).

find_program(MAPSQL_CARGO cargo)
if(NOT MAPSQL_CARGO)
    message(STATUS "Rust binding: skipped (no cargo)")
    return()
endif()
if(WIN32)
    # Rust links against MSVC's release C runtime, and a Debug MapSQL uses the debug one. CI's
    # packages job tests the crates on Windows as published, with MapSQL compiled in (bundled).
    message(STATUS "Rust binding: skipped on Windows (CI tests the bundled crates there)")
    return()
endif()
if(MAPSQL_SANITIZERS)
    message(STATUS "Rust binding: skipped in sanitizer builds")
    return()
endif()

set(MAPSQL_RUST_TARGET ${CMAKE_CURRENT_BINARY_DIR}/target)
set(rust_env MAPSQL_LIB_DIR=$<TARGET_FILE_DIR:mapsql_core> CARGO_TARGET_DIR=${MAPSQL_RUST_TARGET})
set(MAPSQL_RUST_ENV ${rust_env} PARENT_SCOPE)

if(MAPSQL_BUILD_TESTS)
    add_test(NAME RustBindingTest
             COMMAND ${CMAKE_COMMAND} -E env ${rust_env}
                     ${MAPSQL_CARGO} test --offline --locked --no-default-features
                     --features mapsql/static
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set(MAPSQL_CARGO ${MAPSQL_CARGO} PARENT_SCOPE)
    set(MAPSQL_RUST_TARGET ${MAPSQL_RUST_TARGET} PARENT_SCOPE)
endif()
