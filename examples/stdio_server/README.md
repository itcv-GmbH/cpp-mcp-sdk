# stdio_server

A minimal, self-contained MCP server that communicates over Standard Input/Output (stdio). This is the most common transport mechanism for local MCP tools.

This example demonstrates how to set up and expose core MCP capabilities:
- **Tools** (`tools/list`, `tools/call`): Exposes an `echo` tool and a `delayed_echo` tool.
- **Resources** (`resources/list`, `resources/read`): Exposes a static text resource.
- **Prompts** (`prompts/list`, `prompts/get`): Exposes a prompt template with arguments.
- **Tasks** (`params.task`): Enables legacy `tasks` capabilities (`tools/call`, `tasks/list`, `tasks/cancel`) and marks both tools with `taskSupport: "optional"` (with `delayed_echo` sleeping briefly so callers can observe asynchronous task execution).

## Architecture & Code Flow

1. **Server Initialization**: The server is created using `mcp::server::Server::create()` and configured with specific capabilities (Tools, Resources, Prompts, Tasks).
2. **Registration**: Tools, resources, and prompts are registered with callback lambda functions that execute when the client requests them.
3. **Runner Setup**: A `mcp::server::StdioServerRunner` is created with the server factory and `StdioServerRunnerOptions` (`allowStderrLogs = false`), attaching the stdio transport to the server.
4. **Event Loop**: The server runs a blocking event loop reading newline-delimited JSON-RPC messages from `stdin` and writing responses to `stdout`.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_stdio_server
```

## Run

```bash
./build/ci/examples/stdio_server/mcp_sdk_example_stdio_server
```

## Quick manual smoke test

Because this uses stdio, you can pipe the `initialize`, `notifications/initialized`, and `tools/list` JSON-RPC messages directly into the server:

```bash
printf '%s\n' \
'{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"manual-client","version":"0.1.0"}}}' \
'{"jsonrpc":"2.0","method":"notifications/initialized"}' \
'{"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}}' | ./build/ci/examples/stdio_server/mcp_sdk_example_stdio_server
```