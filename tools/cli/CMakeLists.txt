# The shell's logic is a library, so the tests can drive it with string streams.
add_library(mapsql_shell STATIC shell.cpp)
target_include_directories(mapsql_shell PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mapsql_shell PUBLIC mapsql::core)
mapsql_configure_target(mapsql_shell)

if(MAPSQL_BUILD_CLI)
    add_executable(mapsql_cli main.cpp)
    set_target_properties(mapsql_cli PROPERTIES OUTPUT_NAME mapsql)
    target_link_libraries(mapsql_cli PRIVATE mapsql_shell)
    mapsql_configure_target(mapsql_cli)

    install(TARGETS mapsql_cli RUNTIME DESTINATION bin)
endif()
