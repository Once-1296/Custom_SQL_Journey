# libFuzzer targets. Build with `cmake --preset fuzz && cmake --build --preset fuzz`, then run
# e.g. `./build/fuzz/tests/fuzz/mapsql_parser_fuzzer -dict=tests/fuzz/sql.dict -max_len=1024`.
add_executable(mapsql_parser_fuzzer parser_fuzzer.cpp)
target_link_libraries(mapsql_parser_fuzzer PRIVATE mapsql::core)
mapsql_configure_target(mapsql_parser_fuzzer)
target_link_options(mapsql_parser_fuzzer PRIVATE -fsanitize=fuzzer)
