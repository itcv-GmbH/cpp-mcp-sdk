# Concurrency-model tests (plan: .mydocs/plans/plan-concurrency-model.md, sections 4 and 9).
# Included from tests/CMakeLists.txt.
#
# Test names are written out literally: tools/checks/check_extension_scenarios.py
# looks them up here.
#
# A case tagged [cm-prefix] asserts behaviour that a later package of the plan
# delivers; it does not pass yet. The CTest entry of each executable leaves
# those cases out. With MCP_SDK_CM_PREFIX_TESTS=ON a second entry
# "<name>_prefix" runs only them (label cm_prefix);
# tools/extensions/run_isolated_scenarios.py records each one in its own
# process, so a hang or a crash in one case does not hide the others.

set(_mcp_cm_test_definitions
    MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH="$<TARGET_FILE:mcp_sdk_test_stdio_subprocess_server>"
    MCP_TEST_MATRIX_STDIO_SERVER_PATH="$<TARGET_FILE:mcp_sdk_test_matrix_stdio_server>"
    MCP_TEST_STDIO_SAMPLING_SERVER_PATH="$<TARGET_FILE:mcp_sdk_test_concurrency_sampling_server>"
    MCP_TEST_TLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
    MCP_TEST_SOURCE_ROOT="${PROJECT_SOURCE_DIR}"
)

