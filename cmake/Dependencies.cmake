# Dependencies configuration for MCP SDK
# Packages come from vcpkg (manifest mode) or Conan 2 (conanfile.txt);
# detection below is automatic based on what the toolchain provides.

# Required dependencies

# JSON and JSON Schema 2020-12 support
# jsoncons is header-only and provides jsoncons target (vcpkg-generated usage)
find_package(jsoncons CONFIG REQUIRED)

# Boost libraries for networking, HTTP, and process management
# Two package providers are supported:
#   - Conan: a single `boost` package that exposes CMake components
#     (Boost-config.cmake with Boost::asio, Boost::beast, Boost::process, ...)
#   - vcpkg: separate per-library config packages (boost_asio, boost_beast, ...)
find_package(Boost CONFIG QUIET)
if(Boost_FOUND)
    set(MCP_SDK_BOOST_PROVIDER "conan")
    # Conan's boost package creates components only for compiled libraries
    # (Boost::system, Boost::filesystem, Boost::process, ...). asio and beast
    # are header-only and ship under the Boost::headers component; provide the
    # Boost::asio / Boost::beast names the rest of the build uses.
    if(NOT TARGET Boost::asio AND TARGET Boost::headers)
        add_library(Boost::asio ALIAS Boost::headers)
        add_library(Boost::beast ALIAS Boost::headers)
    endif()
else()
    set(MCP_SDK_BOOST_PROVIDER "vcpkg")
    find_package(boost_asio CONFIG REQUIRED)
    find_package(boost_beast CONFIG REQUIRED)

    # boost-process is not available on UWP platform
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "WindowsStore")
        find_package(boost_process CONFIG REQUIRED)
    endif()
endif()

# OpenSSL for TLS/HTTPS support.
# Conan (CMakeDeps, cmake_find_mode "both") exposes openssl as "OpenSSL"
# config/module; vcpkg resolves the standard FindOpenSSL module. Trying the
# config form first keeps both providers working.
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
if(MCP_SDK_BOOST_PROVIDER STREQUAL "conan")
    message(STATUS "  Boost: ${Boost_VERSION} (Conan components: asio, beast, filesystem, process, system)")
else()
    message(STATUS "  Boost: ${boost_asio_VERSION} (vcpkg)")
endif()
if(TARGET Boost::process)
    if(MCP_SDK_BOOST_PROVIDER STREQUAL "conan")
        message(STATUS "  Boost.Process: ${Boost_VERSION}")
    else()
        message(STATUS "  Boost.Process: ${boost_process_VERSION}")
    endif()
endif()
if(MCP_SDK_ENABLE_TLS OR MCP_SDK_ENABLE_AUTH)
    message(STATUS "  OpenSSL: ${OPENSSL_VERSION} (TLS/HTTPS + OAuth) [${MCP_SDK_BOOST_PROVIDER} provider]")
else()
    message(STATUS "  OpenSSL: disabled")
endif()
if(MCP_SDK_BUILD_TESTS)
    message(STATUS "  Catch2: ${Catch2_VERSION} (testing)")
endif()
