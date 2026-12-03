# Examples CMakeLists.txt

add_executable(mcp_sdk_example_minimal minimal_example.cpp)

target_link_libraries(mcp_sdk_example_minimal
    PRIVATE
        mcp::sdk
)

# On Windows with shared libraries, copy DLL to example output directory
if(WIN32 AND BUILD_SHARED_LIBS)
    add_custom_command(TARGET mcp_sdk_example_minimal POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:mcp_sdk>
            $<TARGET_FILE_DIR:mcp_sdk_example_minimal>
        COMMENT "Copying mcp_sdk.dll to example output directory"
    )
endif()

add_subdirectory(stdio_server)
add_subdirectory(simple_stdio_server)
add_subdirectory(bidirectional_sampling_elicitation)
add_subdirectory(dual_transport_server)
add_subdirectory(http_listen_example)

# Extension examples. Each extension is off at run time until the example enables it.
add_subdirectory(tasks_extension)
add_subdirectory(apps_extension)
add_subdirectory(server_card)

if(MCP_SDK_ENABLE_SKILLS)
    add_subdirectory(skills_extension)
endif()

if(MCP_SDK_ENABLE_TLS AND MCP_SDK_ENABLE_AUTH)
    add_subdirectory(http_server_auth)
    add_subdirectory(http_client_auth)
    add_subdirectory(oauth_client_credentials)
    add_subdirectory(enterprise_managed_authorization)
    add_subdirectory(jwt_resource_server)
endif()

# Smoke tests: the examples that need no peer and end on their own run under
# ctest (label `examples`), so an example that stops working is noticed.
# Names are written out literally, like the other tests.
if(MCP_SDK_BUILD_TESTS)
    function(mcp_add_example_smoke_test TARGET_NAME)
        add_test(NAME ${TARGET_NAME} COMMAND ${TARGET_NAME})
        set_tests_properties(${TARGET_NAME} PROPERTIES LABELS "examples" TIMEOUT 120)
    endfunction()

    mcp_add_example_smoke_test(mcp_sdk_example_minimal)
    mcp_add_example_smoke_test(mcp_sdk_example_bidirectional_sampling_elicitation)
    mcp_add_example_smoke_test(mcp_sdk_example_http_listen)
    mcp_add_example_smoke_test(mcp_sdk_example_tasks_extension)
    mcp_add_example_smoke_test(mcp_sdk_example_apps_extension)
    mcp_add_example_smoke_test(mcp_sdk_example_server_card)
    if(MCP_SDK_ENABLE_SKILLS)
        mcp_add_example_smoke_test(mcp_sdk_example_skills_extension)
    endif()
    if(MCP_SDK_ENABLE_TLS AND MCP_SDK_ENABLE_AUTH)
        mcp_add_example_smoke_test(mcp_sdk_example_http_client_auth)
    endif()
endif()
