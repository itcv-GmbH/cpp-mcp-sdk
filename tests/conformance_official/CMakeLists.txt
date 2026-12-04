# L5 lane: the official MCP conformance suite (@modelcontextprotocol/conformance,
# pinned by package-lock.json) run against C++ fixtures: the core server, the
# Skills server, the Tasks server and, in client mode, the C++ client. See
# README.md.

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

# Client-mode fixture for the auth extension scenarios (and the Skills client
# scenarios when Skills is built). The providers it drives need auth.
if(MCP_SDK_ENABLE_AUTH)
    add_executable(mcp_sdk_test_conformance_cpp_client cpp_conformance_client_fixture.cpp)
    target_link_libraries(mcp_sdk_test_conformance_cpp_client PRIVATE mcp::sdk)
endif()

if(MCP_SDK_ENABLE_SKILLS)
    add_executable(mcp_sdk_test_conformance_cpp_skills_server cpp_conformance_skills_server_fixture.cpp)
    target_link_libraries(mcp_sdk_test_conformance_cpp_skills_server PRIVATE mcp::sdk)
endif()

# Tasks extension server; the L4 lane (tests/interop_ts) reuses it.
add_executable(mcp_sdk_test_conformance_cpp_tasks_server cpp_conformance_tasks_server_fixture.cpp)
target_link_libraries(mcp_sdk_test_conformance_cpp_tasks_server PRIVATE mcp::sdk)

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

set(MCP_SDK_CONFORMANCE_RUNNER_BASE
    "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_conformance_scenario.py"
    --node "${MCP_SDK_NODE_EXECUTABLE}"
    --node-dir "${MCP_SDK_CONFORMANCE_NODE_DIR}"
    --results-dir "${MCP_SDK_CONFORMANCE_RESULTS_DIR}"
)

set(MCP_SDK_CONFORMANCE_RUNNER
    ${MCP_SDK_CONFORMANCE_RUNNER_BASE}
    --fixture "$<TARGET_FILE:mcp_sdk_test_conformance_cpp_server>"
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

# Extension scenarios. They are off the spec timeline and outside every
# requirement set, so the pinned CLI selects them by name (`--scenario`; the
# `--suite extensions` alternative runs all of them, Tasks, DPoP and WIF
# included, in one process). Without `--spec-version` the suite picks the wire:
# 2026-07-28 for server scenarios, 2025-11-25 (initialize handshake) for client
# scenarios. Client scenarios also run on the 2026-07-28 wire, which the suite
# accepts with `--force`. Scenario ids live in
# tests/extensions/registry/{occ,ema,skl}_l5.json.
function(mcp_add_conformance_extension_test test_name label)
    add_test(NAME ${test_name} COMMAND ${MCP_SDK_CONFORMANCE_RUNNER_BASE} ${ARGN} --timeout 180)
    set_tests_properties(
        ${test_name}
        PROPERTIES
            LABELS "${label}"
            TIMEOUT 300
            FIXTURES_REQUIRED mcp_sdk_conformance_official_npm
            ENVIRONMENT "PYTHONUNBUFFERED=1"
    )
endfunction()

# One test per scenario and wire: `conformance client` starts the suite's mock
# servers and the C++ client fixture once. Extra arguments go to the runner.
function(mcp_add_conformance_client_scenario scenario label)
    string(REPLACE "/" "_" slug "${scenario}")
    set(client --mode client --fixture "$<TARGET_FILE:mcp_sdk_test_conformance_cpp_client>" --scenario "${scenario}" ${ARGN})
    mcp_add_conformance_extension_test(mcp_sdk_conformance_official_client_${slug} "${label}" ${client})
    mcp_add_conformance_extension_test(
        mcp_sdk_conformance_official_client_${slug}_${MCP_SDK_CONFORMANCE_SPEC_VERSION} "${label}" ${client} --spec-version "${MCP_SDK_CONFORMANCE_SPEC_VERSION}" --force
    )
endfunction()

if(MCP_SDK_ENABLE_AUTH)
    # OCC and EMA: the suite acts as authorization server, IdP and MCP server.
    foreach(scenario IN ITEMS auth/client-credentials-jwt auth/client-credentials-basic auth/enterprise-managed-authorization)
        mcp_add_conformance_client_scenario(${scenario} "conformance_official")
    endforeach()
endif()

if(MCP_SDK_ENABLE_SKILLS)
    # SKL server side, each against a fresh Skills server fixture.
    foreach(scenario IN ITEMS sep-2640-skills-enumeration sep-2640-skills-manifest sep-2640-skills-directory)
        mcp_add_conformance_extension_test(
            mcp_sdk_conformance_official_server_${scenario} "conformance_official" --fixture "$<TARGET_FILE:mcp_sdk_test_conformance_cpp_skills_server>" --scenario "${scenario}"
        )
    endforeach()

    # SKL host side. The verification scenarios accept any client abort, so the
    # runner also requires the fixture to report the SDK's verification refusal
    # of the expected kind.
    mcp_add_conformance_client_scenario(sep-2640-client-no-prefetch "conformance_official")
    foreach(kind IN ITEMS digest size frontmatter)
        mcp_add_conformance_client_scenario(sep-2640-client-verify-${kind} "conformance_official" --expect-client-output "skill verification failed [(]${kind}[)]")
    endforeach()
endif()

# TSK (tasks extension, plan section 6.3; registry
# tests/extensions/registry/tsk_l5.json): every tasks-* scenario the pinned
# suite runs, each against a fresh Tasks server fixture on the 2026-07-28 wire
# (the suite's choice for extension scenarios). The tenth scenario,
# tasks-status-notifications, is not registered: at this pin it returns one
# SKIPPED check without contacting the server (its harness awaits a rewrite
# against subscriptions/listen), and a skipped check cannot pass a test.
set(MCP_SDK_CONFORMANCE_TASKS_SCENARIOS
    tasks-lifecycle
    tasks-capability-negotiation
    tasks-wire-fields
    tasks-request-state-removal
    tasks-mrtr-input
    tasks-request-headers
    tasks-required-task-error
    tasks-mrtr-composition
    tasks-dispatch-and-envelope
)
# Scenarios that fail are listed here and described in KNOWN_GAPS.md ("Tasks extension").
set(MCP_SDK_CONFORMANCE_TASKS_KNOWN_GAPS)
foreach(scenario IN LISTS MCP_SDK_CONFORMANCE_TASKS_SCENARIOS MCP_SDK_CONFORMANCE_TASKS_KNOWN_GAPS)
    if(scenario IN_LIST MCP_SDK_CONFORMANCE_TASKS_KNOWN_GAPS)
        set(label "conformance_gap")
    else()
        set(label "conformance_official")
    endif()
    mcp_add_conformance_extension_test(
        mcp_sdk_conformance_official_server_${scenario} "${label}" --fixture "$<TARGET_FILE:mcp_sdk_test_conformance_cpp_tasks_server>" --scenario "${scenario}"
    )
endforeach()
