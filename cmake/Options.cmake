# CMake Options for MCP SDK

# Build shared or static library
# Shared libraries are supported on all platforms (Windows DLL, Linux .so, macOS .dylib)
option(BUILD_SHARED_LIBS "Build shared libraries" OFF)

# Feature options
option(MCP_SDK_BUILD_TESTS "Build tests" ON)
option(MCP_SDK_BUILD_EXAMPLES "Build examples" ON)
option(MCP_SDK_INTEGRATION_TESTS "Build integration tests that use reference SDKs" OFF)
option(MCP_SDK_CONFORMANCE_TESTS "Build the official MCP conformance suite lane (needs Node.js and npm)" OFF)
option(MCP_SDK_TS_INTEROP_TESTS "Build interop tests against the TypeScript MCP SDK (needs Node.js and npm)" OFF)
option(MCP_SDK_IDP_E2E_TESTS "Run the OAuth examples end to end against a Keycloak identity provider (needs a running Keycloak, Python 3 and openssl)" OFF)
option(MCP_SDK_ENABLE_TLS "Enable TLS support" ON)
option(MCP_SDK_ENABLE_AUTH "Enable authorization features" ON)
option(MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK "Enable legacy HTTP+SSE client fallback by default" OFF)
option(MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY "Enable legacy HTTP+SSE server compatibility by default" OFF)
# Skills extension (io.modelcontextprotocol/skills). Needs yaml-cpp (SKILL.md
# frontmatter) and OpenSSL (SHA-256 manifest digests).
option(MCP_SDK_ENABLE_SKILLS "Enable the Skills extension (needs yaml-cpp, TLS and auth)" ON)

# Static analysis during build (set OFF for package builds: a stray
# clang-tidy on PATH would otherwise break builds whose config it can't
# satisfy, e.g. Homebrew clang-tidy with no checks enabled).
option(MCP_SDK_ENABLE_CLANG_TIDY "Run clang-tidy during build" ON)

# Optional directory for per-executable Catch2 JUnit XML files (empty disables).
# Sets BAZEL_TEST=1 and XML_OUTPUT_FILE=<dir>/<test>.xml on each Catch2 test in
# tests/CMakeLists.txt without requiring CMake >= 3.29 (CMAKE_TEST_LAUNCHER) or
# a Python interpreter on the test runner.
set(MCP_SDK_CATCH2_JUNIT_DIR "" CACHE PATH "Directory for per-executable Catch2 JUnit XML files (empty disables)")

# Concurrency-model plan (.mydocs/plans/plan-concurrency-model.md). Both are off
# in normal builds.
# MCP_SDK_CM_PREFIX_TESTS adds a CTest entry "<name>_prefix" per concurrency-model
# test executable that runs only the cases tagged [cm-prefix]: cases that assert
# behaviour a later package delivers and that do not pass yet.
option(MCP_SDK_CM_PREFIX_TESTS "Add CTest entries for the pre-fix ([cm-prefix]) concurrency-model cases" OFF)
# MCP_SDK_BENCHMARKS builds mcp_sdk_bench_roundtrip (lane L9 of that plan).
option(MCP_SDK_BENCHMARKS "Build the round-trip benchmark" OFF)
# MCP_SDK_SCHEMA_FUZZ builds mcp_sdk_schema_fuzz, the schema reference-graph fuzzer
# (tests/perf/README.md); a tool, not a CTest test. POSIX only.
option(MCP_SDK_SCHEMA_FUZZ "Build the schema validator fuzzer" OFF)

if(NOT MCP_SDK_ENABLE_AUTH AND NOT MCP_SDK_ENABLE_TLS)
    message(STATUS "Both MCP_SDK_ENABLE_AUTH and MCP_SDK_ENABLE_TLS are OFF")
endif()

# Skills hashes skill files with OpenSSL, which the build links only for TLS
# and auth. An explicit TLS-off or auth-off build is never switched back on.
if(MCP_SDK_ENABLE_SKILLS AND (NOT MCP_SDK_ENABLE_TLS OR NOT MCP_SDK_ENABLE_AUTH))
    message(FATAL_ERROR
        "MCP_SDK_ENABLE_SKILLS=ON requires MCP_SDK_ENABLE_TLS=ON and MCP_SDK_ENABLE_AUTH=ON "
        "(OpenSSL provides SHA-256 for the Skills extension). "
        "Configure with -DMCP_SDK_ENABLE_SKILLS=OFF to build without Skills "
        "(Conan: -o \"&:with_skills=False\").")
endif()

# Export compile commands for IDE support
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Multi-config generator safety: ensure we handle configuration types correctly
if(CMAKE_CONFIGURATION_TYPES)
    # Multi-config generator (Visual Studio, Xcode, Ninja Multi-Config)
    message(STATUS "Multi-config generator detected: ${CMAKE_CONFIGURATION_TYPES}")
else()
    # Single-config generator (Unix Makefiles, Ninja)
    message(STATUS "Single-config generator detected, build type: ${CMAKE_BUILD_TYPE}")
endif()
