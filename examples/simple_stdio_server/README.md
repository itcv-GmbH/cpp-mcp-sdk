# simple_stdio_server

A concise MCP server using `mcp::server::SimpleServer`. It registers an `echo` tool, an about resource, and an `explain-topic` prompt.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_simple_stdio_server
```

## Run

```bash
./build/ci/examples/simple_stdio_server/mcp_sdk_example_simple_stdio_server
```

The server reads newline-delimited JSON-RPC from stdin and writes the protocol stream to stdout. Do not write logs or other arbitrary output to stdout; use stderr for diagnostics.

## Smoke test

```bash
printf '%s\n' \
  '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"manual-client","version":"0.1.0"}}}' \
  '{"jsonrpc":"2.0","method":"notifications/initialized"}' \
  '{"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}}' \
  '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}}' \
  | ./build/ci/examples/simple_stdio_server/mcp_sdk_example_simple_stdio_server
```

The initialize response advertises tools, resources, and prompts. The `tools/list` response contains `echo`, and the `tools/call` response contains the text `echo: hi`.
