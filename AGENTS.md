# AGENTS.md - MCP C++ SDK Development Guide

Model Context Protocol (MCP) SDK for C++ - A CMake-based C++17 library for implementing MCP servers and clients.

## Build Commands

### Quick Start (any platform)

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build/ci --parallel
ctest --test-dir build/ci -C Release --output-on-failure --parallel 2
```

### Build (Windows)

Windows uses the multi-config Visual Studio generator:

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s compiler.cppstd=17 -s build_type=Release --build=missing

cmake -S . -B build\ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake
cmake --build build\ci --config Release --parallel
ctest --test-dir build\ci -C Release --output-on-failure
```

`Dependencies.cmake` resolves dependencies through the Conan-generated toolchain
(single `Boost` config with component targets `Boost::asio`/`Boost::beast`/`Boost::process`,
...). See `docs/dependencies.md` for pinned versions.

### Presets

The repo provides plain `unix-release` / `windows-release` presets (and `-debug` /
`unix-coverage` variants), but they do not provide dependencies — use the Conan
toolchain commands above for any build.

| Platform | Preset |
|----------|--------|
| macOS/Linux | `unix-release` (Ninja) |
| Windows | `windows-release` (Visual Studio 17 2022, multi-config) |

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `MCP_SDK_BUILD_TESTS` | ON | Build test suite |
| `MCP_SDK_BUILD_EXAMPLES` | ON | Build examples (the Conan toolchain sets it to OFF; pass `-DMCP_SDK_BUILD_EXAMPLES=ON`) |
| `BUILD_SHARED_LIBS` | OFF | Build shared libraries |
| `MCP_SDK_ENABLE_TLS` | ON | Enable TLS (requires OpenSSL) |
| `MCP_SDK_ENABLE_AUTH` | ON | Enable OAuth features |
| `MCP_SDK_INTEGRATION_TESTS` | OFF | Build integration tests |
| `MCP_SDK_ENABLE_SKILLS` | ON | Build the Skills extension (needs yaml-cpp; requires `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`, else configuring fails) |
| `MCP_SDK_CONFORMANCE_TESTS` | OFF | Build the official MCP conformance suite lane (needs Node.js and npm) |
| `MCP_SDK_TS_INTEROP_TESTS` | OFF | Build interop tests against the TypeScript MCP SDK (needs Node.js and npm) |
| `MCP_SDK_IDP_E2E_TESTS` | OFF | Run the OAuth examples end to end against a Keycloak identity provider (needs a running Keycloak, Python 3 and `openssl`; see `tests/idp_e2e/README.md`) |
| `MCP_SDK_SANITIZER` | (none) | `address` (ASan + UBSan) or `thread` (TSan) instrumentation; on Linux run TSan tests under `setarch "$(uname -m)" -R` |
| `MCP_SDK_CATCH2_JUNIT_DIR` | (empty) | Directory for per-executable Catch2 JUnit XML files produced by `ctest` (empty disables) |

### Build Timeout

Set tool call timeout to 20 minutes for builds:

```bash
# When using bash tool, set timeout to 1200000ms (20 minutes)
timeout: 1200000
```

### Dependencies

Managed via Conan 2 (`conanfile.py`): jsoncons, Boost.Asio, Boost.Beast, Boost.Process, OpenSSL, Catch2 (via `with_tests=True`).

## Test Commands

### Run All Tests
```bash
ctest --test-dir build/ci -C Release --output-on-failure --parallel 2   # macOS/Linux
ctest --test-dir build\ci -C Release --output-on-failure                 # Windows
```

### Run Single Test

```bash
ctest --test-dir build/ci -C Release -R mcp_sdk_test_smoke -V

ctest --test-dir build/ci -C Release -R "jsonrpc_messages" -V

# Run test executable directly
./build/ci/tests/mcp_sdk_test_smoke
```

Windows (multi-config):
```bash
ctest --test-dir build\ci -C Release -R mcp_sdk_test_smoke -V
./build/ci/tests/Release/mcp_sdk_test_smoke.exe
```

### Run Tests by Tag

```bash
ctest --test-dir build/ci -C Release -L server
```

## Lint / Format Commands
```bash
cmake --build build/ci --target clang-format        # auto-format
cmake --build build/ci --target clang-format-check  # check only
```

clang-tidy runs automatically during build if installed. Resolve all warnings before committing.

## Code Style

### Language

- C++17, CMake 3.16+
- `.cpp` source, `.hpp` headers
- `#pragma once` for header guards
- Headers shared only between the library's own sources live next to them as `src/<area>/<name>.hpp` and are included as `"<area>/<name>.hpp"` (`src/` is a private include directory). They are not installed; tests must not include them

