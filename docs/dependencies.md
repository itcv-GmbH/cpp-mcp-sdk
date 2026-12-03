# Dependencies

This document describes the dependencies required to build and use the MCP C++ SDK.

## Required Dependencies

These dependencies are always required to build the SDK:

### JSON and JSON Schema

| Library | Conan Package | CMake Target | Purpose |
|---------|---------------|--------------|---------|
| jsoncons | `jsoncons/1.7.0` | `jsoncons` | JSON representation and JSON Schema 2020-12 validation (header-only) |

**Rationale**: jsoncons was selected because it explicitly supports JSON Schema draft 2020-12, which is required by the MCP specification. Other validators that only support draft-07 are insufficient.

### Networking and HTTP

| Library | Conan Package | CMake Target | Purpose |
|---------|---------------|--------------|---------|
| Boost.Asio | `boost/1.90.0` | `Boost::asio` | Asynchronous I/O and networking |
| Boost.Beast | `boost/1.90.0` | `Boost::beast` | HTTP/WebSocket protocols built on Asio |

### Process Management

| Library | Conan Package | CMake Target | Purpose |
|---------|---------------|--------------|---------|
| Boost.Process | `boost/1.90.0` | `Boost::process` | Subprocess management for stdio transport |

**Note**: Boost.Process is not supported on UWP (Universal Windows Platform). The stdio transport will not be available on that platform.

### TLS/SSL

| Library | Conan Package | CMake Target | Purpose |
|---------|---------------|--------------|---------|
| OpenSSL | `openssl/3.4.6` | `OpenSSL::SSL`, `OpenSSL::Crypto` | HTTPS/TLS for client and server; JWS signing and verification (OAuth client authentication, the JWT verifier); SHA-256 for Skills |

**When Required**: whenever `MCP_SDK_ENABLE_TLS` or `MCP_SDK_ENABLE_AUTH` is on (both are the default).

### Skills extension (on by default)

| Library | Conan Package | CMake Target | Purpose |
|---------|---------------|--------------|---------|
| yaml-cpp | `yaml-cpp/0.9.0` | `yaml-cpp::yaml-cpp` (linked PRIVATE) | `SKILL.md` frontmatter of the Skills extension (`io.modelcontextprotocol/skills`) |

**When Required**: only while Skills is on (`MCP_SDK_ENABLE_SKILLS=ON`, Conan option `with_skills=True`, both the
default). Skills also needs OpenSSL for SHA-256, so it requires `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`;
configuring Skills on with TLS or auth off is an error that names the fix (`-DMCP_SDK_ENABLE_SKILLS=OFF`, or
`-o "&:with_skills=False"` together with `-o "&:with_auth=False"` or `-o "&:with_tls=False"`). With Skills off nothing of the extension is
compiled or installed and yaml-cpp is not needed. A static `mcp_sdk` with Skills names yaml-cpp in its link interface,
so the installed `mcp_sdkConfig.cmake` finds it for consumers.

## Optional Dependencies

### Testing Framework

| Library | Conan Package | CMake Target | Purpose |
|---------|---------------|--------------|---------|
| Catch2 | `catch2/3.15.3` (test_requires) | `Catch2::Catch2`, `Catch2::Catch2WithMain` | Unit and conformance testing |

**When Required**: Catch2 is pulled in by the developer/CI graph (`conan install . -o "&:with_tests=True"`),
which builds the ctest suite (`MCP_SDK_BUILD_TESTS=ON`, the default). Without `with_tests=True` the test
dependency is not resolved and tests are skipped.

## Dependency Installation

### Using Conan 2

The repository ships an in-repo `conanfile.py` recipe (`cpp-mcp-sdk`, requiring Conan
`>= 2.28`) as the single dependency graph for builds and packages. Only the Boost
libraries the SDK actually uses are built (`system`, `filesystem`, `process`;
`asio`/`beast` are header-only), so the install is much smaller than a full Boost build.

Developer flow (macOS/Linux) — the `-o "&:with_tests=True"` option pulls the Catch2
`test_requires` and the `openssl` tool-require used by the TLS test fixtures:

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build/ci --parallel
ctest --test-dir build/ci -C Release --output-on-failure --parallel 2
```

Windows (multi-config Visual Studio generator — omit `CMAKE_BUILD_TYPE` at configure,
pass `--config`/`-C` at build/test time, and pin `-s compiler.cppstd=17` because MSVC's
Conan default is C++14, under which Catch2 omits `StringMaker<std::string_view>` and
test linking fails):

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s compiler.cppstd=17 -s build_type=Release --build=missing

cmake -S . -B build\ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake
cmake --build build\ci --config Release --parallel
ctest --test-dir build\ci -C Release --output-on-failure
```

For a Debug build, replace `Release` with `Debug` in all three places. Coverage rides
on the same graph via `-c user.cpp-mcp-sdk:coverage=ON`.

Dependency versions are pinned in the developer graph (`conanfile.py`, mirroring
`test_package`):

