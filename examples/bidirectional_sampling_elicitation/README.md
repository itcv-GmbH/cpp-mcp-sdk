# bidirectional_sampling_elicitation

This example demonstrates server-initiated requests in a **bidirectional** MCP flow. 

While clients normally drive the interaction, MCP allows servers to request actions from the client. This example showcases:
- **Sampling (`sampling/createMessage`)**: The server asks the client to use its connected LLM to generate text or sample a response based on a prompt.
- **Elicitation (`elicitation/create`)**: The server asks the client to prompt the user for input (e.g., via a form) and return the user's response.
- **Tasks (`tasks/result`)**: The server sends a task-augmented `sampling/createMessage` request, the simulated client returns a task ID, and the server fetches the deferred result via `tasks/result`.

## Architecture & Code Flow

1. **Standalone Execution**: This example uses a simulated host-side responder (acting as the "client") so it can run standalone without needing an actual external LLM client connected.
2. **Capabilities**: The client connects and declares it supports `sampling` and `elicitation`.
3. **Outbound Message Sender**: The server configures an `OutboundMessageSender` callback. This intercepts JSON-RPC requests that the server wants to send *to* the client.
4. **Simulated Host Processing**: The `OutboundMessageSender` callback intercepts the server's requests: for task-augmented `sampling/createMessage` it returns a `CreateTaskResult` (`sampling-task-1`), for `tasks/result` it returns the deferred sampling result (`"Task-completed sampling response"`), and for form-mode `elicitation/create` it replies with `action: "accept"` and `approved: true`.
5. **Completion**: The server receives each simulated response and prints the task ID, sampling result text, and elicitation outcome.

## Build

```bash
conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing
cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_BUILD_EXAMPLES=ON
cmake --build build/ci --target mcp_sdk_example_bidirectional_sampling_elicitation
```

## Run

```bash
./build/ci/examples/bidirectional_sampling_elicitation/mcp_sdk_example_bidirectional_sampling_elicitation
```