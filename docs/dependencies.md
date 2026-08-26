# Dependencies

This document describes the dependencies required to build and use the MCP C++ SDK.

## Required Dependencies

These dependencies are always required to build the SDK:

### JSON and JSON Schema

| Library | Vcpkg Port | CMake Target | Purpose |
|---------|------------|--------------|---------|
| jsoncons | `jsoncons` | `jsoncons` | JSON representation and JSON Schema 2020-12 validation (header-only) |

**Rationale**: jsoncons was selected because it explicitly supports JSON Schema draft 2020-12, which is required by the MCP specification. Other validators that only support draft-07 are insufficient.

### Networking and HTTP

| Library | Vcpkg Port | CMake Target | Purpose |
|---------|------------|--------------|---------|
| Boost.Asio | `boost-asio` | `Boost::asio` | Asynchronous I/O and networking |
| Boost.Beast | `boost-beast` | `Boost::beast` | HTTP/WebSocket protocols built on Asio |

### Process Management

| Library | Vcpkg Port | CMake Target | Purpose |
|---------|------------|--------------|---------|
| Boost.Process | `boost-process` | `Boost::process` | Subprocess management for stdio transport |

**Note**: Boost.Process is not supported on UWP (Universal Windows Platform). The stdio transport will not be available on that platform.

### TLS/SSL

| Library | Vcpkg Port | CMake Target | Purpose |
|---------|------------|--------------|---------|
| OpenSSL | `openssl` | `OpenSSL::SSL`, `OpenSSL::Crypto` | HTTPS/TLS support for client and server |

## Optional Dependencies

### Testing Framework

| Library | Vcpkg Port | CMake Target | Purpose |
|---------|------------|--------------|---------|
| Catch2 | `catch2` | `Catch2::Catch2`, `Catch2::Catch2WithMain` | Unit and conformance testing |

**When Required**: Catch2 is always installed as a default dependency since `MCP_SDK_BUILD_TESTS` defaults to ON. Tests are built by default; disable with `-DMCP_SDK_BUILD_TESTS=OFF` to skip test compilation.

## Dependency Installation

### Using vcpkg Manifest Mode (Recommended)

The SDK uses vcpkg manifest mode. Dependencies are automatically installed when you configure the project:

```bash
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
```

To install with tests enabled via vcpkg features:

```bash
vcpkg install --feature-flags=manifests --x-feature=tests
```

### Using Conan (Conan 2)

The repository ships a `conanfile.txt` as an alternative dependency provider. Only
the Boost libraries the SDK actually uses are built (`system`, `filesystem`,
`process`; `asio`/`beast` are header-only), so the install is much smaller than a
full Boost build.

```bash
conan install . --output-folder=build/conan --build=missing
```

`conan install` generates a `conan_toolchain.cmake` plus presets: a root
`CMakeUserPresets.json` (ignored in git) including the generated
`build/conan/CMakePresets.json`. Configure and build with those presets:

```bash
cmake --preset conan-default       # configure (Visual Studio 17 2022 / Ninja)
cmake --build --preset conan-release
ctest --preset conan-release       # Windows (multi-config); plain ctest --test-dir build/conan elsewhere
```

Dependency versions are pinned in `conanfile.txt`:

| Library | Conan Version | CMake Target (Conan) |
|---------|---------------|----------------------|
| Boost | 1.90.0 | `Boost::asio`, `Boost::beast`, `Boost::filesystem`, `Boost::process`, `Boost::system` |
| jsoncons | 1.7.0 | `jsoncons` |
| OpenSSL | 3.4.6 | `OpenSSL::SSL`, `OpenSSL::Crypto` |
| Catch2 (tests) | 3.15.3 | `Catch2::Catch2`, `Catch2::Catch2WithMain` |

**CMake provider detection**: `cmake/Dependencies.cmake` prefers the Conan-provided
`Boost` config (single package, component targets) and falls back to the vcpkg
per-library configs (`boost_asio`, `boost_beast`, `boost_process`). OpenSSL is
looked up via `OpenSSL` config first, then the standard module. No CMake flags are
needed to select the provider.

### Consuming as a Conan package

The repository root carries a `conanfile.py` recipe (`cpp-mcp-sdk`), so the
SDK is consumed as a regular Conan package from the Ordis project-214
registry instead of a source checkout. Maintainers build/smoke-test it from
this working tree with:

```bash
conan create . --version 0.2.1 --build=missing
```

Consumers add `cpp-mcp-sdk/[>=0.2.1 <0.3]` to their requirements and link
the target exported by the package's own installed CMake config:

```cmake
find_package(mcp_sdk CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE mcp::mcp_sdk)
```

Boost / jsoncons / OpenSSL are required by the recipe as minimum-version
ranges (`boost/[>=1.83 <2]`, `jsoncons/[>=1.7 <2]`, `openssl/[>=3.4 <4]`);
a consumer's own (higher) pins win in the dependency graph. The recipe's
`with_tls` / `with_auth` / `with_legacy_http_sse_*` options map to the
`MCP_SDK_*` feature flags above; tests, examples and clang-tidy are always
off in package builds.

### Platform Notes

- **Desktop OSes** (Linux, macOS, Windows): All dependencies are fully supported
- **UWP/Windows Store**: Boost.Process is not available; stdio transport will be disabled
- **C++17**: All dependencies are compatible with C++17 baseline

## Version Pinning

The SDK uses explicit version pinning via:

1. **`builtin-baseline`** in `vcpkg.json`: Pins the vcpkg registry commit
2. **Minimum versions** in `vcpkg.json` dependencies: Ensures required features are available

The `vcpkg-configuration.json` file is reserved for overlay ports (local custom ports) and does not override the default registry. Upgrading dependencies requires updating the `builtin-baseline` in `vcpkg.json`.

## CMake Integration

Dependencies are located using standard CMake `find_package()`:

```cmake
# Required dependencies
find_package(jsoncons CONFIG REQUIRED)
find_package(boost_asio CONFIG REQUIRED)
find_package(boost_beast CONFIG REQUIRED)
find_package(boost_process CONFIG REQUIRED)  # Not available on UWP
find_package(OpenSSL REQUIRED)

# Optional test dependency (only when tests enabled)
if(MCP_SDK_BUILD_TESTS)
    find_package(Catch2 CONFIG REQUIRED)
endif()
```

All dependencies are linked via imported CMake targets (no FetchContent).

## Future Dependencies

The following may be added in future versions:

- **fmt**: For formatting (since `std::format` is not available in C++17)
- **spdlog**: For structured logging (optional feature)
- **zlib**: For compression support in HTTP transport
