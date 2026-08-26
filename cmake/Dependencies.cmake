# Dependencies configuration for MCP SDK
# Packages are provided by Conan 2 (conanfile.py; `conan install .` generates
# the toolchain and dependency configs this file consumes). vcpkg support was
# removed when the project went Conan-first.

# Required dependencies

# JSON and JSON Schema 2020-12 support
# jsoncons is header-only and provides the jsoncons target (CMakeDeps config)
find_package(jsoncons CONFIG REQUIRED)

# Boost libraries for networking, HTTP, and process management: a single
# `boost` Conan package exposing CMake components (Boost-config.cmake with
# Boost::asio, Boost::beast, Boost::process, ...).
# Conan's boost package creates imported targets only for compiled libraries
# (Boost::system, Boost::filesystem, Boost::process, ...). asio and beast are
# header-only and ship under the Boost::headers component; provide the
# Boost::asio / Boost::beast names the rest of the build uses.
find_package(Boost CONFIG REQUIRED)
if(NOT TARGET Boost::asio AND TARGET Boost::headers)
    add_library(Boost::asio ALIAS Boost::headers)
    add_library(Boost::beast ALIAS Boost::headers)
endif()

# OpenSSL for TLS/HTTPS support.
# Conan (CMakeDeps, cmake_find_mode "both") exposes openssl as an "OpenSSL"
# config/module; the config form is tried first so a non-Conan system OpenSSL
# (FindOpenSSL module) remains usable as a fallback.
if(MCP_SDK_ENABLE_TLS OR MCP_SDK_ENABLE_AUTH)
    find_package(OpenSSL CONFIG QUIET)
    if(NOT OpenSSL_FOUND)
        find_package(OpenSSL REQUIRED)
    endif()
endif()

# Optional dependencies based on build options

if(MCP_SDK_BUILD_TESTS)
    # Catch2 testing framework
    # Provides: Catch2::Catch2 and Catch2::Catch2WithMain
    find_package(Catch2 CONFIG REQUIRED)
endif()

# Note: Examples do not require additional dependencies beyond the core SDK

# Display dependency summary
message(STATUS "MCP SDK Dependencies:")
message(STATUS "  jsoncons: ${jsoncons_VERSION} (JSON + JSON Schema 2020-12)")
message(STATUS "  Boost: ${Boost_VERSION} (Conan components: asio, beast, filesystem, process, system)")
if(TARGET Boost::process)
    message(STATUS "  Boost.Process: ${Boost_VERSION}")
endif()
if(MCP_SDK_ENABLE_TLS OR MCP_SDK_ENABLE_AUTH)
    message(STATUS "  OpenSSL: ${OPENSSL_VERSION} (TLS/HTTPS + OAuth)")
else()
    message(STATUS "  OpenSSL: disabled")
endif()
if(MCP_SDK_BUILD_TESTS)
    message(STATUS "  Catch2: ${Catch2_VERSION} (testing)")
endif()
