# dual_transport_server

An advanced example demonstrating how to run a single MCP server logic core exposed over **multiple transports simultaneously**.

This example exposes a shared server factory (`makeServer()`) over two transports in one process:
1. **stdio** (Standard Input/Output, for local process connections)
2. **Streamable HTTP** (HTTP POST/GET SSE, for remote or decoupled clients)

## Architecture & Code Flow

1. **Server Factory**: The example defines a factory method (`makeServer()`) to instantiate the core MCP server logic with its registered tools, resources, and prompts.
2. **Multi-Threading**: Because `stdio` uses a blocking `read()` loop on `stdin` and HTTP requires its own Boost.Asio event loop, they cannot easily share the same thread.
3. **CombinedServerRunner**: The SDK provides `mcp::server::CombinedServerRunner`, configured with `CombinedServerRunnerOptions` (containing `stdioOptions` and `httpOptions`, with `requireSessionId = true` for multi-client isolation). The example starts the HTTP runner in the background with `startHttp()` and runs `stdioRunner()->run()` on a background thread; `ServerFactory` builds a fresh `mcp::server::Server` per session.
4. **Signal Handling**: Demonstrates graceful shutdown by trapping `SIGINT` and stopping both the HTTP server and the stdio transport.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_dual_transport_server
```

## Run

```bash
./build/ci/examples/dual_transport_server/mcp_sdk_example_dual_transport_server
```

By default, the HTTP transport will bind to `127.0.0.1:8080/mcp`. Pass another port as the first argument (`0` lets
the system choose); the bound port is printed on stderr.

## Testing Both Transports

While the server is running, you can interact with it via `stdio` directly in the terminal where it is running, AND via HTTP from a separate terminal.

**1. Interact via stdio (in the same terminal):**
```bash
{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"stdio-client","version":"1.0.0"}}}
{"jsonrpc":"2.0","method":"notifications/initialized"}
{"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}}
```

**2. Interact via HTTP (in a new terminal):**
```bash
curl -X POST http://127.0.0.1:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"http-client","version":"1.0.0"}}}'
```