# Tests CMakeLists.txt

# Exclude unit test targets from clang-tidy; keep analysis focused on SDK sources.
set(CMAKE_CXX_CLANG_TIDY "")

find_program(OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
set(TEST_FIXTURES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
set(TEST_CERTS_GENERATED "${TEST_FIXTURES_DIR}/tls-localhost-key.pem")

if(WIN32)
    # On Windows, use PowerShell script to avoid Git Bash path conversion issues
    set(GENERATE_CERTS_CMD powershell -ExecutionPolicy Bypass -File ${TEST_FIXTURES_DIR}/generate_test_certs.ps1
        "-OpenSSLExe" "${OPENSSL_EXECUTABLE}")
else()
    # On Unix-like systems, use bash script
    set(GENERATE_CERTS_CMD bash ${TEST_FIXTURES_DIR}/generate_test_certs.sh "${OPENSSL_EXECUTABLE}")
endif()

add_custom_command(
    OUTPUT ${TEST_CERTS_GENERATED}
    COMMAND ${CMAKE_COMMAND} -E echo "Generating test TLS certificates..."
    COMMAND ${GENERATE_CERTS_CMD}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Generating test TLS certificates for TLS tests"
    VERBATIM
)

add_custom_target(generate_test_certs ALL DEPENDS ${TEST_CERTS_GENERATED})

set(_mcp_catch2_junit_dir "")
if(MCP_SDK_CATCH2_JUNIT_DIR)
    file(TO_CMAKE_PATH "${MCP_SDK_CATCH2_JUNIT_DIR}" _mcp_catch2_junit_dir_raw)
    get_filename_component(_mcp_catch2_junit_dir "${_mcp_catch2_junit_dir_raw}" ABSOLUTE BASE_DIR "${CMAKE_BINARY_DIR}")
    file(MAKE_DIRECTORY "${_mcp_catch2_junit_dir}")
endif()

if(APPLE)
    add_library(mcp_test_macos_quiet_crash_signals OBJECT support/macos_quiet_crash_signals.cpp)
endif()
# Suppressions for thread-sanitizer builds (see the file); a no-op in every other build.
add_library(mcp_test_sanitizer_suppressions OBJECT support/sanitizer_default_suppressions.cpp)
set(_mcp_test_support_objects
    $<$<BOOL:${APPLE}>:$<TARGET_OBJECTS:mcp_test_macos_quiet_crash_signals>>
    $<TARGET_OBJECTS:mcp_test_sanitizer_suppressions>
)

# Helper function to define a test executable
function(mcp_add_test TEST_NAME SOURCE_FILE)
    add_executable(${TEST_NAME} ${SOURCE_FILE} ${_mcp_test_support_objects})
    target_link_libraries(${TEST_NAME}
        PRIVATE
            Catch2::Catch2WithMain
            mcp::sdk
    )
    
    # On Windows with shared libraries, copy DLL to test output directory
    if(WIN32 AND BUILD_SHARED_LIBS)
        add_custom_command(TARGET ${TEST_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:mcp_sdk>
                $<TARGET_FILE_DIR:${TEST_NAME}>
            COMMENT "Copying mcp_sdk.dll to test output directory"
        )
    endif()
    
    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
    # Every suite registered through this helper participates in both per-mode
    # coverage gate runs: either it exercises protocol-era-neutral machinery
    # (jsonrpc/schema/util/detail/auth/transport plumbing, which serves both
    # the legacy and the 2026-07-28 eras), or it is a mixed suite. Suites that
    # genuinely pin behavior to one era override LABELS afterwards, e.g.:
    #   set_tests_properties(<name> PROPERTIES LABELS "<tags>;mode_legacy")
    set_tests_properties(${TEST_NAME} PROPERTIES LABELS "mode_legacy;mode_stateless")
    if(_mcp_catch2_junit_dir)
        set_property(TEST ${TEST_NAME} APPEND PROPERTY ENVIRONMENT
            "BAZEL_TEST=1"
            "XML_OUTPUT_FILE=${_mcp_catch2_junit_dir}/${TEST_NAME}.xml"
        )
    endif()
endfunction()

# Helper function for tests without Catch2 (e.g., smoke tests)
function(mcp_add_test_no_catch2 TEST_NAME SOURCE_FILE)
    add_executable(${TEST_NAME} ${SOURCE_FILE} ${_mcp_test_support_objects})
    target_link_libraries(${TEST_NAME}
        PRIVATE
            mcp::sdk
    )
    
    # On Windows with shared libraries, copy DLL to test output directory
    if(WIN32 AND BUILD_SHARED_LIBS)
        add_custom_command(TARGET ${TEST_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:mcp_sdk>
                $<TARGET_FILE_DIR:${TEST_NAME}>
            COMMENT "Copying mcp_sdk.dll to test output directory"
        )
    endif()
    
    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
    set_tests_properties(${TEST_NAME} PROPERTIES LABELS "mode_legacy")
endfunction()

mcp_add_test_no_catch2(mcp_sdk_test_smoke smoke_test.cpp)
mcp_add_test(mcp_sdk_test_pinned_mirror conformance/test_pinned_mirror.cpp)

mcp_add_test(mcp_sdk_test_conformance_lifecycle conformance/test_lifecycle.cpp)
mcp_add_test(mcp_sdk_test_conformance_capabilities conformance/test_capabilities.cpp)
mcp_add_test(mcp_sdk_test_conformance_stdio_transport conformance/test_stdio_transport.cpp)
mcp_add_test(mcp_sdk_test_conformance_streamable_http_transport conformance/test_streamable_http_transport.cpp)
mcp_add_test(mcp_sdk_test_conformance_legacy_client conformance/test_legacy_client.cpp)
mcp_add_test(mcp_sdk_test_conformance_legacy_server conformance/test_legacy_server.cpp)
# Legacy-era conformance suites: pinned to the legacy handshake/session shape.
foreach(_legacy_conformance IN ITEMS
        mcp_sdk_test_conformance_lifecycle
        mcp_sdk_test_conformance_capabilities
        mcp_sdk_test_conformance_stdio_transport
        mcp_sdk_test_conformance_streamable_http_transport
        mcp_sdk_test_conformance_legacy_client
        mcp_sdk_test_conformance_legacy_server)
    set_tests_properties(${_legacy_conformance} PROPERTIES LABELS "conformance;mode_legacy")
endforeach()
mcp_add_test(mcp_sdk_test_conformance_tasks conformance/test_tasks.cpp)
mcp_add_test(mcp_sdk_test_conformance_authorization conformance/test_authorization.cpp)

# Revision matrix model + executable lane driver (45 lanes over the five
# revisions). Mode-neutral surface: legacy interop lanes run the legacy core;
# modern lanes exercise the -32022/stateless contracts via wire-level fakes.
# Runs in both the legacy and stateless coverage mode profiles.
mcp_add_test(mcp_sdk_test_revision_matrix conformance/revision_matrix_test.cpp)
set_tests_properties(mcp_sdk_test_revision_matrix
    PROPERTIES
        LABELS "conformance;revision_matrix;mode_legacy;mode_stateless"
        TIMEOUT 900
)

# Modern (2026-07-28) protocol-surface conformance scenarios: spec error band,
# _meta keys, resultType, modern HTTP headers, version classification, caching,
# tasks extension, MRTR constants, subscriptions/listen stream seam. Stateless
# mode coverage (wire-level modern contracts; fakes until product dispatch
# lands).
mcp_add_test(mcp_sdk_test_modern_conformance conformance/modern_conformance_test.cpp)
set_tests_properties(mcp_sdk_test_modern_conformance
    PROPERTIES
        LABELS "conformance;modern_conformance;mode_stateless"
        TIMEOUT 300
)

target_compile_definitions(mcp_sdk_test_modern_conformance
    PRIVATE
        MCP_TEST_MATRIX_STDIO_SERVER_PATH="$<TARGET_FILE:mcp_sdk_test_matrix_stdio_server>"
)

# Subprocess stdio fixture for the matrix lanes: a real per-revision server
# (--server-revision <id>) that serves both legacy envelopes and modern-shaped
# requests through Server::handleRequest.
mcp_add_test_no_catch2(mcp_sdk_test_matrix_stdio_server conformance/matrix_stdio_server.cpp)

target_compile_definitions(mcp_sdk_test_revision_matrix
    PRIVATE
        MCP_TEST_MATRIX_STDIO_SERVER_PATH="$<TARGET_FILE:mcp_sdk_test_matrix_stdio_server>"
)

mcp_add_test(mcp_sdk_test_jsonrpc_messages jsonrpc_messages_test.cpp)
mcp_add_test(mcp_sdk_test_jsonrpc_meta jsonrpc_meta_test.cpp)
# _meta parsing is era-neutral JSON-RPC machinery (both revisions carry _meta):
# counts in both coverage modes.
set_tests_properties(mcp_sdk_test_jsonrpc_meta
    PROPERTIES LABELS "jsonrpc;mode_legacy;mode_stateless"
)
mcp_add_test(mcp_sdk_test_jsonrpc_router jsonrpc_router_test.cpp)
mcp_add_test(mcp_sdk_test_jsonrpc_router_concurrency jsonrpc/router_concurrency_test.cpp)
mcp_add_test(mcp_sdk_test_schema_validator schema_validator_test.cpp)
mcp_add_test(mcp_sdk_test_schema_validation schema_validation_test.cpp)
# Era-neutral validator suite (2020-12 loosening applies to both revisions'
# inputSchema/outputSchema): counts in both coverage modes.
set_tests_properties(mcp_sdk_test_schema_validation
    PROPERTIES LABELS "schema;mode_legacy;mode_stateless"
)
mcp_add_test(mcp_sdk_test_schema_builder schema_builder_test.cpp)
mcp_add_test(mcp_sdk_test_lifecycle lifecycle_test.cpp)
mcp_add_test(mcp_sdk_test_detail_initialize_codec detail_initialize_codec_test.cpp)
mcp_add_test(mcp_sdk_test_detail_thread_boundary detail/thread_boundary_test.cpp)
mcp_add_test(mcp_sdk_test_client client_test.cpp)
mcp_add_test(mcp_sdk_test_client_stateless client_stateless_test.cpp)
set_tests_properties(mcp_sdk_test_client_stateless
    PROPERTIES
        LABELS "client;stateless;mode_stateless"
)
mcp_add_test(mcp_sdk_test_client_http_listen client_http_listen_test.cpp)
mcp_add_test(mcp_sdk_test_server server_test.cpp)
mcp_add_test(mcp_sdk_test_server_modern server_modern_test.cpp)
set_tests_properties(mcp_sdk_test_server_modern
    PROPERTIES LABELS "server;mode_stateless"
)
mcp_add_test(mcp_sdk_test_uri_template_matcher uri_template_matcher_test.cpp)
mcp_add_test(mcp_sdk_test_server_factories server_factories_test.cpp)
mcp_add_test(mcp_sdk_test_server_simple_server server_simple_server_test.cpp)
mcp_add_test(mcp_sdk_test_tasks tasks_test.cpp)
# Mixed suite: legacy tasks flow plus the 2026-07-28 tasks extension
# (tasks/update, extension capabilities) - counts in both coverage modes.
set_tests_properties(mcp_sdk_test_tasks
    PROPERTIES LABELS "tasks;mode_legacy;mode_stateless"
)
mcp_add_test(mcp_sdk_test_mrtr mrtr_test.cpp)
set_tests_properties(mcp_sdk_test_mrtr
    PROPERTIES LABELS "mrtr;mode_stateless"
)
mcp_add_test(mcp_sdk_test_runtime_limits runtime_limits_test.cpp)
mcp_add_test(mcp_sdk_test_auth_protected_resource_metadata auth_protected_resource_metadata_test.cpp)
mcp_add_test(mcp_sdk_test_auth_client_registration auth_client_registration_test.cpp)
mcp_add_test(mcp_sdk_test_auth_oauth_client auth_oauth_client_test.cpp)
# Bounded name resolution and HTTP exchange of the authorization requests: the helper is
# private to the library (src/auth/bounded_exchange.hpp).
mcp_add_test(mcp_sdk_test_auth_bounded_exchange auth_bounded_exchange_test.cpp)
target_include_directories(mcp_sdk_test_auth_bounded_exchange PRIVATE "${PROJECT_SOURCE_DIR}/src")
# AU0 OAuth foundation (JOSE, token endpoint client, AS metadata, token provider).
# Built only with MCP_SDK_ENABLE_AUTH, and named under mcp_sdk_test_auth_oauth_client so the
# auth-off CI job's exclusion pattern also covers them.
if(MCP_SDK_ENABLE_AUTH)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jose auth_oauth_client_jose_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_token_endpoint auth_oauth_client_token_endpoint_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_metadata auth_oauth_client_metadata_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_token_provider auth_oauth_client_token_provider_test.cpp)
    set_tests_properties(
        mcp_sdk_test_auth_oauth_client_jose
        mcp_sdk_test_auth_oauth_client_token_endpoint
        mcp_sdk_test_auth_oauth_client_metadata
        mcp_sdk_test_auth_oauth_client_token_provider
        PROPERTIES LABELS "auth;ext;ext_au0;mode_legacy;mode_stateless"
    )
    # OCC client credentials and EMA enterprise-managed authorization (plan sections 6.6, 6.7).
    mcp_add_test(mcp_sdk_test_auth_oauth_client_credentials auth_oauth_client_credentials_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_enterprise auth_oauth_client_enterprise_test.cpp)
    set_tests_properties(mcp_sdk_test_auth_oauth_client_credentials PROPERTIES LABELS "auth;ext;ext_occ;mode_legacy;mode_stateless" TIMEOUT 120)
    set_tests_properties(mcp_sdk_test_auth_oauth_client_enterprise PROPERTIES LABELS "auth;ext;ext_ema;mode_legacy;mode_stateless" TIMEOUT 120)
    # JWV built-in JWT access-token verifier (plan section 6.8). Vectors live in tests/data/jwt.
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_structure auth_oauth_client_jwt_structure_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_signature auth_oauth_client_jwt_signature_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_claims auth_oauth_client_jwt_claims_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_jwks auth_oauth_client_jwt_jwks_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_server auth_oauth_client_jwt_server_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_ported_pyjwt auth_oauth_client_jwt_ported_pyjwt_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_ported_jose auth_oauth_client_jwt_ported_jose_test.cpp)
    mcp_add_test(mcp_sdk_test_auth_oauth_client_jwt_ported_jwtcpp auth_oauth_client_jwt_ported_jwtcpp_test.cpp)
    set(MCP_SDK_JWV_TESTS
        mcp_sdk_test_auth_oauth_client_jwt_structure
        mcp_sdk_test_auth_oauth_client_jwt_signature
        mcp_sdk_test_auth_oauth_client_jwt_claims
        mcp_sdk_test_auth_oauth_client_jwt_jwks
        mcp_sdk_test_auth_oauth_client_jwt_server
        mcp_sdk_test_auth_oauth_client_jwt_ported_pyjwt
        mcp_sdk_test_auth_oauth_client_jwt_ported_jose
        mcp_sdk_test_auth_oauth_client_jwt_ported_jwtcpp
    )
    foreach(jwv_test IN LISTS MCP_SDK_JWV_TESTS)
        target_compile_definitions(${jwv_test} PRIVATE MCP_TEST_JWT_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/jwt")
        set_tests_properties(${jwv_test} PROPERTIES LABELS "auth;ext;ext_jwv;mode_legacy;mode_stateless" TIMEOUT 120)
    endforeach()
    target_compile_definitions(mcp_sdk_test_auth_oauth_client_jwt_jwks PRIVATE MCP_TEST_TLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
endif()
mcp_add_test(mcp_sdk_test_transport_stdio transport_stdio_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_live_stream transport_http_live_stream_test.cpp)

mcp_add_test_no_catch2(mcp_sdk_test_stdio_subprocess_server transport_stdio_subprocess_server.cpp)

target_compile_definitions(mcp_sdk_test_client
    PRIVATE
        MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH="$<TARGET_FILE:mcp_sdk_test_stdio_subprocess_server>"
)

mcp_add_test(mcp_sdk_test_transport_stdio_subprocess transport_stdio_subprocess_test.cpp)

target_compile_definitions(mcp_sdk_test_transport_stdio_subprocess
    PRIVATE
        MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH="$<TARGET_FILE:mcp_sdk_test_stdio_subprocess_server>"
)

mcp_add_test(mcp_sdk_test_transport_http_common transport_http_common_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_common_integration transport_http_common_integration_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_server transport_http_server_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_client transport_http_client_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_sse transport_http_sse_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_headers transport_http_headers_test.cpp)
set_tests_properties(mcp_sdk_test_transport_http_headers
    PROPERTIES LABELS "transport;mode_stateless"
)

mcp_add_test(mcp_sdk_test_transport_http_tls transport_http_tls_test.cpp)
target_compile_definitions(mcp_sdk_test_transport_http_tls
    PRIVATE
        MCP_TEST_TLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)

mcp_add_test(mcp_sdk_test_util_cancellation util_cancellation_test.cpp)
mcp_add_test(mcp_sdk_test_util_progress util_progress_test.cpp)
mcp_add_test(mcp_sdk_test_schema_pinned_schema schema_pinned_schema_test.cpp)
mcp_add_test(mcp_sdk_test_sdk_version sdk_version_test.cpp)
mcp_add_test(mcp_sdk_test_security_crypto_random security_crypto_random_test.cpp)
mcp_add_test(mcp_sdk_test_security_limits security_limits_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_deferred transport_http_deferred_test.cpp)
mcp_add_test(mcp_sdk_test_transport_http_runtime transport_http_runtime_test.cpp)
target_compile_definitions(mcp_sdk_test_transport_http_runtime
    PRIVATE
        MCP_TEST_TLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)
mcp_add_test(mcp_sdk_test_auth_oauth_client_disabled auth_oauth_client_disabled_test.cpp)
mcp_add_test(mcp_sdk_test_detail_ascii detail_ascii_test.cpp)
mcp_add_test(mcp_sdk_test_detail_base64url detail_base64url_test.cpp)
mcp_add_test(mcp_sdk_test_detail_url detail_url_test.cpp)
mcp_add_test(mcp_sdk_test_server_stdio_runner server_stdio_runner_test.cpp)
mcp_add_test(mcp_sdk_test_subscription_registry subscription_registry_test.cpp)
set_tests_properties(mcp_sdk_test_subscription_registry
    PROPERTIES LABELS "subscriptions;mode_stateless"
)
mcp_add_test(mcp_sdk_test_server_streamable_http_runner server_streamable_http_runner_test.cpp)
mcp_add_test(mcp_sdk_test_server_combined_runner server_combined_runner_test.cpp)
mcp_add_test(mcp_sdk_test_transport_threading transport_threading_test.cpp)
mcp_add_test(mcp_sdk_test_concurrency_concurrent_routing concurrency/concurrent_routing_test.cpp)
mcp_add_test(mcp_sdk_test_concurrency_exception_containment concurrency/exception_containment_test.cpp)

mcp_add_test(mcp_sdk_test_concurrency_idempotent_lifecycle concurrency/idempotent_lifecycle_test.cpp)
target_compile_definitions(mcp_sdk_test_concurrency_idempotent_lifecycle
    PRIVATE
        MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH="$<TARGET_FILE:mcp_sdk_test_stdio_subprocess_server>"
)

mcp_add_test(mcp_sdk_test_concurrency_destructor_safety concurrency/destructor_safety_test.cpp)

# Coverage-targeted suites: each concentrates on error/edge branches in one
# product area that the per-mode gate measured as never executed. Content is
# protocol-era-neutral (public API surface, fakes/loopback only), so the
# default mode_legacy;mode_stateless labels apply.
mcp_add_test(mcp_sdk_test_coverage_tasks coverage_tasks_test.cpp)
mcp_add_test(mcp_sdk_test_coverage_prm_auth coverage_prm_auth_test.cpp)
mcp_add_test(mcp_sdk_test_coverage_mrtr_codec coverage_mrtr_codec_test.cpp)
mcp_add_test(mcp_sdk_test_coverage_transport coverage_transport_test.cpp)

target_compile_definitions(mcp_sdk_test_coverage_transport
    PRIVATE
        MCP_TEST_STDIO_SUBPROCESS_HELPER_PATH="$<TARGET_FILE:mcp_sdk_test_stdio_subprocess_server>"
)

mcp_add_test(mcp_sdk_test_coverage_server coverage_server_test.cpp)
mcp_add_test(mcp_sdk_test_coverage_server_infra coverage_server_infra_test.cpp)
mcp_add_test(mcp_sdk_test_coverage_client coverage_client_test.cpp)

# Extension tests. Every test case carries a scenario-id tag recorded in
# tests/extensions/registry/<package>.json. Test names are written out
# literally: tools/checks/check_extension_scenarios.py looks them up here.
function(mcp_add_ext_test TEST_NAME TEST_SOURCE EXT_LABEL)
    mcp_add_test(${TEST_NAME} ${TEST_SOURCE})
    set_tests_properties(${TEST_NAME}
        PROPERTIES
            LABELS "ext;${EXT_LABEL};mode_legacy;mode_stateless"
            TIMEOUT 120
    )
endfunction()

# F1 extension framework (plan section 6.2).
mcp_add_ext_test(mcp_sdk_test_ext_framework_defects ext_framework_defects_test.cpp ext_framework)
target_compile_definitions(mcp_sdk_test_ext_framework_defects
    PRIVATE
        MCP_TEST_MATRIX_STDIO_SERVER_PATH="$<TARGET_FILE:mcp_sdk_test_matrix_stdio_server>"
)
mcp_add_ext_test(mcp_sdk_test_ext_framework_server ext_framework_server_test.cpp ext_framework)
mcp_add_ext_test(mcp_sdk_test_ext_framework_client ext_framework_client_test.cpp ext_framework)
mcp_add_ext_test(mcp_sdk_test_ext_framework_http ext_framework_http_test.cpp ext_framework)

# APP MCP Apps (plan section 6.4). The server suite validates emitted
# `_meta.ui` against the vendored ext-apps stable schema.
mcp_add_ext_test(mcp_sdk_test_ext_apps_server ext_apps_server_test.cpp ext_apps)
mcp_add_ext_test(mcp_sdk_test_ext_apps_client ext_apps_client_test.cpp ext_apps)
set(MCP_TEST_EXT_APPS_SCHEMA "${PROJECT_SOURCE_DIR}/.docs/requirements/ext-specs/ext-apps/stable-298e884e/src/generated/schema.json")
target_compile_definitions(mcp_sdk_test_ext_apps_server PRIVATE MCP_TEST_EXT_APPS_SCHEMA_PATH="${MCP_TEST_EXT_APPS_SCHEMA}")
target_compile_definitions(mcp_sdk_test_ext_apps_client PRIVATE MCP_TEST_EXT_APPS_SCHEMA_PATH="${MCP_TEST_EXT_APPS_SCHEMA}")

# CRD Server Cards (plan section 6.10). The model and client suites read the
# upstream ext-server-card fixtures from the vendored spec directory.
mcp_add_ext_test(mcp_sdk_test_ext_server_card_model ext_server_card_model_test.cpp ext_server_card)
mcp_add_ext_test(mcp_sdk_test_ext_server_card_server ext_server_card_server_test.cpp ext_server_card)
mcp_add_ext_test(mcp_sdk_test_ext_server_card_client ext_server_card_client_test.cpp ext_server_card)
foreach(_crd_suite IN ITEMS mcp_sdk_test_ext_server_card_model mcp_sdk_test_ext_server_card_client)
    target_compile_definitions(${_crd_suite}
        PRIVATE
            MCP_TEST_SERVER_CARD_FIXTURE_DIR="${PROJECT_SOURCE_DIR}/.docs/requirements/ext-specs/ext-server-card/examples/ServerCard"
    )
endforeach()
# Private/local address classification shared by the discovery fetchers.
mcp_add_test(mcp_sdk_test_detail_blocked_address detail_blocked_address_test.cpp)

# SKL Skills extension (plan section 6.9). Built only with MCP_SDK_ENABLE_SKILLS;
# 2026-07-28 results are validated against the vendored ext-skills schema.
if(MCP_SDK_ENABLE_SKILLS)
    mcp_add_ext_test(mcp_sdk_test_ext_skills_frontmatter ext_skills_frontmatter_test.cpp ext_skills)
    mcp_add_ext_test(mcp_sdk_test_ext_skills_server ext_skills_server_test.cpp ext_skills)
    mcp_add_ext_test(mcp_sdk_test_ext_skills_client ext_skills_client_test.cpp ext_skills)
    foreach(_skills_suite IN ITEMS frontmatter server client)
        target_compile_definitions(mcp_sdk_test_ext_skills_${_skills_suite}
            PRIVATE
                MCP_TEST_SKILLS_SCHEMA_PATH="${PROJECT_SOURCE_DIR}/.docs/requirements/ext-specs/ext-skills/schema/beta/schema.json"
        )
    endforeach()
endif()

# TSK tasks extension (plan section 6.3).
mcp_add_ext_test(mcp_sdk_test_ext_tasks_wire ext_tasks_wire_test.cpp ext_tasks)
mcp_add_ext_test(mcp_sdk_test_ext_tasks_server ext_tasks_server_test.cpp ext_tasks)
mcp_add_ext_test(mcp_sdk_test_ext_tasks_client ext_tasks_client_test.cpp ext_tasks)

# Subprocess stdio fixture for the CM-10 stdio witness: a real server whose
# "ask" tool awaits the client's sampling reply (concurrency/stdio_model_test.cpp).
mcp_add_test_no_catch2(mcp_sdk_test_concurrency_sampling_server concurrency/stdio_sampling_server.cpp)

include(concurrency/cm_tests.cmake)

# The schema reference-graph fuzzer (perf/README.md): a tool, run by hand, not a test.
if(MCP_SDK_SCHEMA_FUZZ AND NOT WIN32)
    add_executable(mcp_sdk_schema_fuzz perf/schema_fuzz.cpp)
    target_link_libraries(mcp_sdk_schema_fuzz PRIVATE mcp::sdk)
endif()

if(MCP_SDK_INTEGRATION_TESTS)
    add_subdirectory(integration)
endif()
if(MCP_SDK_CONFORMANCE_TESTS)
    add_subdirectory(conformance_official)
endif()
if(MCP_SDK_TS_INTEROP_TESTS)
    add_subdirectory(interop_ts)
endif()
if(MCP_SDK_IDP_E2E_TESTS)
    add_subdirectory(idp_e2e)
endif()
