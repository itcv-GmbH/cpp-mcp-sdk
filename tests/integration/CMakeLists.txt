# Integration tests that exercise interop against a pinned reference SDK.

find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(MCP_SDK_INTEGRATION_PYTHON_SETUP_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup_reference_python_sdk.py")
set(MCP_SDK_INTEGRATION_PYTHON_REQUIREMENTS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_requirements.txt")
set(MCP_SDK_INTEGRATION_PYTHON_VENV_DIR "${CMAKE_CURRENT_BINARY_DIR}/python-venv")

set(MCP_SDK_INTEGRATION_PYTHON_V2_REQUIREMENTS "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_requirements_v2.txt")
set(MCP_SDK_INTEGRATION_PYTHON_V2_VENV_DIR "${CMAKE_CURRENT_BINARY_DIR}/python-v2-venv")

if(WIN32)
    set(MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE "${MCP_SDK_INTEGRATION_PYTHON_VENV_DIR}/Scripts/python.exe")
else()
    set(MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE "${MCP_SDK_INTEGRATION_PYTHON_VENV_DIR}/bin/python")
endif()

if(WIN32)
    set(MCP_SDK_INTEGRATION_PYTHON_V2_EXECUTABLE "${MCP_SDK_INTEGRATION_PYTHON_V2_VENV_DIR}/Scripts/python.exe")
else()
    set(MCP_SDK_INTEGRATION_PYTHON_V2_EXECUTABLE "${MCP_SDK_INTEGRATION_PYTHON_V2_VENV_DIR}/bin/python")
endif()

add_executable(mcp_sdk_test_integration_cpp_server cpp_server_fixture.cpp)

target_link_libraries(mcp_sdk_test_integration_cpp_server
    PRIVATE
        mcp::sdk
)

add_executable(mcp_sdk_test_integration_cpp_client cpp_client_fixture.cpp)

target_link_libraries(mcp_sdk_test_integration_cpp_client
    PRIVATE
        mcp::sdk
)

add_executable(mcp_sdk_test_integration_cpp_server_modern cpp_server_modern_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_server_modern PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_client_modern cpp_client_modern_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_client_modern PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_stdio_server cpp_stdio_server_fixture.cpp)

target_link_libraries(mcp_sdk_test_integration_cpp_stdio_server
    PRIVATE
        mcp::sdk
)

# HTTP server fixtures
add_executable(mcp_sdk_test_integration_cpp_server_utilities cpp_server_utilities_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_server_utilities PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_server_resources_advanced cpp_server_resources_advanced_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_server_resources_advanced PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_server_roots cpp_server_roots_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_server_roots PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_server_tasks cpp_server_tasks_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_server_tasks PRIVATE mcp::sdk)

# STDIO server fixtures
add_executable(mcp_sdk_test_integration_cpp_stdio_server_utilities cpp_stdio_server_utilities_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_stdio_server_utilities PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_stdio_server_resources_advanced cpp_stdio_server_resources_advanced_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_stdio_server_resources_advanced PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_stdio_server_roots cpp_stdio_server_roots_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_stdio_server_roots PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_stdio_server_tasks cpp_stdio_server_tasks_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_stdio_server_tasks PRIVATE mcp::sdk)

# C++ client fixtures
add_executable(mcp_sdk_test_integration_cpp_client_utilities cpp_client_utilities_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_client_utilities PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_client_resources_advanced cpp_client_resources_advanced_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_client_resources_advanced PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_client_roots cpp_client_roots_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_client_roots PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_client_tasks cpp_client_tasks_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_client_tasks PRIVATE mcp::sdk)

# Extension interop fixtures (Python reference SDK v2, lane L3)
add_executable(mcp_sdk_test_integration_cpp_server_extensions cpp_server_extensions_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_server_extensions PRIVATE mcp::sdk)

add_executable(mcp_sdk_test_integration_cpp_client_extensions cpp_client_extensions_fixture.cpp)
target_link_libraries(mcp_sdk_test_integration_cpp_client_extensions PRIVATE mcp::sdk)

if(MCP_SDK_ENABLE_AUTH)
    add_executable(mcp_sdk_test_integration_cpp_resource_server_jwt cpp_resource_server_jwt_fixture.cpp)
    target_link_libraries(mcp_sdk_test_integration_cpp_resource_server_jwt PRIVATE mcp::sdk)

    add_executable(mcp_sdk_test_integration_cpp_client_oauth cpp_client_oauth_fixture.cpp)
    target_link_libraries(mcp_sdk_test_integration_cpp_client_oauth PRIVATE mcp::sdk)
endif()

add_test(
    NAME mcp_sdk_integration_reference_setup_python_sdk
    COMMAND
        "${Python3_EXECUTABLE}"
        "${MCP_SDK_INTEGRATION_PYTHON_SETUP_SCRIPT}"
        --venv
        "${MCP_SDK_INTEGRATION_PYTHON_VENV_DIR}"
        --requirements
        "${MCP_SDK_INTEGRATION_PYTHON_REQUIREMENTS}"
)

set_tests_properties(
    mcp_sdk_integration_reference_setup_python_sdk
    PROPERTIES
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_server
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_server.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_server
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_cpp_client_to_reference_server
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpp_client_to_reference_server.py"
        --cpp-client
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client>"
        --reference-server-script
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_server.py"
)

set_tests_properties(
    mcp_sdk_integration_reference_cpp_client_to_reference_server
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_cpp_client_to_reference_server_utilities
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpp_client_to_reference_server_utilities.py"
        --cpp-client
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_utilities>"
        --reference-server-script
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_server.py"
)

set_tests_properties(
    mcp_sdk_integration_reference_cpp_client_to_reference_server_utilities
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_cpp_client_to_reference_server_resources_advanced
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpp_client_to_reference_server_resources_advanced.py"
        --cpp-client
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_resources_advanced>"
        --reference-server-script
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_server.py"
)

set_tests_properties(
    mcp_sdk_integration_reference_cpp_client_to_reference_server_resources_advanced
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_cpp_client_to_reference_server_roots
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpp_client_to_reference_server_roots.py"
        --cpp-client
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_roots>"
        --reference-server-script
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_server.py"
)

set_tests_properties(
    mcp_sdk_integration_reference_cpp_client_to_reference_server_roots
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_cpp_client_to_reference_server_tasks
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpp_client_to_reference_server_tasks.py"
        --cpp-client
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_tasks>"
        --reference-server-script
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_server.py"
)

set_tests_properties(
    mcp_sdk_integration_reference_cpp_client_to_reference_server_tasks
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_stdio_server
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_stdio_server.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_stdio_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_stdio_server
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_coverage_gate
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_coverage_gate.py"
        --coverage-file
        "${CMAKE_CURRENT_SOURCE_DIR}/COVERAGE.md"
)

set_tests_properties(
    mcp_sdk_integration_reference_coverage_gate
    PROPERTIES
        LABELS "integration;integration_reference"
        TIMEOUT 60
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
)

# Python reference client to C++ HTTP server tests (utilities)
# Uses base fixture as utilities fixture has internal initialization issues
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_server_utilities
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_server_utilities.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_server_utilities
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ HTTP server tests (resources advanced)
# Uses base fixture as resources_advanced fixture has internal initialization issues
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_server_resources_advanced
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_server_resources_advanced.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_server_resources_advanced
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ HTTP server tests (roots)
# Uses base fixture as roots fixture has internal initialization issues
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_server_roots
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_server_roots.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_server_roots
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ HTTP server tests (tasks)
# Uses base fixture as tasks fixture has internal initialization issues
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_server_tasks
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_server_tasks.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_server_tasks
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ STDIO server tests (utilities)
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_stdio_server_utilities
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_stdio_server_utilities.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_stdio_server_utilities>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_stdio_server_utilities
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ STDIO server tests (resources advanced)
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_stdio_server_resources_advanced
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_stdio_server_resources_advanced.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_stdio_server_resources_advanced>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_stdio_server_resources_advanced
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ STDIO server tests (roots)
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_stdio_server_roots
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_stdio_server_roots.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_stdio_server>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_stdio_server_roots
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

# Python reference client to C++ STDIO server tests (tasks)
add_test(
    NAME mcp_sdk_integration_reference_client_to_cpp_stdio_server_tasks
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_client_to_cpp_stdio_server_tasks.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_stdio_server_tasks>"
)

set_tests_properties(
    mcp_sdk_integration_reference_client_to_cpp_stdio_server_tasks
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_setup_python_v2_sdk
    COMMAND
        "${Python3_EXECUTABLE}"
        "${MCP_SDK_INTEGRATION_PYTHON_SETUP_SCRIPT}"
        --venv
        "${MCP_SDK_INTEGRATION_PYTHON_V2_VENV_DIR}"
        --requirements
        "${MCP_SDK_INTEGRATION_PYTHON_V2_REQUIREMENTS}"
)

set_tests_properties(
    mcp_sdk_integration_reference_setup_python_v2_sdk
    PROPERTIES
        LABELS "integration;integration_reference;integration_reference_v2"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_v2_client_to_cpp_server
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_V2_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/reference_v2_client_to_cpp_server.py"
        --cpp-server
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server_modern>"
)

set_tests_properties(
    mcp_sdk_integration_reference_v2_client_to_cpp_server
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_v2_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference;integration_reference_v2"
        TIMEOUT 300
)

add_test(
    NAME mcp_sdk_integration_reference_cpp_client_to_v2_server
    COMMAND
        "${MCP_SDK_INTEGRATION_PYTHON_V2_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpp_client_to_reference_v2_server.py"
        --cpp-client
        "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_modern>"
        --reference-server-script
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_server_v2.py"
)

set_tests_properties(
    mcp_sdk_integration_reference_cpp_client_to_v2_server
    PROPERTIES
        DEPENDS mcp_sdk_integration_reference_setup_python_v2_sdk
        ENVIRONMENT "PYTHONUNBUFFERED=1"
        LABELS "integration;integration_reference;integration_reference_v2"
        TIMEOUT 300
)

# Extension interop against the Python reference SDK v2 (lane L3; scenarios in
# tests/extensions/registry/*_l3.json). Gating tests carry the integration labels. Known gaps
# carry only the non-gating label `reference_gap` (not matched by `ctest -L integration`); each
# one names the side at fault in its failure message and in COVERAGE.md.
set(MCP_SDK_INTEGRATION_EXT_GATING_LABELS "integration;integration_reference;integration_reference_v2;integration_reference_ext")
set(MCP_SDK_INTEGRATION_EXT_GAP_LABELS "reference_gap")
set(MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS
    --cpp-server "$<TARGET_FILE:mcp_sdk_test_integration_cpp_server_extensions>"
    --cpp-client "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_extensions>"
    --python-server-script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_extensions_server_v2.py"
)

function(mcp_add_reference_v2_ext_test name script scenario labels)
    add_test(
        NAME ${name}
        COMMAND
            "${MCP_SDK_INTEGRATION_PYTHON_V2_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/${script}"
            --scenario ${scenario}
            ${ARGN}
    )
    set_tests_properties(
        ${name}
        PROPERTIES
            DEPENDS mcp_sdk_integration_reference_setup_python_v2_sdk
            ENVIRONMENT "PYTHONUNBUFFERED=1"
            LABELS "${labels}"
            TIMEOUT 300
    )
endfunction()

# Extension framework (F1): an arbitrary extension id negotiated in both directions.
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_framework_python_client_modern
    ext_framework_interop.py python-client-modern "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_framework_python_client_legacy
    ext_framework_interop.py python-client-legacy "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_framework_cpp_client_modern
    ext_framework_interop.py cpp-client-modern "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_framework_cpp_client_legacy
    ext_framework_interop.py cpp-client-legacy "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
# Known gaps, Python side (plan deviation DEV-2): python-sdk#3776 (mcp 2.2.0 omits
# capabilities.extensions from initialize; fixed on main, unreleased) and a
# stateless_http=True server that does not pass the initialize capabilities to later legacy
# requests. No upstream issue covers the second case; python-sdk#3800 (open) is related but
# reports the 2026-07-28 per-request path.
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_framework_cpp_client_legacy_server_advertisement
    ext_framework_interop.py cpp-client-legacy-server-advertisement "${MCP_SDK_INTEGRATION_EXT_GAP_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_framework_cpp_client_legacy_stateless_server
    ext_framework_interop.py cpp-client-legacy-stateless-server "${MCP_SDK_INTEGRATION_EXT_GAP_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})

# MCP Apps (APP).
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_apps_python_client_modern
    ext_apps_interop.py python-client-modern "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_apps_python_client_legacy
    ext_apps_interop.py python-client-legacy "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_apps_cpp_client_modern
    ext_apps_interop.py cpp-client-modern "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_apps_cpp_client_legacy
    ext_apps_interop.py cpp-client-legacy "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
# Known gaps, Python side: python-sdk#3776 and the legacy-on-stateless case described above
# (plan deviation DEV-2).
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_apps_cpp_client_legacy_server_advertisement
    ext_apps_interop.py cpp-client-legacy-server-advertisement "${MCP_SDK_INTEGRATION_EXT_GAP_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})
mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_apps_cpp_client_legacy_stateless_server
    ext_apps_interop.py cpp-client-legacy-stateless-server "${MCP_SDK_INTEGRATION_EXT_GAP_LABELS}" ${MCP_SDK_INTEGRATION_EXT_FIXTURE_ARGUMENTS})

# Auth extensions (OCC, EMA) and the built-in JWT verifier (JWV), against the test-owned
# authorization server in python/oauth_test_server.py.
if(MCP_SDK_ENABLE_AUTH)
    set(MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS
        --cpp-resource-server "$<TARGET_FILE:mcp_sdk_test_integration_cpp_resource_server_jwt>"
        --cpp-client "$<TARGET_FILE:mcp_sdk_test_integration_cpp_client_oauth>"
        --python-resource-server-script "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/reference_python_resource_server_v2.py"
    )
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_python_client_credentials_basic
        ext_auth_interop.py python-client-credentials-basic "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_python_private_key_jwt
        ext_auth_interop.py python-private-key-jwt "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_python_identity_assertion
        ext_auth_interop.py python-identity-assertion "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_resource_server_negatives
        ext_auth_interop.py cpp-resource-server-negatives "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_resource_server_jwks_rotation
        ext_auth_interop.py cpp-resource-server-jwks-rotation "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_client_credentials
        ext_auth_interop.py cpp-client-credentials "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_client_expired_token
        ext_auth_interop.py cpp-client-expired-token "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_client_insufficient_scope
        ext_auth_interop.py cpp-client-insufficient-scope "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_client_enterprise
        ext_auth_interop.py cpp-client-enterprise "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
    # Authorization failures of the client's first request (the start-up server/discover
    # probe) reach the application: 401/403 with their status, a refused token exchange typed.
    mcp_add_reference_v2_ext_test(mcp_sdk_integration_reference_v2_ext_auth_cpp_client_auth_failure_reporting
        ext_auth_interop.py cpp-client-auth-failure-reporting "${MCP_SDK_INTEGRATION_EXT_GATING_LABELS}" ${MCP_SDK_INTEGRATION_EXT_AUTH_ARGUMENTS})
endif()
