# The JavaScript binding: the Node-API addon mapsql.node (src/addon.c), staged with index.js so
# the tests can load the package from the build tree.

find_program(MAPSQL_NODE node)
if(NOT MAPSQL_NODE)
    message(STATUS "JavaScript binding: skipped (no node)")
    return()
endif()
if(WIN32)
    # An addon links against node.lib on Windows, which Node doesn't install (node-gyp downloads
    # it). CI's packages job builds and tests the Windows addon with node-gyp (binding.gyp).
    message(STATUS "JavaScript binding: skipped on Windows (CI tests the node-gyp build there)")
    return()
endif()
# Node's headers sit beside its executable: PREFIX/bin/node, PREFIX/include/node.
get_filename_component(node_bin ${MAPSQL_NODE} REALPATH)
get_filename_component(node_prefix ${node_bin} DIRECTORY)
find_path(MAPSQL_NODE_INCLUDE node_api.h
          HINTS ${node_prefix}/../include/node /usr/include/node /usr/local/include/node)
if(NOT MAPSQL_NODE_INCLUDE)
    message(STATUS "JavaScript binding: skipped (no node_api.h)")
    return()
endif()

set(MAPSQL_NODE_STAGE ${CMAKE_CURRENT_BINARY_DIR}/stage)

add_library(mapsql_node MODULE src/addon.c)
set_target_properties(mapsql_node PROPERTIES
    OUTPUT_NAME mapsql
    PREFIX ""
    SUFFIX ".node"
    LIBRARY_OUTPUT_DIRECTORY ${MAPSQL_NODE_STAGE}
    C_STANDARD 11
    LINKER_LANGUAGE CXX)
target_include_directories(mapsql_node SYSTEM PRIVATE ${MAPSQL_NODE_INCLUDE})
target_compile_definitions(mapsql_node PRIVATE NODE_GYP_MODULE_NAME=mapsql)
target_link_libraries(mapsql_node PRIVATE mapsql::core)
mapsql_configure_target(mapsql_node)
if(APPLE)
    # Node-API's functions come from the node process that loads the addon.
    target_link_options(mapsql_node PRIVATE -undefined dynamic_lookup)
endif()
foreach(file IN ITEMS index.js index.d.ts addon-path.js package.json)
    add_custom_command(TARGET mapsql_node POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${CMAKE_CURRENT_SOURCE_DIR}/${file} ${MAPSQL_NODE_STAGE}/${file})
endforeach()

if(MAPSQL_BUILD_TESTS AND NOT MAPSQL_SANITIZERS)
    # (node isn't built with the sanitizers, so those builds leave these out.)
    add_test(NAME JavaScriptBindingTest
             COMMAND ${MAPSQL_NODE} --test ${CMAKE_CURRENT_SOURCE_DIR}/test/mapsql.test.js)
    set_tests_properties(JavaScriptBindingTest PROPERTIES
        ENVIRONMENT "MAPSQL_NODE_PACKAGE=${MAPSQL_NODE_STAGE}")
    set(MAPSQL_NODE_STAGE ${MAPSQL_NODE_STAGE} PARENT_SCOPE)
endif()
