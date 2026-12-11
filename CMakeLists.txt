cmake_minimum_required(VERSION 3.16)

file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" MCP_CPP_SDK_VERSION)
string(STRIP "${MCP_CPP_SDK_VERSION}" MCP_CPP_SDK_VERSION)
if(NOT MCP_CPP_SDK_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must contain a semantic version like 0.2.0")
endif()

project(mcp_cpp_sdk
    VERSION ${MCP_CPP_SDK_VERSION}
    DESCRIPTION "Model Context Protocol SDK for C++"
    LANGUAGES CXX
)

# Set C++17 standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# MSVC-specific flags
if(MSVC)
    # Enable /bigobj to handle large object files
    add_compile_options(/bigobj)
    # Asio gates the expression-SFINAE trait deduction (BOOST_ASIO_HAS_WORKING_
    # EXPRESSION_SFINAE) on MSVC to C++20 mode (asio detail/config.hpp). The SDK's
    # library and tests are C++17, where every detection trait falls back to the
    # user-specialisation path - empty for the SDK's executors - and their
    # conversion to boost::asio::any_io_executor is SFINAE-rejected (MSVC-only
    # C2440, pipelines 32671/32677). VS2022 (19.4x) handles the expression SFINAE
    # the deduced traits use - the path GCC and Clang take in C++17 - so force it
    # on for every target: the trait results must not vary between TUs (ODR).
    add_compile_definitions(BOOST_ASIO_HAS_WORKING_EXPRESSION_SFINAE=1)
    # C++ standard is controlled per-target via CMAKE_CXX_STANDARD /
    # target CXX_STANDARD properties; a hard-coded /std: flag here would
    # override per-target standards (e.g. examples built at C++20).
endif()

# Include options before anything else
include(cmake/Options.cmake)

# Code coverage instrumentation (MCP_SDK_COVERAGE, default OFF)
include(cmake/Coverage.cmake)

# Sanitizer instrumentation (MCP_SDK_SANITIZER, default none)
include(cmake/Sanitizers.cmake)

# Set default build type if not specified (single-config generators)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

# Include dependencies configuration
include(cmake/Dependencies.cmake)

# Enable clang-tidy during build if available
if(MCP_SDK_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy)
    if(CLANG_TIDY_EXE)
        message(STATUS "clang-tidy found: ${CLANG_TIDY_EXE}")
        # Note: --exclude-header-filter requires clang-tidy 18+
        # We use --header-filter to only analyze project headers
        set(CMAKE_CXX_CLANG_TIDY
            "${CLANG_TIDY_EXE}"
            "--header-filter=^(.*/)?(src|include)/.*"
            # The zircon name is a deprecated alias; keep its replacement active.
            "--checks=-zircon-temporary-objects,fuchsia-temporary-objects"
            "--extra-arg-before=--driver-mode=g++"
        )
    else()
        message(WARNING "clang-tidy not found - static analysis disabled")
    endif()
endif()

# Create the main SDK library
add_library(mcp_sdk)
add_library(mcp::sdk ALIAS mcp_sdk)

# Coverage report/gate targets (MCP_SDK_COVERAGE=ON only)
if(MCP_SDK_COVERAGE)
    mcp_sdk_add_coverage_targets(mcp_sdk)
endif()

set(MCP_SDK_SOURCES
    src/jsonrpc/messages.cpp
    src/jsonrpc/meta.cpp
    src/jsonrpc/responder.cpp
    src/jsonrpc/response_factories.cpp
    src/jsonrpc/router.cpp
    src/auth/client_registration.cpp
    src/auth/loopback_receiver.cpp
    src/auth/protected_resource_metadata.cpp
    src/client/client.cpp
    src/client/client_core.cpp
    src/client/client_dispatch.cpp
    src/client/client_inbound_handlers.cpp
    src/client/client_operations.cpp
    src/client/client_protocol_mode.cpp
    src/client/client_result_parsing.cpp
    src/client/client_subscriptions.cpp
    src/client/stdio_client_transport.cpp
    src/detail/async_scope.cpp
    src/detail/cancel_source.cpp
    src/runtime/reader_thread.cpp
    src/runtime/runtime.cpp
    src/ext/extension_registry.cpp
    src/lifecycle/session.cpp
    src/detail/initialize_codec.cpp
    src/detail/input_request_validation.cpp
    src/mrtr/codec.cpp
    src/mrtr/input_fetcher.cpp
    src/mrtr/round.cpp
    src/security/crypto_random.cpp
    src/server/detail/helpers.cpp
    src/server/detail/list_handler_helpers.cpp
    src/server/detail/uri_template_matcher.cpp
    src/server/server.cpp
    src/server/resource_content.cpp
    src/server/server_core_handlers.cpp
    src/server/server_prompts.cpp
    src/server/server_resources.cpp
    src/server/server_subscriptions.cpp
    src/server/server_task_workers.cpp
    src/server/server_tools.cpp
    src/server/simple_server.cpp
    src/server/subscription.cpp
    src/server/stdio_runner.cpp
    src/server/streamable_http_runner.cpp
    src/server/combined_runner.cpp
    src/schema/validator.cpp
    src/transport/http/client.cpp
    src/transport/http/http_client_runtime.cpp
    src/transport/http/http_server_runtime.cpp
    src/transport/http/server.cpp
    src/transport/http/streamable_http_server_authorization.cpp
    src/transport/http/streamable_http_server_legacy.cpp
    src/transport/http/streamable_http_server_post.cpp
    src/transport/http/streamable_http_server_streams.cpp
    src/transport/http/sse_stream_channel.cpp
    src/transport/stdio.cpp
    src/transport/posix_io.cpp
    src/transport/streamable_http_client_transport.cpp
    src/util/tasks.cpp
    src/sdk/version.cpp
    # TSK tasks extension (plan section 6.3)
    src/server/tool_task_context.cpp
    src/client/task_handle.cpp
    # APP: MCP Apps extension (plan section 6.4).
    src/ext/apps/apps_client.cpp
    src/ext/apps/apps_server.cpp
    src/ext/apps/ui_meta.cpp
    # CRD Server Cards (plan section 6.10).
    src/ext/server_card/server_card.cpp
    src/ext/server_card/server_card_client.cpp
    src/ext/server_card/server_card_publisher.cpp
    # OCC client credentials and EMA enterprise-managed authorization providers (plan
    # sections 6.6 and 6.7). Built in both auth modes: they reach token endpoints only
    # through the token endpoint client, which throws its "disabled" error when auth is OFF.
    src/auth/resource_authorization_session.cpp
    src/auth/oauth_client_credentials_provider.cpp
    src/auth/enterprise_managed_authorization_provider.cpp
    src/auth/authorization_extensions.cpp
)

if(MCP_SDK_ENABLE_AUTH)
    list(APPEND MCP_SDK_SOURCES
        src/auth/oauth_client.cpp
        src/auth/oauth_token_endpoint.cpp
        src/auth/jose/jose.cpp
    )
else()
    list(APPEND MCP_SDK_SOURCES
        src/auth/oauth_client_disabled.cpp
        src/auth/oauth_token_endpoint_disabled.cpp
        src/auth/jose/jose_disabled.cpp
    )
endif()

# SKL: Skills extension (io.modelcontextprotocol/skills, plan section 6.9).
# Compiled only with MCP_SDK_ENABLE_SKILLS; yaml-cpp is linked PRIVATE.
set(MCP_SDK_REQUIRES_YAML_CPP OFF)
if(MCP_SDK_ENABLE_SKILLS)
    list(APPEND MCP_SDK_SOURCES
        src/ext/skills/skill.cpp
        src/ext/skills/skill_catalog.cpp
        src/ext/skills/skill_markdown.cpp
        src/ext/skills/skill_uri.cpp
        src/ext/skills/skills_client.cpp
        src/ext/skills/skills_server.cpp
    )
    target_link_libraries(mcp_sdk PRIVATE yaml-cpp::yaml-cpp)
    # A static mcp_sdk names its PRIVATE dependencies in its link interface.
    if(NOT BUILD_SHARED_LIBS)
        set(MCP_SDK_REQUIRES_YAML_CPP ON)
    endif()
endif()
target_compile_definitions(mcp_sdk PUBLIC MCP_SDK_ENABLE_SKILLS=$<BOOL:${MCP_SDK_ENABLE_SKILLS}>)

# JWV built-in JWT access-token verifier (plan section 6.8). Compiled out with auth, like
# the OAuth foundation: the stub fails every entry point.
if(MCP_SDK_ENABLE_AUTH)
    list(APPEND MCP_SDK_SOURCES
        src/auth/jwt_access_token_verifier.cpp
        src/auth/jwt_jwks_cache.cpp
        src/auth/jwt_key_set.cpp
        src/auth/jwt_strict_json.cpp
    )
else()
    list(APPEND MCP_SDK_SOURCES
        src/auth/jwt_disabled.cpp
    )
endif()

target_sources(mcp_sdk PRIVATE ${MCP_SDK_SOURCES})

# Embed the pinned MCP protocol schemas (one per protocol era) as C++ string
# chunks so the library validates against the authoritative local mirrors
# without any file or network dependency at runtime.
function(mcp_embed_pinned_schema SCHEMA_FILE CHUNKS_VAR FILE_VAR)
    if(NOT EXISTS "${SCHEMA_FILE}")
        message(FATAL_ERROR "Pinned MCP schema file not found at: ${SCHEMA_FILE}")
    endif()

    file(READ "${SCHEMA_FILE}" MCP_EMBEDDED_SCHEMA_JSON)

    string(LENGTH "${MCP_EMBEDDED_SCHEMA_JSON}" MCP_EMBEDDED_SCHEMA_JSON_LENGTH)
    set(MCP_EMBEDDED_SCHEMA_JSON_CHUNKS "")

    set(MCP_EMBEDDED_SCHEMA_CHUNK_SIZE 16384)
    set(MCP_EMBEDDED_SCHEMA_POS 0)

    while(MCP_EMBEDDED_SCHEMA_POS LESS "${MCP_EMBEDDED_SCHEMA_JSON_LENGTH}")
        math(EXPR MCP_EMBEDDED_SCHEMA_CHUNK_LEN "${MCP_EMBEDDED_SCHEMA_CHUNK_SIZE}")
        math(EXPR MCP_EMBEDDED_SCHEMA_END "${MCP_EMBEDDED_SCHEMA_POS} + ${MCP_EMBEDDED_SCHEMA_CHUNK_LEN}")
        if(MCP_EMBEDDED_SCHEMA_END GREATER "${MCP_EMBEDDED_SCHEMA_JSON_LENGTH}")
            math(EXPR MCP_EMBEDDED_SCHEMA_CHUNK_LEN "${MCP_EMBEDDED_SCHEMA_JSON_LENGTH} - ${MCP_EMBEDDED_SCHEMA_POS}")
            set(MCP_EMBEDDED_SCHEMA_END "${MCP_EMBEDDED_SCHEMA_JSON_LENGTH}")
        endif()
        string(SUBSTRING "${MCP_EMBEDDED_SCHEMA_JSON}" "${MCP_EMBEDDED_SCHEMA_POS}" "${MCP_EMBEDDED_SCHEMA_CHUNK_LEN}" MCP_EMBEDDED_SCHEMA_CHUNK)
        set(MCP_EMBEDDED_SCHEMA_JSON_CHUNKS "${MCP_EMBEDDED_SCHEMA_JSON_CHUNKS}\n  R\"__chunk__(${MCP_EMBEDDED_SCHEMA_CHUNK})__chunk__\"")
        math(EXPR MCP_EMBEDDED_SCHEMA_POS "${MCP_EMBEDDED_SCHEMA_POS} + ${MCP_EMBEDDED_SCHEMA_CHUNK_LEN}")
    endwhile()

    set(${CHUNKS_VAR} "${MCP_EMBEDDED_SCHEMA_JSON_CHUNKS}" PARENT_SCOPE)
    set(${FILE_VAR} "${SCHEMA_FILE}" PARENT_SCOPE)
endfunction()

set(MCP_SDK_PINNED_MCP_SCHEMA_FILE "${CMAKE_CURRENT_SOURCE_DIR}/.docs/requirements/mcp-spec-2025-11-25/schema/schema.json")
mcp_embed_pinned_schema("${MCP_SDK_PINNED_MCP_SCHEMA_FILE}" MCP_SDK_PINNED_MCP_SCHEMA_JSON_CHUNKS MCP_SDK_PINNED_MCP_SCHEMA_FILE)

set(MCP_SDK_PINNED_MODERN_MCP_SCHEMA_FILE "${CMAKE_CURRENT_SOURCE_DIR}/.docs/requirements/mcp-spec-2026-07-28/schema/schema.json")
mcp_embed_pinned_schema("${MCP_SDK_PINNED_MODERN_MCP_SCHEMA_FILE}" MCP_SDK_PINNED_MODERN_MCP_SCHEMA_JSON_CHUNKS MCP_SDK_PINNED_MODERN_MCP_SCHEMA_FILE)

# Vendored io.modelcontextprotocol/tasks extension schema (ext-tasks v0.2.3,
# see .docs/requirements/ext-specs/MANIFEST.md): task messages and results are
# validated against it.
set(MCP_SDK_PINNED_TASKS_EXTENSION_SCHEMA_FILE "${CMAKE_CURRENT_SOURCE_DIR}/.docs/requirements/ext-specs/ext-tasks/schema/2026-07-28/schema.json")
mcp_embed_pinned_schema("${MCP_SDK_PINNED_TASKS_EXTENSION_SCHEMA_FILE}" MCP_SDK_PINNED_TASKS_EXTENSION_SCHEMA_JSON_CHUNKS MCP_SDK_PINNED_TASKS_EXTENSION_SCHEMA_FILE)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/schema/pinned_schema_data.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/src/schema/pinned_schema_data.cpp"
    @ONLY
)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/version_config.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/include/mcp/sdk/version_config.hpp"
    @ONLY
)

