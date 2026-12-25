add_executable(mapsqld main.cpp)
target_link_libraries(mapsqld PRIVATE mapsql::core)
mapsql_configure_target(mapsqld)

install(TARGETS mapsqld RUNTIME DESTINATION bin)
