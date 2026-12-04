# L4 lane: interop against the TypeScript MCP SDK (packages pinned by
# package-lock.json). Documented in tests/integration/README.md.

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_program(MCP_SDK_NODE_EXECUTABLE NAMES node REQUIRED)
find_program(MCP_SDK_NPM_EXECUTABLE NAMES npm REQUIRED)

# npm ci installs into the build tree. The .mjs scripts are copied next to
# node_modules because ES module imports resolve from the importing file.
set(MCP_SDK_TS_INTEROP_NODE_DIR "${CMAKE_CURRENT_BINARY_DIR}/node")
set(MCP_SDK_TS_INTEROP_RESULTS_DIR "${CMAKE_CURRENT_BINARY_DIR}/results")
foreach(node_file package.json package-lock.json ts_server.mjs ts_client_list_tools.mjs ts_skills_server.mjs ts_skills_client.mjs ts_tasks_client.mjs)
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

# Skills (SKL, plan section 6.9; registry tests/extensions/registry/skl_l4.json):
# both directions on a 2026-07-28 connection and on a legacy 2025-11-25
# session, against the one skill below fixtures/skills that both sides serve
# and compare with.
if(MCP_SDK_ENABLE_SKILLS)
    add_executable(mcp_sdk_test_interop_ts_cpp_skills_server cpp_skills_server_fixture.cpp)
    target_link_libraries(mcp_sdk_test_interop_ts_cpp_skills_server PRIVATE mcp::sdk)
    add_executable(mcp_sdk_test_interop_ts_cpp_skills_client cpp_skills_client_fixture.cpp)
    target_link_libraries(mcp_sdk_test_interop_ts_cpp_skills_client PRIVATE mcp::sdk)

    set(MCP_SDK_TS_INTEROP_SKILLS_RUNNER
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_interop.py"
        --node "${MCP_SDK_NODE_EXECUTABLE}"
        --node-dir "${MCP_SDK_TS_INTEROP_NODE_DIR}"
        --skills-dir "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/skills"
        --results-dir "${MCP_SDK_TS_INTEROP_RESULTS_DIR}")
    set(MCP_SDK_TS_INTEROP_CPP_SKILLS_SERVER --cpp-server "$<TARGET_FILE:mcp_sdk_test_interop_ts_cpp_skills_server>")
    set(MCP_SDK_TS_INTEROP_CPP_SKILLS_CLIENT --cpp-client "$<TARGET_FILE:mcp_sdk_test_interop_ts_cpp_skills_client>")

    add_test(NAME mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_modern
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-ts-client-to-cpp-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_SERVER} --skills-case verify --protocol 2026-07-28)
    add_test(NAME mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_legacy
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-ts-client-to-cpp-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_SERVER} --skills-case verify --protocol 2025-11-25)
    add_test(NAME mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_no_directory_read
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-ts-client-to-cpp-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_SERVER} --skills-case no-directory-read --protocol 2026-07-28)
    add_test(NAME mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_tampered
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-ts-client-to-cpp-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_SERVER} --skills-case tampered --protocol 2026-07-28)
    add_test(NAME mcp_sdk_interop_ts_skills_cpp_client_to_ts_server_modern
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-cpp-client-to-ts-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_CLIENT} --skills-case verify --protocol 2026-07-28)
    add_test(NAME mcp_sdk_interop_ts_skills_cpp_client_to_ts_server_legacy
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-cpp-client-to-ts-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_CLIENT} --skills-case verify --protocol 2025-11-25)
    add_test(NAME mcp_sdk_interop_ts_skills_cpp_client_to_ts_server_tampered
             COMMAND ${MCP_SDK_TS_INTEROP_SKILLS_RUNNER} skills-cpp-client-to-ts-server ${MCP_SDK_TS_INTEROP_CPP_SKILLS_CLIENT} --skills-case tampered --protocol 2026-07-28)

    set_tests_properties(
        mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_modern
        mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_legacy
        mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_no_directory_read
        mcp_sdk_interop_ts_skills_ts_client_to_cpp_server_tampered
        mcp_sdk_interop_ts_skills_cpp_client_to_ts_server_modern
        mcp_sdk_interop_ts_skills_cpp_client_to_ts_server_legacy
        mcp_sdk_interop_ts_skills_cpp_client_to_ts_server_tampered
        PROPERTIES
            LABELS "interop_ts"
            TIMEOUT 300
            FIXTURES_REQUIRED mcp_sdk_interop_ts_npm
            ENVIRONMENT "PYTHONUNBUFFERED=1"
    )
endif()

# Tasks (TSK, plan section 6.3; registry tests/extensions/registry/tsk_l4.json):
# the @modelcontextprotocol/ext-tasks V2 requester against the C++ tasks server
# of the L5 lane, one case per test, each against a fresh server process. The
# C++ tasks client has no cross-implementation peer (plan deviation DEV-1).
if(NOT TARGET mcp_sdk_test_conformance_cpp_tasks_server)
    add_executable(mcp_sdk_test_conformance_cpp_tasks_server "${PROJECT_SOURCE_DIR}/tests/conformance_official/cpp_conformance_tasks_server_fixture.cpp")
    target_link_libraries(mcp_sdk_test_conformance_cpp_tasks_server PRIVATE mcp::sdk)
endif()

foreach(tasks_case IN ITEMS lifecycle input cancel failed mcp-name mcp-name-mismatch undeclared unknown-task)
    string(REPLACE "-" "_" tasks_slug "${tasks_case}")
    set(test_name "mcp_sdk_interop_ts_tasks_ts_client_to_cpp_server_${tasks_slug}")
    add_test(
        NAME ${test_name}
        COMMAND
            "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_interop.py" tasks-ts-client-to-cpp-server
            --node "${MCP_SDK_NODE_EXECUTABLE}"
            --node-dir "${MCP_SDK_TS_INTEROP_NODE_DIR}"
            --cpp-server "$<TARGET_FILE:mcp_sdk_test_conformance_cpp_tasks_server>"
            --tasks-case "${tasks_case}"
            --results-dir "${MCP_SDK_TS_INTEROP_RESULTS_DIR}"
    )
    set_tests_properties(
        ${test_name}
        PROPERTIES
            LABELS "interop_ts"
            TIMEOUT 300
            FIXTURES_REQUIRED mcp_sdk_interop_ts_npm
            ENVIRONMENT "PYTHONUNBUFFERED=1"
    )
endforeach()
