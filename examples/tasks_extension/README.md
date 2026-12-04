# tasks_extension

Tasks extension (`io.modelcontextprotocol/tasks`, protocol revision `2026-07-28`): a tool that runs as a task and asks the client for input while it runs, and a client that polls the task to completion.

This example demonstrates:
- Enabling the extension on the server (`SimpleServer::extension(mcp::util::kTasksExtensionId)`); without it the server never creates tasks.
- A tool handler that returns `CallToolResult::runAsTask(work, options)`. The work runs on a server worker thread after the client received the task id.
- In-task input: `ToolTaskContext::requestInput()` moves the task to `input_required` and blocks until the client answers with `tasks/update`.
- A client that declares the extension (`Client::declareExtension`), calls the tool with `callToolOrTask()` and waits with `waitForTask()`, which polls `tasks/get` at the server's `pollIntervalMs` and answers the input request through the client's form elicitation handler.

A client that does not declare the extension gets a synchronous result: the work then runs inline and `requestInput()` returns no answers.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_tasks_extension
```

## Run

Server and client run in one process over Streamable HTTP on `127.0.0.1`; no other service is needed.

```bash
./build/ci/examples/tasks_extension/mcp_sdk_example_tasks_extension
```

Output (the port and task id vary):

```
[server] listening at http://127.0.0.1:52501/mcp
[client] created task 81b70251f951202d1b0c9ec0b27dec0703ff93162027d4da
[client] task status: input_required (Waiting for the party size)
[client] server asks: How many guests for Chez Nous? -> 4
[client] task status: completed ()
[client] result: Booked a table for 4 at Chez Nous.
```