| Library | Conan Version | CMake Target (Conan) |
|---------|---------------|----------------------|
| Boost | 1.90.0 | `Boost::asio`, `Boost::beast`, `Boost::filesystem`, `Boost::process`, `Boost::system` |
| jsoncons | 1.7.0 | `jsoncons` |
| OpenSSL | 3.4.6 | `OpenSSL::SSL`, `OpenSSL::Crypto` |
| yaml-cpp (Skills) | 0.9.0 | `yaml-cpp::yaml-cpp` |
| Catch2 (tests) | 3.15.3 | `Catch2::Catch2`, `Catch2::Catch2WithMain` |

**CMake provider detection**: `cmake/Dependencies.cmake` resolves Boost once via
`find_package(Boost CONFIG REQUIRED)`. Header-only `asio`/`beast`/`process` (v1) are
aliased onto `Boost::headers` whenever the provider does not define the component
target itself (Conan's CMakeDeps exposes `Boost::headers` and the component targets of
the libraries its recipe builds, but no asio/beast targets). OpenSSL is looked up via
the `OpenSSL` config first, then the standard module. No CMake flags are needed. The
installed `mcp_sdkConfig.cmake` mirrors the same logic for consumers.

The vcpkg-only per-port config names (`boost_asio`, `boost_beast`, `boost_process`) are
not referenced anywhere. Modern vcpkg provides the monolithic Boost config through its
`boost-cmake` port, so a vcpkg consumer resolves Boost through the same portable
`find_package(Boost)` path.

### Consuming as a Conan package

The repository root carries a `conanfile.py` recipe (`cpp-mcp-sdk`), so the
SDK is consumed as a regular Conan package from the itcv GmbH project-214
registry instead of a source checkout. Maintainers build/smoke-test it from
this working tree with:

```bash
conan create . --version=0.2.5 --build=missing
# On Windows (MSVC), add: -s compiler.cppstd=17
```

Consumers add `cpp-mcp-sdk/[>=0.2 <0.3]` to their requirements and link
the target exported by the package's own installed CMake config:

```cmake
find_package(mcp_sdk CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE mcp::mcp_sdk)
```

Boost / jsoncons / OpenSSL / yaml-cpp are required by the recipe as minimum-version
ranges (`boost/[>=1.83 <1.91]`, `jsoncons/[>=1.7 <2]`, `openssl/[>=3.4 <4]`,
`yaml-cpp/[>=0.9 <1]` while `with_skills=True`); a consumer's own (higher) pins win in
the dependency graph. The recipe's `shared` / `with_tls` / `with_auth` / `with_skills` /
`with_legacy_http_sse_fallback` / `with_legacy_http_sse_server_compatibility` options
map to `BUILD_SHARED_LIBS` and the corresponding `MCP_SDK_*` CMake flags; tests,
examples and clang-tidy are always off in package builds.

### Platform Notes

- **Desktop OSes** (Linux, macOS, Windows): All dependencies are fully supported
- **UWP/Windows Store**: Boost.Process is not available; stdio transport will be disabled
- **C++17**: All dependencies are compatible with C++17 baseline

## Version Pinning

The SDK pins dependency versions in the `conanfile.py` recipe:

1. **Exact pins** in the developer/CI graph (`with_tests=True`): `boost/1.90.0`, `jsoncons/1.7.0`, `openssl/3.4.6`, `yaml-cpp/0.9.0` (Skills), `catch2/3.15.3` — keeping the dev build, the package build, and the consumer contract (`test_package`) on one cached dependency set.
2. **Minimum-version ranges** in the published graph: `boost/[>=1.83 <1.91]` (Boost 1.91.0 is excluded: its recipe rejects the package built with the `without_*` options this SDK sets, conan-center-index#28710), `jsoncons/[>=1.7 <2]`, `openssl/[>=3.4 <4]`, `yaml-cpp/[>=0.9 <1]` (Skills) — floors that a consumer's own (higher) pins win against.

Dependencies resolve from **Conan Center**; the SDK package itself (`cpp-mcp-sdk`) is published to the **itcv GmbH project-214 registry** (`https://gitlab.ordis.co.th/api/v4/projects/214/packages/conan`). Upgrading dependencies requires updating the pins in `conanfile.py`.

## CMake Integration

Dependencies are located using standard CMake `find_package()`:

```cmake
# Required dependencies (resolved via the Conan toolchain)
find_package(jsoncons CONFIG REQUIRED)
find_package(Boost CONFIG REQUIRED)  # header-only asio/beast/process aliased onto Boost::headers when absent

# OpenSSL: TLS and/or auth builds (config package first, then the FindOpenSSL module)
if(MCP_SDK_ENABLE_TLS OR MCP_SDK_ENABLE_AUTH)
    find_package(OpenSSL CONFIG QUIET)
    if(NOT OpenSSL_FOUND)
        find_package(OpenSSL REQUIRED)
    endif()
endif()

# yaml-cpp: Skills builds only (linked PRIVATE)
if(MCP_SDK_ENABLE_SKILLS)
    find_package(yaml-cpp CONFIG REQUIRED)
endif()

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
