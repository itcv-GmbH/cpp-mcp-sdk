# L4 lane: interop against the TypeScript MCP SDK (packages pinned by
# package-lock.json). Documented in tests/integration/README.md.

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_program(MCP_SDK_NODE_EXECUTABLE NAMES node REQUIRED)
find_program(MCP_SDK_NPM_EXECUTABLE NAMES npm REQUIRED)

# npm ci installs into the build tree. The .mjs scripts are copied next to
# node_modules because ES module imports resolve from the importing file.
set(MCP_SDK_TS_INTEROP_NODE_DIR "${CMAKE_CURRENT_BINARY_DIR}/node")
set(MCP_SDK_TS_INTEROP_RESULTS_DIR "${CMAKE_CURRENT_BINARY_DIR}/results")
foreach(node_file package.json package-lock.json ts_server.mjs ts_client_list_tools.mjs)
    configure_file(${node_file} "${MCP_SDK_TS_INTEROP_NODE_DIR}/${node_file}" COPYONLY)
endforeach()

# The C++ server side reuses the stateless fixture of the Python reference lane.
if(NOT TARGET mcp_sdk_test_integration_cpp_server_modern)
    add_executable(mcp_sdk_test_integration_cpp_server_modern "${PROJECT_SOURCE_DIR}/tests/integration/cpp_server_modern_fixture.cpp")
    target_link_libraries(mcp_sdk_test_integration_cpp_server_modern PRIVATE mcp::sdk)
endif()

add_executable(mcp_sdk_test_interop_ts_cpp_client cpp_client_list_tools_fixture.cpp)
target_link_libraries(mcp_sdk_test_interop_ts_cpp_client PRIVATE mcp::sdk)

add_test(
    NAME mcp_sdk_interop_ts_setup_npm
    COMMAND "${MCP_SDK_NPM_EXECUTABLE}" ci --no-audit --no-fund --ignore-scripts
    WORKING_DIRECTORY "${MCP_SDK_TS_INTEROP_NODE_DIR}"
)

set_tests_properties(
    mcp_sdk_interop_ts_setup_npm
    PROPERTIES
        LABELS "interop_ts"
        TIMEOUT 300
        FIXTURES_SETUP mcp_sdk_interop_ts_npm
)

add_test(
    NAME mcp_sdk_interop_ts_client_to_cpp_server
    COMMAND
        "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_interop.py"
        ts-client-to-cpp-server
        --node "${MCP_SDK_NODE_EXECUTABLE}"
        --node-dir "${MCP_SDK_TS_INTEROP_NODE_DIR}"
        --cpp-server "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server_modern>"
        --results-dir "${MCP_SDK_TS_INTEROP_RESULTS_DIR}"
)

add_test(
    NAME mcp_sdk_interop_ts_cpp_client_to_ts_server
    COMMAND
        "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_interop.py"
        cpp-client-to-ts-server
        --node "${MCP_SDK_NODE_EXECUTABLE}"
        --node-dir "${MCP_SDK_TS_INTEROP_NODE_DIR}"
        --cpp-client "$<TARGET_FILE:mcp_sdk_test_interop_ts_cpp_client>"
        --results-dir "${MCP_SDK_TS_INTEROP_RESULTS_DIR}"
)

set_tests_properties(
    mcp_sdk_interop_ts_client_to_cpp_server
    mcp_sdk_interop_ts_cpp_client_to_ts_server
    PROPERTIES
        LABELS "interop_ts"
        TIMEOUT 300
        FIXTURES_REQUIRED mcp_sdk_interop_ts_npm
        ENVIRONMENT "PYTHONUNBUFFERED=1"
)
