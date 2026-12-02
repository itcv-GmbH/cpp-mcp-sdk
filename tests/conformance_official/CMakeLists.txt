# L5 lane: the official MCP conformance suite (@modelcontextprotocol/conformance,
# pinned by package-lock.json) run against a C++ fixture server. See README.md.

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_program(MCP_SDK_NODE_EXECUTABLE NAMES node REQUIRED)
find_program(MCP_SDK_NPM_EXECUTABLE NAMES npm REQUIRED)

# npm ci installs into the build tree, never next to the sources.
set(MCP_SDK_CONFORMANCE_NODE_DIR "${CMAKE_CURRENT_BINARY_DIR}/node")
set(MCP_SDK_CONFORMANCE_RESULTS_DIR "${CMAKE_CURRENT_BINARY_DIR}/results")
configure_file(package.json "${MCP_SDK_CONFORMANCE_NODE_DIR}/package.json" COPYONLY)
configure_file(package-lock.json "${MCP_SDK_CONFORMANCE_NODE_DIR}/package-lock.json" COPYONLY)

add_executable(mcp_sdk_test_conformance_cpp_server cpp_conformance_server_fixture.cpp)
target_link_libraries(mcp_sdk_test_conformance_cpp_server PRIVATE mcp::sdk)

add_test(
    NAME mcp_sdk_conformance_official_setup_npm
    COMMAND "${MCP_SDK_NPM_EXECUTABLE}" ci --no-audit --no-fund --ignore-scripts
    WORKING_DIRECTORY "${MCP_SDK_CONFORMANCE_NODE_DIR}"
)

set_tests_properties(
    mcp_sdk_conformance_official_setup_npm
    PROPERTIES
        LABELS "conformance_official"
        TIMEOUT 300
        FIXTURES_SETUP mcp_sdk_conformance_official_npm
)

set(MCP_SDK_CONFORMANCE_SPEC_VERSION "2026-07-28")

# The 37 server scenarios of the frozen 2026-07-28 requirement set
# (`conformance list --requirements 2026-07-28`), split by today's outcome
# against the C++ fixture.
#
# Passing today: these gate the lane.
set(MCP_SDK_CONFORMANCE_SERVER_SCENARIOS
    completion-complete
    tools-list
    tools-call-simple-text
    tools-call-image
    tools-call-audio
    tools-call-embedded-resource
    tools-call-mixed-content
    tools-call-error
    server-sse-multiple-streams
    resources-list
    resources-read-text
    resources-read-binary
    resources-templates-read
    sep-2164-resource-not-found
    prompts-list
    prompts-get-simple
    prompts-get-with-args
    prompts-get-embedded-resource
    prompts-get-with-image
    dns-rebinding-protection
    caching
    input-required-result-basic-elicitation
    input-required-result-basic-sampling
    input-required-result-basic-list-roots
    input-required-result-request-state
    input-required-result-multiple-input-requests
    input-required-result-multi-round
    input-required-result-missing-input-response
    input-required-result-result-type
    input-required-result-unsupported-methods
    input-required-result-capability-check
    input-required-result-ignore-extra-params
    input-required-result-validate-input
)

# Failing today, each with its failing checks in KNOWN_GAPS.md. They run under
# the separate, non-gating label `conformance_gap` so the failures stay
# visible; move a scenario to the list above once it passes.
set(MCP_SDK_CONFORMANCE_SERVER_KNOWN_GAPS
    server-stateless
    tools-call-with-progress
    input-required-result-non-tool-request
    input-required-result-tampered-state
)

set(MCP_SDK_CONFORMANCE_RUNNER
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_conformance_scenario.py"
    --node "${MCP_SDK_NODE_EXECUTABLE}"
    --node-dir "${MCP_SDK_CONFORMANCE_NODE_DIR}"
    --fixture "$<TARGET_FILE:mcp_sdk_test_conformance_cpp_server>"
    --results-dir "${MCP_SDK_CONFORMANCE_RESULTS_DIR}"
)

# One test per scenario, each against a fresh fixture process.
function(mcp_add_conformance_server_scenario scenario label)
    set(test_name "mcp_sdk_conformance_official_server_${scenario}")
    add_test(
        NAME ${test_name}
        COMMAND ${MCP_SDK_CONFORMANCE_RUNNER} --scenario "${scenario}" --spec-version "${MCP_SDK_CONFORMANCE_SPEC_VERSION}" --timeout 180
    )
    set_tests_properties(
        ${test_name}
        PROPERTIES
            LABELS "${label}"
            TIMEOUT 300
            FIXTURES_REQUIRED mcp_sdk_conformance_official_npm
            ENVIRONMENT "PYTHONUNBUFFERED=1"
    )
endfunction()

foreach(scenario IN LISTS MCP_SDK_CONFORMANCE_SERVER_SCENARIOS)
    mcp_add_conformance_server_scenario(${scenario} "conformance_official")
endforeach()

foreach(scenario IN LISTS MCP_SDK_CONFORMANCE_SERVER_KNOWN_GAPS)
    mcp_add_conformance_server_scenario(${scenario} "conformance_gap")
endforeach()

# The whole requirement set against one fixture process, as a deployed server
# sees it: many clients, one server. It also fails on cross-scenario effects
# the per-scenario tests cannot see (KNOWN_GAPS.md), so it is non-gating.
add_test(
    NAME mcp_sdk_conformance_official_server_requirements_${MCP_SDK_CONFORMANCE_SPEC_VERSION}
    COMMAND ${MCP_SDK_CONFORMANCE_RUNNER} --requirements "${MCP_SDK_CONFORMANCE_SPEC_VERSION}" --timeout 240
)
set_tests_properties(
    mcp_sdk_conformance_official_server_requirements_${MCP_SDK_CONFORMANCE_SPEC_VERSION}
    PROPERTIES
        LABELS "conformance_gap"
        TIMEOUT 300
        FIXTURES_REQUIRED mcp_sdk_conformance_official_npm
        ENVIRONMENT "PYTHONUNBUFFERED=1"
)