function(mcp_add_cm_test TEST_NAME)
    add_executable(${TEST_NAME} ${ARGN} ${_mcp_test_support_objects})
    target_link_libraries(${TEST_NAME}
        PRIVATE
            Catch2::Catch2WithMain
            mcp::sdk
    )
    target_include_directories(${TEST_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/concurrency")
    target_compile_definitions(${TEST_NAME} PRIVATE ${_mcp_cm_test_definitions})
    add_dependencies(${TEST_NAME} mcp_sdk_test_stdio_subprocess_server mcp_sdk_test_matrix_stdio_server mcp_sdk_test_concurrency_sampling_server)

    if(WIN32 AND BUILD_SHARED_LIBS)
        add_custom_command(TARGET ${TEST_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:mcp_sdk>
                $<TARGET_FILE_DIR:${TEST_NAME}>
            COMMENT "Copying mcp_sdk.dll to test output directory"
        )
    endif()

    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME} "~[cm-prefix]" --allow-running-no-tests)
    set_tests_properties(${TEST_NAME}
        PROPERTIES
            LABELS "concurrency;cm;mode_legacy;mode_stateless"
            TIMEOUT 300
    )
    if(_mcp_catch2_junit_dir)
        set_property(TEST ${TEST_NAME} APPEND PROPERTY ENVIRONMENT
            "BAZEL_TEST=1"
            "XML_OUTPUT_FILE=${_mcp_catch2_junit_dir}/${TEST_NAME}.xml"
        )
    endif()

    if(MCP_SDK_CM_PREFIX_TESTS)
        add_test(NAME ${TEST_NAME}_prefix COMMAND ${TEST_NAME} "[cm-prefix]" --allow-running-no-tests)
        set_tests_properties(${TEST_NAME}_prefix
            PROPERTIES
                LABELS "cm_prefix"
                TIMEOUT 300
        )
    endif()
endfunction()

# The suites that existed before the plan join the soak lane (L8: ctest -L concurrency).
foreach(_cm_existing IN ITEMS
        mcp_sdk_test_concurrency_concurrent_routing
        mcp_sdk_test_concurrency_exception_containment
        mcp_sdk_test_concurrency_idempotent_lifecycle
        mcp_sdk_test_concurrency_destructor_safety
        mcp_sdk_test_jsonrpc_router_concurrency
        mcp_sdk_test_transport_threading)
    set_property(TEST ${_cm_existing} APPEND PROPERTY LABELS concurrency)
endforeach()

# Regressions for the gap inventory (plan Appendix A; registry package GAP).
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_router concurrency/gap_router_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_http_client concurrency/gap_http_client_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_http_server concurrency/gap_http_server_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_http_runner concurrency/gap_http_runner_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_server_stdio concurrency/gap_server_stdio_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_contracts concurrency/gap_contracts_test.cpp)
# Rows added by the T0 audits (plan Appendix A, G-35 onwards).
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_client concurrency/gap_client_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_server_subscriptions concurrency/gap_server_subscriptions_test.cpp)
mcp_add_cm_test(mcp_sdk_test_concurrency_gap_stdio_transport concurrency/gap_stdio_transport_test.cpp)
if(MCP_SDK_ENABLE_AUTH)
    mcp_add_cm_test(mcp_sdk_test_concurrency_gap_auth_jwks concurrency/gap_auth_jwks_test.cpp)
    mcp_add_cm_test(mcp_sdk_test_concurrency_gap_auth_flow concurrency/gap_auth_flow_test.cpp)
    # The JWKS suite shares keys and tokens with the JWT verifier suites one directory up.
    target_include_directories(mcp_sdk_test_concurrency_gap_auth_jwks PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(mcp_sdk_test_concurrency_gap_auth_jwks PRIVATE MCP_TEST_JWT_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/jwt")
endif()

# Package RT: runtime and detail primitives (plan section 8.5; registry package CM).
mcp_add_cm_test(mcp_sdk_test_detail_async_scope detail_async_scope_test.cpp)
mcp_add_cm_test(mcp_sdk_test_detail_completion detail_completion_test.cpp)
mcp_add_cm_test(mcp_sdk_test_detail_cancel_source detail_cancel_source_test.cpp)
mcp_add_cm_test(mcp_sdk_test_runtime runtime_test.cpp)
target_compile_definitions(mcp_sdk_test_runtime
    PRIVATE
        MCP_TEST_RUNTIME_SELF_PATH="$<TARGET_FILE:mcp_sdk_test_runtime>"
)

# Package RTR: strand-confined Router model (plan section 8.6; registry package CM).
mcp_add_cm_test(mcp_sdk_test_jsonrpc_router_model jsonrpc_router_model_test.cpp)

# Package CLI: client core (plan section 8.7; registry package CM).
mcp_add_cm_test(mcp_sdk_test_client_model concurrency/client_model_test.cpp)

# Package HCL: HTTP client transport (plan section 8.8; registry package CM).
mcp_add_cm_test(mcp_sdk_test_http_client_model concurrency/http_client_model_test.cpp)
# The stop table: every call into the application against every other one (plan section 13).
# Its parts are hidden cases; each is a CTest test of its own, so that ctest runs them side by
# side (a part takes up to a minute in a plain build, several times that under a sanitizer).
mcp_add_cm_test(mcp_sdk_test_http_client_stop_table concurrency/http_client_stop_table_test.cpp)
add_test(NAME mcp_sdk_test_http_client_stop_table_builtin_stop COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-builtin-stop]")
add_test(NAME mcp_sdk_test_http_client_stop_table_builtin_timeout COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-builtin-timeout]")
add_test(NAME mcp_sdk_test_http_client_stop_table_builtin_drop COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-builtin-drop]")
add_test(NAME mcp_sdk_test_http_client_stop_table_builtin_two COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-builtin-two]")
add_test(NAME mcp_sdk_test_http_client_stop_table_executor_stop COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-executor-stop]")
add_test(NAME mcp_sdk_test_http_client_stop_table_executor_timeout COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-executor-timeout]")
add_test(NAME mcp_sdk_test_http_client_stop_table_executor_drop COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-executor-drop]")
add_test(NAME mcp_sdk_test_http_client_stop_table_executor_two COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-executor-two]")
add_test(NAME mcp_sdk_test_http_client_stop_table_turns_stop COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-turns-stop]")
add_test(NAME mcp_sdk_test_http_client_stop_table_turns_timeout COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-turns-timeout]")
add_test(NAME mcp_sdk_test_http_client_stop_table_turns_drop COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-turns-drop]")
add_test(NAME mcp_sdk_test_http_client_stop_table_turns_two COMMAND mcp_sdk_test_http_client_stop_table "[stop-table-turns-two]")
set_tests_properties(
    mcp_sdk_test_http_client_stop_table_builtin_stop
    mcp_sdk_test_http_client_stop_table_builtin_timeout
    mcp_sdk_test_http_client_stop_table_builtin_drop
    mcp_sdk_test_http_client_stop_table_builtin_two
    mcp_sdk_test_http_client_stop_table_executor_stop
    mcp_sdk_test_http_client_stop_table_executor_timeout
    mcp_sdk_test_http_client_stop_table_executor_drop
    mcp_sdk_test_http_client_stop_table_executor_two
    mcp_sdk_test_http_client_stop_table_turns_stop
    mcp_sdk_test_http_client_stop_table_turns_timeout
    mcp_sdk_test_http_client_stop_table_turns_drop
    mcp_sdk_test_http_client_stop_table_turns_two
    PROPERTIES
        LABELS "cm;stop_table;mode_legacy"
        TIMEOUT 1800
)

# The Streamable HTTP runner: which thread runs what, and what a session costs (registry package CM).
mcp_add_cm_test(mcp_sdk_test_http_server_model concurrency/http_server_model_test.cpp)

# Package STD: stdio transports (plan section 8.11; registry package CM).
mcp_add_cm_test(mcp_sdk_test_stdio_model concurrency/stdio_model_test.cpp)

# Package SRV: server core and task execution (plan section 8.9; registry package CM).
mcp_add_cm_test(mcp_sdk_test_server_task_model concurrency/server_task_model_test.cpp)
# The task fixtures (ext_tasks_test_support.hpp) live next to the tasks suite.
target_include_directories(mcp_sdk_test_server_task_model PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Teardown matrix (plan section 9.2; registry package CM).
mcp_add_cm_test(mcp_sdk_test_concurrency_teardown_matrix
    concurrency/teardown_matrix/matrix_test.cpp
    concurrency/teardown_matrix/matrix_router.cpp
    concurrency/teardown_matrix/matrix_client.cpp
    concurrency/teardown_matrix/matrix_server.cpp
)
target_compile_definitions(mcp_sdk_test_concurrency_teardown_matrix
    PRIVATE
        MCP_TEST_CM_MATRIX_DIR="${CMAKE_CURRENT_SOURCE_DIR}/concurrency/teardown_matrix"
)
# The gating case runs every cell that passes today in one process (about a
# minute in a plain build; several times that under a sanitizer).
set_tests_properties(mcp_sdk_test_concurrency_teardown_matrix PROPERTIES TIMEOUT 1200)

# Round-trip benchmark (plan lane L9).
if(MCP_SDK_BENCHMARKS)
    add_executable(mcp_sdk_bench_roundtrip perf/roundtrip_bench.cpp $<$<BOOL:${APPLE}>:$<TARGET_OBJECTS:mcp_test_macos_quiet_crash_signals>>)
    target_link_libraries(mcp_sdk_bench_roundtrip PRIVATE mcp::sdk)
    target_compile_definitions(mcp_sdk_bench_roundtrip PRIVATE ${_mcp_cm_test_definitions} MCP_BENCH_BUILD_TYPE="$<CONFIG>")
    add_dependencies(mcp_sdk_bench_roundtrip mcp_sdk_test_stdio_subprocess_server mcp_sdk_test_matrix_stdio_server)
    add_test(NAME mcp_sdk_bench_roundtrip COMMAND mcp_sdk_bench_roundtrip --quick)
    set_tests_properties(mcp_sdk_bench_roundtrip
        PROPERTIES
            LABELS "benchmark"
            TIMEOUT 600
    )
endif()