target_sources(mcp_sdk
    PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/generated/src/schema/pinned_schema_data.cpp"
)

set(MCP_SDK_REQUIRES_OPENSSL OFF)

# Boost.System is header-only since 1.69, but we link for compatibility with older versions
# Boost.Filesystem requires linking unless using std::filesystem (C++17)
# For Boost 1.71+, we check if filesystem target exists
if(TARGET Boost::filesystem)
    set(MCP_SDK_BOOST_FILESYSTEM_AVAILABLE ON)
else()
    set(MCP_SDK_BOOST_FILESYSTEM_AVAILABLE OFF)
endif()

target_link_libraries(mcp_sdk
    PUBLIC
        Boost::asio
        jsoncons
)

# Boost.System and Boost.Filesystem are transitively provided by Boost::asio and Boost::beast.
# Explicit linking causes duplicate library warnings with shared builds, so we rely on transitive deps.

if(WIN32)
    target_link_libraries(mcp_sdk PUBLIC bcrypt)
endif()

if(MCP_SDK_ENABLE_TLS OR MCP_SDK_ENABLE_AUTH)
    target_link_libraries(mcp_sdk
        PUBLIC
            OpenSSL::Crypto
            OpenSSL::SSL
    )
    set(MCP_SDK_REQUIRES_OPENSSL ON)
