# libFuzzer targets. Build with `cmake --preset fuzz && cmake --build --preset fuzz`, then run
# e.g. `./build/fuzz/tests/fuzz/mapsql_parser_fuzzer -dict=tests/fuzz/sql.dict -max_len=1024` or
# `./build/fuzz/tests/fuzz/mapsql_json_fuzzer -dict=tests/fuzz/json.dict` or
# `./build/fuzz/tests/fuzz/mapsql_server_fuzzer -max_len=4096` or
# `./build/fuzz/tests/fuzz/mapsql_statement_fuzzer -dict=tests/fuzz/sql.dict -max_len=512`.
add_executable(mapsql_parser_fuzzer parser_fuzzer.cpp)
target_link_libraries(mapsql_parser_fuzzer PRIVATE mapsql::core)
mapsql_configure_target(mapsql_parser_fuzzer)
target_link_options(mapsql_parser_fuzzer PRIVATE -fsanitize=fuzzer)

add_executable(mapsql_json_fuzzer json_fuzzer.cpp)
target_link_libraries(mapsql_json_fuzzer PRIVATE mapsql::core)
mapsql_configure_target(mapsql_json_fuzzer)
target_link_options(mapsql_json_fuzzer PRIVATE -fsanitize=fuzzer)

add_executable(mapsql_server_fuzzer server_fuzzer.cpp)
target_link_libraries(mapsql_server_fuzzer PRIVATE mapsql::core)
mapsql_configure_target(mapsql_server_fuzzer)
target_link_options(mapsql_server_fuzzer PRIVATE -fsanitize=fuzzer)

add_executable(mapsql_statement_fuzzer statement_fuzzer.cpp)
target_link_libraries(mapsql_statement_fuzzer PRIVATE mapsql::core)
mapsql_configure_target(mapsql_statement_fuzzer)
target_link_options(mapsql_statement_fuzzer PRIVATE -fsanitize=fuzzer)
