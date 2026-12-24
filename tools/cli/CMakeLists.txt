add_executable(mapsql_cli main.cpp)
set_target_properties(mapsql_cli PROPERTIES OUTPUT_NAME mapsql)
target_link_libraries(mapsql_cli PRIVATE mapsql::core)
mapsql_configure_target(mapsql_cli)

install(TARGETS mapsql_cli RUNTIME DESTINATION bin)