### Formatting (clang-format)

- 2-space indent, no tabs, 180 column limit
- Allman braces (opening brace on new line)
- Right-aligned pointers: `const char *ptr`, `int *count`
- Trailing commas in wrapped constructs
- One argument/parameter per line in calls and declarations
- `AlwaysBreakTemplateDeclarations: Yes`

### Include Order

1. C++ standard library (alphabetical)
2. Third-party (`<boost/...>`, `<catch2/...>`, `<jsoncons/...>`)
3. Project public headers (`<mcp/...>`)
4. Project private headers (`"mcp/..."`)

Empty line between each group. clang-format enforces this via `IncludeBlocks: Regroup`.

In `.cpp` files, always include the corresponding `.hpp` first among project headers using quoted form: `"mcp/foo/bar.hpp"`.

### Naming (clang-tidy enforced)

| Category | Style | Example |
|----------|-------|---------|
| Classes / Structs | `CamelCase` | `Server`, `JsonRpcError` |
| Functions / Methods | `camelBack` | `getVersion()`, `handleRequest()` |
| Private members | `camelBack_` (suffix) | `connectionState_`, `process_` |
| Class/static constants | `kCamelBack` (prefix k) | `kMaxRetries`, `kSchemaChunkSize` |
| Enum types | `CamelCase` | `TaskStatus` |
| Enum values | `kCamelCase` (prefix k) | `kWorking`, `kInputRequired` |
| Namespaces | `lower_case` | `mcp::server`, `mcp::detail` |
| Macros | `UPPER_CASE` | `MCP_SDK_ENABLE_TLS` |
| Template params | `CamelCase` | `ProcessType`, `Allocator` |
| Extension code | `include/mcp/ext/<name>/` maps to namespace `mcp::ext::<name>`, one top-level class/struct per public header; sources in `src/ext/<name>/`, listed in the root `CMakeLists.txt`; tests `tests/ext_<name>_*_test.cpp` | `include/mcp/ext/apps/ui_resource.hpp` → `mcp::ext::apps::UiResource` |

### Return Types

Use trailing return type syntax consistently:
```cpp
auto getVersion() const -> std::string_view;
auto create(ServerConfiguration config) -> std::shared_ptr<Server>;
static auto parseMessage(std::string_view json) -> jsonrpc::Message;
```

### Error Handling

- Exceptions for exceptional conditions (`std::runtime_error`, `std::invalid_argument`, `std::logic_error`)
- RAII and smart pointers (`std::unique_ptr`, `std::shared_ptr`) - no raw `new`/`delete`
- `const` correctness aggressively: mark parameters, methods, and locals `const`
- `noexcept` on trivial accessors and pure functions
- `std::optional<T>` for nullable return values (not raw pointers or magic values)
- Prefer `enum class` over `bool` for binary function parameters (clang-tidy enforced)

### Platform Specificity

- Guard POSIX headers with `#ifndef _WIN32`: `<unistd.h>`, `<fcntl.h>`, `<signal.h>`, `<sys/random.h>`
- On Windows: `#define NOMINMAX` before `<windows.h>`; include `<windows.h>` before `<bcrypt.h>`
- Use `#if defined(_WIN32)` for platform branching, not `ifdef _WIN32`
- Never name local variables `stdin`, `stdout`, or `stderr` (MSVC macro collision) - use `stdinInput`, `stdoutCapture`, `stderrOutput`

### Conventions

- Use `auto` with trailing return type for function declarations
- Use `std::string_view` for non-owning string parameters
- Use `std::size_t` (not `unsigned`) for sizes and counts
- Use `std::int64_t` / `std::uint64_t` for JSON-RPC integer types
- Catch all exceptions in destructors with `catch (...)`
- Use `std::scoped_lock` / `std::unique_lock` for mutexes
- Use `[[nodiscard]]` where return value must not be ignored (clang-tidy may suggest)

## Project Structure

```
include/mcp/        Public headers (organized by module)
src/                Implementation files (mirrors include structure) and private headers
tests/              Catch2 test files
examples/           Example applications
cmake/              CMake modules (Options.cmake, Dependencies.cmake)
.tools/checks/      Python-based codebase enforcement checks
```

## Testing

- Framework: Catch2 v3 (`#include <catch2/catch_test_macros.hpp>`)
- Use `TEST_CASE("description", "[tag]")` with descriptive tags
- Test naming: the executable and its CTest name are both `mcp_sdk_test_<module>`
- Integration tests (external SDKs) are opt-in via `MCP_SDK_INTEGRATION_TESTS=ON`
