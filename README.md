# MCP C++ SDK

[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg?logo=cplusplus)](https://isocpp.org/)
[![MCP Spec](https://img.shields.io/badge/MCP-2026--07--28-green.svg)](https://modelcontextprotocol.io/specification/2026-07-28)

**MCP 2026-07-28 and legacy-compatible C++ SDK** - Build production-ready MCP servers and clients with stateless requests, Streamable HTTP, stdio, and OAuth-based authorization.

## Features

### MCP 2026-07-28 Implementation

- **Transports**: stdio + stateless Streamable HTTP, with legacy session-based interop
- **Server Features**: Tools, Resources, Prompts, `server/discover`, subscriptions, and MRTR
- **Client Features**: Stateless per-request metadata, discovery/fallback, caching, and subscriptions
- **Utilities**: Cancellation, Progress, Pagination, JSON Schema 2020-12 validation, and revision-aware compatibility
- **Authorization**: OAuth 2.1 + PKCE, RFC 9728/8414 discovery, RFC 9207 issuer validation, Client ID Metadata Documents, client authentication (`client_secret_basic`, `client_secret_post`, `private_key_jwt`), and a built-in JWT access-token verifier with a JWKS cache
- **Extensions** (each off until enabled, see [docs/extensions.md](docs/extensions.md)): Tasks, MCP Apps, Skills, Server Cards, OAuth Client Credentials, Enterprise-Managed Authorization, and a public framework for custom extensions
- **Security**: Origin validation, SSRF protection, runtime limits (including bounded live SSE buffers), HTTP client deadlines, token storage abstraction

### Cross-Platform Support

Built and tested in CI on:

- **Linux** (Ubuntu 24.04, GCC 13 and 14)
- **macOS** (15, Apple Clang, arm64)
- **Windows** (Server 2022, MSVC 14.3)

### Production-Ready

- Unit, conformance and cross-SDK integration tests (Python and TypeScript reference SDKs, the
  official conformance suite), plus AddressSanitizer and ThreadSanitizer lanes on Linux
- CI/CD with pinned dependencies for reproducible builds
- Extensive documentation and security guidelines
- RAII and smart pointers throughout the public API

## Quick Start

### Prerequisites

- CMake 3.16+
- C++17 compiler
- Conan 2.28+ (with Python) for dependency management
- Python 3.12+ (for codebase checks)

Dependencies are provided by **Conan 2** (`conanfile.py`); see
[Dependencies](docs/dependencies.md) for details. vcpkg support is deprecated and has been removed.

### Build

```bash
# Clone the repository
git clone <repository-url>
cd cpp-mcp-sdk

# Install dependencies (Conan 2) and generate the CMake toolchain
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing

# Configure
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# Build
cmake --build build/ci --parallel
```

Configure with the Conan toolchain file as above. For a Debug build, replace
`Release` with `Debug` in all three commands.

### Build (Windows)

Windows uses the multi-config Visual Studio generator, so the build type is passed at
build/test time instead of configure time:

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s compiler.cppstd=17 -s build_type=Release --build=missing

cmake -S . -B build\ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake
cmake --build build\ci --config Release --parallel
```

`-s compiler.cppstd=17` is needed with MSVC: Conan's default there is C++14, and a Catch2
built that way does not link with the C++17 test suite.

Note: on Windows hosts whose user profile path contains spaces, point
`CONAN_HOME` at a space-free location (e.g. a junction) — the Boost build tool
(b2) cannot handle `--user-config=<path>` arguments with embedded spaces.

### Test

```bash
# Run all tests
ctest --test-dir build/ci -C Release --output-on-failure --parallel 2

# Run specific test
ctest --test-dir build/ci -C Release -R mcp_sdk_test_smoke -V
```

### Basic Example - MCP Server

`SimpleServer` is the shortest way to a working server: register tools, resources and prompts,
then run it on stdio.

```cpp
#include <string>

#include <mcp/schema/schema_builder.hpp>
#include <mcp/server/simple_server.hpp>

auto main() -> int
{
  auto server = mcp::server::SimpleServer::create("example", "1.0.0");

  server
    .tool("echo",
          "Echo text",
          mcp::schema::object().requiredString("text").build(),
          [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
          {
            return mcp::server::CallToolResult::text("echo: " + context.arguments["text"].as<std::string>());
          })
    .staticResource("resource://about", "about", "Server metadata", "Example simple server");

  return server.runStdio();
}
```

`examples/simple_stdio_server/` is this server with a prompt added. For Streamable HTTP,
capabilities you set yourself or the extensions, use `mcp::server::Server` with a runner; see
the [Server Quickstart](docs/quickstart_server.md).

For a missing URI matched by a resource template, a handler may throw
`mcp::server::ResourceReadError` carrying `kResourceNotFound`. The server
returns the appropriate revision's resource-not-found code and the requested
URI. Other deliberate, client-safe JSON-RPC errors can be carried by the same
exception; unexpected exceptions remain internal errors. Do not put secrets
or private resource contents in an error message or its data.

Streamable HTTP populates `RequestContext::transportHeaders` independently for
each request, including session-based revisions. Headers are request data, not
authenticated identity; applications must authorize any requested scope.

### Basic Example - MCP Client

This client starts the server above as a child process, talks to it over stdio and calls its
`echo` tool. Pass the path of the server executable as the first argument.

```cpp
#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include <mcp/client.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/transport/all.hpp>

auto main(int argc, char **argv) -> int
{
  if (argc < 2)
  {
    std::cerr << "usage: client <path-to-server-executable>" << '\n';
    return 2;
  }

  try
  {
    auto client = mcp::Client::create();

    // Start the server above as a child process and talk to it over stdio.
    mcp::transport::StdioClientOptions stdioOptions;
    stdioOptions.executablePath = argv[1];
    client->connectStdio(stdioOptions);
    client->start();

    // The handshake comes first; it also sends notifications/initialized.
    static_cast<void>(client->initialize().get());

    const auto tools = client->listTools();
    std::cout << "Available tools: " << tools.tools.size() << '\n';

    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["text"] = "Hello, MCP!";
    const auto result = client->callTool("echo", std::move(arguments));
    std::cout << result.content.at(0)["text"].as<std::string>() << '\n';

    client->stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "Client error: " << error.what() << '\n';
    return 1;
  }
}
```

For a server reached over HTTP, replace the stdio lines with `connectHttp()` and
`mcp::transport::http::HttpClientOptions::endpointUrl`; see the
[Client Quickstart](docs/quickstart_client.md).

## Installation

### Using Conan (Recommended)

The repository carries its own Conan 2 recipe. Build the package into your local Conan
cache from a checkout of the release tag:

```bash
git clone --branch v0.3.0 https://github.com/itcv-GmbH/cpp-mcp-sdk.git
cd cpp-mcp-sdk
conan create . --version=0.3.0 --build=missing
# On Windows (MSVC), add: -s compiler.cppstd=17
```

Require it (minimum-version range; pin higher in your graph if you like)
and link the target carried by the package's own installed CMake config:

```text
# conanfile.txt / conanfile.py requires
cpp-mcp-sdk/[>=0.3 <0.4]
```

```cmake
# In your CMakeLists.txt
find_package(mcp_sdk CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE mcp::mcp_sdk)
```

Boost / jsoncons / OpenSSL, and yaml-cpp while Skills is on (`with_skills=True`, the
default), are pulled in by the package's requirements; the installed config wires
them up for you.

### Using CMake FetchContent

The SDK finds its dependencies with `find_package()` (jsoncons, Boost, OpenSSL, and yaml-cpp
while Skills is on), so your project has to provide them, for example through its own Conan
toolchain. Switch off the SDK's tests, examples and clang-tidy run for an embedded build:

```cmake
include(FetchContent)

set(MCP_SDK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MCP_SDK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(MCP_SDK_ENABLE_CLANG_TIDY OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  mcp_sdk
  GIT_REPOSITORY https://github.com/itcv-GmbH/cpp-mcp-sdk.git
  GIT_TAG        v0.3.0  # or specific commit
)

FetchContent_MakeAvailable(mcp_sdk)
target_link_libraries(your_target PRIVATE mcp::sdk)
```

## Documentation

- [API Overview](docs/api_overview.md) - High-level architecture
- [Server Quickstart](docs/quickstart_server.md) - Building MCP servers
- [Client Quickstart](docs/quickstart_client.md) - Building MCP clients
- [Extensions](docs/extensions.md) - Supported extensions, how to enable them, and their limits
- [Security Guidelines](docs/security.md) - Security best practices
- [Dependencies](docs/dependencies.md) - Dependency management
- [Version Policy](docs/version_policy.md) - Protocol versioning strategy
- [Schema Pinning](docs/schema_pinning.md) - The pinned MCP JSON Schema the SDK validates against

## Examples

See [`examples/`](examples/) directory for complete working examples:

- `minimal_example.cpp` - Prints the SDK version (checks that a program builds and links)
- `simple_stdio_server/` - stdio server built with `SimpleServer`
- `stdio_server/` - stdio transport server
- `dual_transport_server/` - Multi-transport server (stdio + HTTP)
- `http_listen_example/` - HTTP server with listen mode
- `bidirectional_sampling_elicitation/` - Client sampling and elicitation
- `http_server_auth/` - HTTP server with OAuth (requires TLS)
- `http_client_auth/` - HTTP client with authentication (requires TLS)
- `tasks_extension/` - Tool that runs as a task with in-task input, and a polling client
- `apps_extension/` - MCP Apps UI resource and linked tool with a text fallback
- `skills_extension/` - Skills server and verifying host (requires Skills)
- `server_card/` - Server Card published next to the endpoint
- `oauth_client_credentials/` - OAuth client credentials client (requires TLS and auth)
- `enterprise_managed_authorization/` - Enterprise-managed authorization client (requires TLS and auth)
- `jwt_resource_server/` - Resource server using the built-in JWT verifier (requires TLS and auth)
- `consumer_find_package/` - CMake consumer example

## Architecture

```
include/mcp/
├── server/          # Server component (tools, resources, prompts)
├── client/          # Client component (roots, sampling, elicitation)
├── transport/       # Transports (stdio, Streamable HTTP)
├── http/            # Server-Sent Events encoding and parsing
├── jsonrpc/         # JSON-RPC 2.0 layer
├── mrtr/            # Multi round-trip requests
├── auth/            # OAuth authorization (jose/: JWS primitives, jwt/: JWT verifier)
├── ext/             # Extension framework and extensions (apps/, skills/, server_card/)
├── security/        # Security policies and limits
├── schema/          # JSON Schema validation
├── lifecycle/       # Session lifecycle management
├── sdk/             # Protocol versions, error codes, metadata keys
└── util/            # Utilities (tasks, cancellation, progress)

## Testing

### Test Categories

- **Unit Tests**: Individual component testing
- **Conformance Tests**: MCP spec compliance verification
- **Integration Tests**: Cross-SDK interoperability
- **Feature Matrix Tests**: Build configuration variants

### Run Tests

```bash
# All tests
ctest --test-dir build/ci -C Release --output-on-failure --parallel 2

# Conformance tests only
ctest --test-dir build/ci -C Release -L conformance --output-on-failure

# Integration tests (requires MCP_SDK_INTEGRATION_TESTS=ON)
ctest --test-dir build/ci -C Release -L integration --output-on-failure

# Extension tests (unit and in-process)
ctest --test-dir build/ci -C Release -L ext --output-on-failure

# Official conformance suite (requires MCP_SDK_CONFORMANCE_TESTS=ON, Node.js and npm)
ctest --test-dir build/ci -C Release -L conformance_official --output-on-failure

# TypeScript SDK interop (requires MCP_SDK_TS_INTEROP_TESTS=ON, Node.js and npm)
ctest --test-dir build/ci -C Release -L interop_ts --output-on-failure

# Examples that run on their own (requires MCP_SDK_BUILD_EXAMPLES=ON)
ctest --test-dir build/ci -C Release -L examples --output-on-failure

# OAuth examples against a real Keycloak (requires MCP_SDK_IDP_E2E_TESTS=ON and a
# running Keycloak: tests/idp_e2e/start_keycloak.sh; see tests/idp_e2e/README.md)
ctest --test-dir build/ci -C Release -L idp_e2e --output-on-failure
```

## Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `MCP_SDK_BUILD_TESTS` | ON | Build test suite |
| `MCP_SDK_BUILD_EXAMPLES` | ON | Build examples (the Conan toolchain sets it to OFF; pass `-DMCP_SDK_BUILD_EXAMPLES=ON`) |
| `MCP_SDK_ENABLE_CLANG_TIDY` | ON | Run clang-tidy during the build when it is installed (set OFF for package and embedded builds) |
| `BUILD_SHARED_LIBS` | OFF | Build shared libraries |
| `MCP_SDK_ENABLE_TLS` | ON | Enable TLS (requires OpenSSL) |
| `MCP_SDK_ENABLE_AUTH` | ON | Enable OAuth features |
| `MCP_SDK_ENABLE_SKILLS` | ON | Build the Skills extension (requires yaml-cpp, TLS and auth) |
| `MCP_SDK_INTEGRATION_TESTS` | OFF | Build integration tests |
| `MCP_SDK_CONFORMANCE_TESTS` | OFF | Build the official MCP conformance suite lane (needs Node.js and npm) |
| `MCP_SDK_TS_INTEROP_TESTS` | OFF | Build interop tests against the TypeScript MCP SDK (needs Node.js and npm) |
| `MCP_SDK_IDP_E2E_TESTS` | OFF | Run the OAuth examples end to end against a Keycloak identity provider (needs a running Keycloak, Python 3 and `openssl`; see `tests/idp_e2e/README.md`) |
| `MCP_SDK_SANITIZER` | (none) | `address` builds with AddressSanitizer and UndefinedBehaviorSanitizer, `thread` with ThreadSanitizer (GCC and Clang) |
| `MCP_SDK_COVERAGE` | OFF | Instrument the build for coverage and add the `mcp-sdk-coverage` and `mcp-sdk-coverage-gate` targets |
| `MCP_SDK_CATCH2_JUNIT_DIR` | (empty) | Directory for per-executable Catch2 JUnit XML files produced by `ctest` (empty disables) |

Skills hashes skill files with OpenSSL, so `MCP_SDK_ENABLE_SKILLS=ON` requires
`MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`. Turning TLS or auth off while
Skills is on is a configure-time error that names the fix; an explicit option is never
switched back on silently. With Conan, `with_auth=False` or `with_tls=False` therefore
also needs `-o "&:with_skills=False"`.

Skill files travel whole in one message, and a skill may hold 16 MiB. The SDK's default
`limits.maxMessageSizeBytes` is 1 MiB, so a Skills host and server set it on their transports, and
the server also in `SkillCatalogOptions::maxMessageSizeBytes`, to at least
`mcp::ext::skills::kRequiredMaxMessageSizeBytes` (24 MiB); see
[docs/extensions.md](docs/extensions.md#skills).

Sanitizer builds instrument the library, tests and examples, for example
`-DMCP_SDK_SANITIZER=address`, and run with the usual `ctest` command. Two toolchain limits apply
on Linux:

- GCC before 13.4 and 14.3 (Ubuntu 24.04 ships 13.3 and 14.2) never releases the frames that
  AddressSanitizer uses for use-after-return detection, which slows instrumented code down by orders
  of magnitude. The build leaves that one detection out on those compilers.
- ThreadSanitizer cannot start under high-entropy address-space randomisation (for example
  `vm.mmap_rnd_bits=32`, the default on Ubuntu 24.04 hosts). Run the tests as
  `setarch "$(uname -m)" -R ctest ...`.

## Compliance

This SDK implements MCP specification `2026-07-28` while retaining revision-aware interoperability with `2025-11-25`, `2025-06-18`, `2025-03-26`, and `2024-11-05` peers:

- Stateless requests with per-request protocol, client capability, and identity metadata
- `server/discover`, MRTR, cache hints, header-based HTTP routing, and `subscriptions/listen`
- OAuth hardening, including exact issuer matching, issuer binding (a client secret needs a pinned issuer) and Client ID Metadata Documents
- Legacy initialize/session and optional HTTP+SSE compatibility paths
- Cross-platform support for Linux, macOS, and Windows

Extensions, each off until the application enables it ([docs/extensions.md](docs/extensions.md)
lists the pinned specification commits, protocol revisions and known limits):

| Extension | Identifier | Upstream stage |
|---|---|---|
| Tasks | `io.modelcontextprotocol/tasks` | Beta |
| MCP Apps | `io.modelcontextprotocol/ui` | Stable (revision 2026-01-26) |
| Skills | `io.modelcontextprotocol/skills` | Beta |
| Server Cards | `io.modelcontextprotocol/server-card` | Beta |
| OAuth Client Credentials | `io.modelcontextprotocol/oauth-client-credentials` | Stable |
| Enterprise-Managed Authorization | `io.modelcontextprotocol/enterprise-managed-authorization` | Stable |
| Events | `io.modelcontextprotocol/events` | Not implemented (deferred) |

The pinned `2026-07-28` requirements are in `.docs/requirements/mcp-spec-2026-07-28/`; the
pinned extension specifications are in `.docs/requirements/ext-specs/`.

## Dependencies

Managed via Conan 2 (see [docs/dependencies.md](docs/dependencies.md)):

- [jsoncons](https://github.com/danielaparker/jsoncons) - JSON handling
- [Boost.Asio](https://www.boost.org/) - Async I/O
- [Boost.Beast](https://www.boost.org/) - HTTP/WebSocket
- [Boost.Process](https://www.boost.org/) - Process management
- [OpenSSL](https://www.openssl.org/) - TLS/crypto (optional)
- [yaml-cpp](https://github.com/jbeder/yaml-cpp) - `SKILL.md` frontmatter for the Skills extension (default; not needed with `MCP_SDK_ENABLE_SKILLS=OFF`)
- [Catch2](https://github.com/catchorg/Catch2) - Testing framework

## Contributing

1. Read [AGENTS.md](AGENTS.md) for development guidelines
2. Create a feature branch
3. Make changes following code style (clang-format/clang-tidy)
4. Run tests: `ctest --test-dir build/ci -C Release --output-on-failure --parallel 2`
5. Run codebase checks: `cmake --build build/ci --target codebase-check`
6. Submit a pull request

### Code Quality

```bash
# Format code
cmake --build build/ci --target clang-format

# Check formatting
cmake --build build/ci --target clang-format-check

# Run all codebase checks
python3 tools/checks/run_checks.py
```


## License

[MIT](LICENSE) © 2026 itcv GmbH

## Acknowledgments

- [Model Context Protocol](https://modelcontextprotocol.io/) specification team
- [Conan](https://conan.io/) for dependency management
- [Catch2](https://github.com/catchorg/Catch2) for testing framework
