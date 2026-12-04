# MCP C++ SDK Examples

This directory contains complete, runnable examples demonstrating how to use the MCP C++ SDK for various use cases.

## Server Examples

- **[`stdio_server/`](stdio_server/)**: A basic MCP server using the stdio transport. It registers tools, resources, and prompts, and runs synchronously in the foreground.
- **[`simple_stdio_server/`](simple_stdio_server/)**: A concise stdio MCP server using `mcp::server::SimpleServer`. It registers an `echo` tool, a static `about` resource, and an `explain-topic` prompt (built with C++20 for designated initializers).
- **[`http_listen_example/`](http_listen_example/)**: Demonstrates how to run an in-process Streamable HTTP server that uses the GET SSE listen feature to support server-initiated messages (like `roots/list`).
- **[`http_server_auth/`](http_server_auth/)**: An advanced HTTP server that enforces HTTPS (TLS) and implements OAuth 2.1 bearer token authentication with scope-based authorization.
- **[`dual_transport_server/`](dual_transport_server/)**: Shows how to run both stdio and HTTP transports simultaneously in a single server process, sharing the same tools and configuration.

## Client Examples

- **[`http_client_auth/`](http_client_auth/)**: Demonstrates OAuth 2.1 metadata discovery against an in-process mock authorization server, PKCE, capturing a loopback redirect, and exchanging the authorization code for an access token.
- **[`bidirectional_sampling_elicitation/`](bidirectional_sampling_elicitation/)**: Demonstrates server-initiated requests (`sampling/createMessage` with `tasks/result`, and form-mode `elicitation/create`) using an in-process `mcp::server::Server` and a simulated host responder.

## Extension Examples

Every extension is off until the application enables it; each example shows that step. See [`docs/extensions.md`](../docs/extensions.md) for identifiers, stages, protocol revisions and limits.

- **[`tasks_extension/`](tasks_extension/)**: Tasks (`io.modelcontextprotocol/tasks`). A tool that runs as a task and asks for input while it runs, and a client that polls it to completion. Runs in one process.
- **[`apps_extension/`](apps_extension/)**: MCP Apps (`io.modelcontextprotocol/ui`). A UI resource and a linked tool with a text fallback, used by a host with and a host without Apps support. Runs in one process.
- **[`skills_extension/`](skills_extension/)**: Skills (`io.modelcontextprotocol/skills`). Serves a skill directory; the host lists the skills and reads files with size, digest and frontmatter verification. Runs in one process. Needs `MCP_SDK_ENABLE_SKILLS=ON` (which also requires `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`).
- **[`server_card/`](server_card/)**: Server Cards (`io.modelcontextprotocol/server-card`). Publishes a card next to the MCP endpoint and fetches it with the card client. Runs in one process.
- **[`oauth_client_credentials/`](oauth_client_credentials/)**: OAuth Client Credentials. A machine-to-machine client with a client secret or `private_key_jwt`. Needs an MCP server and its authorization server.
- **[`enterprise_managed_authorization/`](enterprise_managed_authorization/)**: Enterprise-Managed Authorization. Exchanges an enterprise ID Token for an ID-JAG and then an access token. Needs an IdP, an MCP server and its authorization server.
- **[`jwt_resource_server/`](jwt_resource_server/)**: A protected server that verifies JWT access tokens with the built-in verifier and the authorization server's JWKS.

The three authorization examples are built only with `MCP_SDK_ENABLE_TLS=ON` and `MCP_SDK_ENABLE_AUTH=ON`, like `http_server_auth/` and `http_client_auth/`.

## Consumer Integration Examples

These examples demonstrate how external CMake projects can consume the SDK:

- **[`consumer_find_package/`](consumer_find_package/)**: How to integrate the SDK into an external project using standard CMake `find_package()` (resolved through the consumer's Conan toolchain or an install prefix).

## Minimal Examples

- **[`minimal_example.cpp`](minimal_example.cpp)**: A single-file example that includes `<mcp/sdk/version.hpp>` and prints `mcp::getLibraryVersion()`.

## Building the Examples

Examples are built when the SDK is configured with `MCP_SDK_BUILD_EXAMPLES=ON`. The CMake default is `ON`, but the Conan-generated toolchain sets it to `OFF`, so pass it explicitly:

```bash
# From the project root (macOS/Linux)
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --parallel

# The compiled examples will be located in:
# build/ci/examples/
```

Every example also runs as a test. The ones that need no peer and end on their own (`minimal_example.cpp`, `bidirectional_sampling_elicitation/`, `http_listen_example/`, `http_client_auth/` and the four in-process extension examples) are run directly; the server examples (`stdio_server/`, `simple_stdio_server/`, `dual_transport_server/`, `http_server_auth/`) are driven by `smoke_test_servers.py` (Python 3, not on Windows). They run when the test suite is built:

```bash
ctest --test-dir build/ci -C Release -L examples --output-on-failure
```

`consumer_find_package/` is part of that run: it is configured and built against the installed SDK and then executed.

`oauth_client_credentials/`, `enterprise_managed_authorization/` and `jwt_resource_server/` run end to end against a Keycloak in Docker; see [`tests/idp_e2e/`](../tests/idp_e2e/README.md).

For detailed instructions on running each example, see the individual `README.md` files inside each example directory.