endif()

if(TARGET Boost::beast)
    target_link_libraries(mcp_sdk PRIVATE Boost::beast)
endif()

set(MCP_SDK_USES_BOOST_PROCESS OFF)
if(TARGET Boost::process)
    target_link_libraries(mcp_sdk PUBLIC Boost::process)
    set(MCP_SDK_USES_BOOST_PROCESS ON)
endif()

target_include_directories(mcp_sdk
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/generated/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    # Headers shared between the library's own sources (src/<area>/<name>.hpp, included as
    # "<area>/<name>.hpp"). They are not installed and not part of the API.
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_features(mcp_sdk PUBLIC cxx_std_17)

target_compile_definitions(mcp_sdk
    PUBLIC
        MCP_SDK_ENABLE_TLS=$<BOOL:${MCP_SDK_ENABLE_TLS}>
        MCP_SDK_ENABLE_AUTH=$<BOOL:${MCP_SDK_ENABLE_AUTH}>
        MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK=$<BOOL:${MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK}>
        MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY=$<BOOL:${MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY}>
)

if(WIN32)
    target_compile_definitions(mcp_sdk
        PUBLIC
            _WIN32_WINNT=0x0A00
    )
endif()

# Set library properties for shared/static
set_target_properties(mcp_sdk PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    OUTPUT_NAME mcp_sdk
    EXPORT_NAME mcp_sdk
)

# Windows DLL-specific configuration
if(BUILD_SHARED_LIBS AND WIN32)
    set_target_properties(mcp_sdk PROPERTIES
        DEFINE_SYMBOL MCP_SDK_BUILDING_LIBRARY
    )
    
    target_compile_definitions(mcp_sdk
        PUBLIC
            MCP_SDK_SHARED_LIBRARY
        PRIVATE
            MCP_SDK_BUILDING_LIBRARY
    )
endif()

# Build tests if enabled
if(MCP_SDK_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Build examples if enabled
if(MCP_SDK_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

# Install/export configuration
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Install the library
install(TARGETS mcp_sdk
    EXPORT mcp_sdkTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# Install headers (a Skills-off build ships no Skills headers: SKL)
set(MCP_SDK_HEADER_INSTALL_EXCLUDES)
if(NOT MCP_SDK_ENABLE_SKILLS)
    set(MCP_SDK_HEADER_INSTALL_EXCLUDES REGEX "/mcp/ext/skills(/|$)" EXCLUDE)
endif()
install(DIRECTORY include/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    ${MCP_SDK_HEADER_INSTALL_EXCLUDES}
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/generated/include/mcp/sdk/version_config.hpp"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/mcp/sdk
)

# Install the export targets
install(EXPORT mcp_sdkTargets
    FILE mcp_sdkTargets.cmake
    NAMESPACE mcp::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mcp_sdk
)

export(EXPORT mcp_sdkTargets
    FILE ${CMAKE_CURRENT_BINARY_DIR}/mcp_sdkTargets.cmake
    NAMESPACE mcp::
)

# Create package config file
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/mcp_sdk-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/mcp_sdkConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mcp_sdk
)

# Create version file
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/mcp_sdkConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

# Install the package configuration files
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/mcp_sdkConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/mcp_sdkConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mcp_sdk
)

# Code quality targets
find_program(CLANG_FORMAT_EXE NAMES clang-format)

# Get all source files for formatting
file(GLOB_RECURSE ALL_SOURCE_FILES 
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*.hpp
)

if(CLANG_FORMAT_EXE)
    add_custom_target(clang-format
        COMMAND ${CLANG_FORMAT_EXE} -i ${ALL_SOURCE_FILES}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Running clang-format on source files"
        VERBATIM
    )

    add_custom_target(clang-format-check
        COMMAND ${CLANG_FORMAT_EXE} --dry-run --Werror ${ALL_SOURCE_FILES}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Checking code formatting with clang-format"
        VERBATIM
    )
endif()

# Codebase enforcement checks
find_program(PYTHON3_EXE NAMES python3 python)
if(PYTHON3_EXE)
    add_custom_target(codebase-check
        COMMAND ${PYTHON3_EXE} tools/checks/run_checks.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Running codebase enforcement checks"
        VERBATIM
    )
else()
    message(WARNING "Python3 not found - codebase-check target disabled")
endif()
