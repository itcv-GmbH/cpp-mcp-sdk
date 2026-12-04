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

# Smoke tests: every example runs under ctest (label `examples`), so an example that
# stops working is noticed. The examples that need no peer and end on their own are run
# directly. Names are written out literally, like the other tests.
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

    # The server examples wait for a peer; smoke_test_servers.py is that peer. Needs a
    # Python 3 interpreter (http_server_auth also the openssl command for a throwaway
    # certificate). Not registered on Windows, where the script has not been run.
    find_package(Python3 3.9 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND AND NOT WIN32)
        function(mcp_add_example_server_smoke_test TARGET_NAME MODE)
            add_test(NAME ${TARGET_NAME}
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/smoke_test_servers.py" ${MODE} "$<TARGET_FILE:${TARGET_NAME}>")
            set_tests_properties(${TARGET_NAME} PROPERTIES LABELS "examples" TIMEOUT 120)
        endfunction()

        mcp_add_example_server_smoke_test(mcp_sdk_example_stdio_server stdio)
        mcp_add_example_server_smoke_test(mcp_sdk_example_simple_stdio_server stdio)
        mcp_add_example_server_smoke_test(mcp_sdk_example_dual_transport_server dual)
        find_program(MCP_SDK_EXAMPLES_OPENSSL openssl)
        if(MCP_SDK_ENABLE_TLS AND MCP_SDK_ENABLE_AUTH AND MCP_SDK_EXAMPLES_OPENSSL)
            mcp_add_example_server_smoke_test(mcp_sdk_example_http_server_auth http-auth)
        endif()
    endif()

    # consumer_find_package is a project of its own: it is configured and built against the
    # installed SDK (find_package(mcp_sdk CONFIG)) and then run. The dependencies come from
    # the toolchain file this build was configured with. Skipped for instrumented builds,
    # whose flags a plain consumer does not carry, and for Windows DLL builds, where the
    # consumer would need the DLL next to it.
    if(NOT MCP_SDK_COVERAGE AND NOT MCP_SDK_SANITIZER AND NOT (WIN32 AND BUILD_SHARED_LIBS))
        set(_mcp_sdk_consumer_prefix "${CMAKE_BINARY_DIR}/consumer_find_package/prefix")
        set(_mcp_sdk_consumer_options "-DCMAKE_PREFIX_PATH=${_mcp_sdk_consumer_prefix}")
        if(CMAKE_TOOLCHAIN_FILE)
            # A relative path is resolved like CMake does: against the build tree, then the source tree.
            get_filename_component(_mcp_sdk_consumer_toolchain "${CMAKE_TOOLCHAIN_FILE}" ABSOLUTE BASE_DIR "${CMAKE_BINARY_DIR}")
            if(NOT EXISTS "${_mcp_sdk_consumer_toolchain}")
                get_filename_component(_mcp_sdk_consumer_toolchain "${CMAKE_TOOLCHAIN_FILE}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
            endif()
            list(APPEND _mcp_sdk_consumer_options "-DCMAKE_TOOLCHAIN_FILE=${_mcp_sdk_consumer_toolchain}")
        endif()
        if(CMAKE_BUILD_TYPE)
            list(APPEND _mcp_sdk_consumer_options "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")
        endif()
        set(_mcp_sdk_consumer_generator --build-generator "${CMAKE_GENERATOR}")
        if(CMAKE_GENERATOR_PLATFORM)
            list(APPEND _mcp_sdk_consumer_generator --build-generator-platform "${CMAKE_GENERATOR_PLATFORM}")
        endif()
        if(CMAKE_GENERATOR_TOOLSET)
            list(APPEND _mcp_sdk_consumer_generator --build-generator-toolset "${CMAKE_GENERATOR_TOOLSET}")
        endif()

        add_test(NAME mcp_sdk_example_consumer_find_package_install
            COMMAND "${CMAKE_COMMAND}" --install "${CMAKE_BINARY_DIR}" --prefix "${_mcp_sdk_consumer_prefix}" --config $<CONFIG>)
        add_test(NAME mcp_sdk_example_consumer_find_package
            COMMAND "${CMAKE_CTEST_COMMAND}" --build-and-test
                "${CMAKE_CURRENT_SOURCE_DIR}/consumer_find_package" "${CMAKE_BINARY_DIR}/consumer_find_package/build"
                ${_mcp_sdk_consumer_generator}
                --build-config $<CONFIG>
                --build-noclean
                --build-options ${_mcp_sdk_consumer_options}
                --test-command mcp_sdk_consumer)
        set_tests_properties(mcp_sdk_example_consumer_find_package_install PROPERTIES
            LABELS "examples" TIMEOUT 300 FIXTURES_SETUP mcp_sdk_consumer_prefix)
        set_tests_properties(mcp_sdk_example_consumer_find_package PROPERTIES
            LABELS "examples" TIMEOUT 600 FIXTURES_REQUIRED mcp_sdk_consumer_prefix
            PASS_REGULAR_EXPRESSION "MCP SDK version: ${MCP_CPP_SDK_VERSION}")
    endif()
endif()
