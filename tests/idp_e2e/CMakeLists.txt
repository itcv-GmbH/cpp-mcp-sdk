# End-to-end runs of the OAuth examples against a real Keycloak (label `idp_e2e`).
#
# Each test creates its own realm in the Keycloak at MCP_SDK_IDP_E2E_KEYCLOAK_URL, starts
# mcp_sdk_example_jwt_resource_server and runs one client example against it; see README.md.
# The Keycloak must already be running (start_keycloak.sh) on a loopback URL.

if(NOT MCP_SDK_BUILD_EXAMPLES OR NOT MCP_SDK_ENABLE_TLS OR NOT MCP_SDK_ENABLE_AUTH)
    message(FATAL_ERROR "MCP_SDK_IDP_E2E_TESTS=ON runs the OAuth examples and needs MCP_SDK_BUILD_EXAMPLES=ON, MCP_SDK_ENABLE_TLS=ON and MCP_SDK_ENABLE_AUTH=ON")
endif()

find_package(Python3 3.9 COMPONENTS Interpreter REQUIRED)
find_program(MCP_SDK_IDP_E2E_OPENSSL openssl REQUIRED)

set(MCP_SDK_IDP_E2E_KEYCLOAK_URL "http://127.0.0.1:8080" CACHE STRING "Loopback URL of the Keycloak the idp_e2e tests configure")

function(mcp_add_idp_e2e_test TEST_NAME SCENARIO)
    add_test(NAME ${TEST_NAME}
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/keycloak_e2e.py" ${SCENARIO}
            --keycloak-url "${MCP_SDK_IDP_E2E_KEYCLOAK_URL}"
            --resource-server "$<TARGET_FILE:mcp_sdk_example_jwt_resource_server>"
            --client-credentials "$<TARGET_FILE:mcp_sdk_example_oauth_client_credentials>"
            --enterprise "$<TARGET_FILE:mcp_sdk_example_enterprise_managed_authorization>"
            --work-dir "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(${TEST_NAME} PROPERTIES LABELS "idp_e2e" TIMEOUT 300)
endfunction()

# OAuth Client Credentials example against Keycloak, tokens verified by the JWT resource server example.
mcp_add_idp_e2e_test(mcp_sdk_idp_e2e_keycloak_client_credentials_secret occ-client-secret)
mcp_add_idp_e2e_test(mcp_sdk_idp_e2e_keycloak_client_credentials_private_key_jwt occ-private-key-jwt)
mcp_add_idp_e2e_test(mcp_sdk_idp_e2e_keycloak_client_credentials_wrong_secret occ-wrong-secret)
mcp_add_idp_e2e_test(mcp_sdk_idp_e2e_keycloak_client_credentials_wrong_audience occ-wrong-audience)

# Enterprise-Managed Authorization example: stand-in enterprise IdP issues the ID-JAG,
# Keycloak (feature identity-assertion-jwt) accepts it as the MCP authorization server.
mcp_add_idp_e2e_test(mcp_sdk_idp_e2e_keycloak_enterprise_id_jag ema-id-jag)
mcp_add_idp_e2e_test(mcp_sdk_idp_e2e_keycloak_enterprise_unknown_user ema-unknown-user)
