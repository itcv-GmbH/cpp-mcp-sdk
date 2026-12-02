# Integration Tests (Reference SDK Interop)

This directory contains end-to-end integration tests that exercise interoperability between this C++ SDK and the official Python reference SDK over Streamable HTTP.

## Pinned Reference SDK Versions

- Handshake-era lane: `mcp==1.30.0`, `httpx==0.28.1` from `reference_python_requirements.txt`
- Stateless lane: `mcp==2.2.0`, `httpx2==2.12.0` from `reference_python_requirements_v2.txt`

The separate virtual environments keep the legacy compatibility suite unchanged while the v2 lane exercises protocol revision `2026-07-28`.

## Reference Python Server Capabilities

The reference Python server fixture (`reference_python_server.py`) exposes the following capabilities:

### Tools

| Tool | Description |
|------|-------------|
| `python_echo` | Echo text provided by the caller |
| `ping` | Ping the server to check connectivity |
| `logging_setLevel` | Set logging level and emit notification |
| `completion_complete` | Return completion suggestions |
| `tasks_create` | Create a new background task |
| `tasks_list` | List all background tasks |
| `tasks_get` | Get a specific task by ID |
| `tasks_cancel` | Cancel a running task |

### Resources

| Resource URI | Description |
|--------------|-------------|
| `resource://python-server/info` | Reference server metadata |
| `resource://python-server/template/{item_id}` | Template resource with dynamic item_id |

### Prompts

| Prompt | Description |
|--------|-------------|
| `python_server_prompt` | Returns a prompt containing the supplied topic |

### Notifications

The server emits `notifications/message` notifications for:
- Log level changes (`logging_setLevel`)
- Task creation, cancellation, and status updates

### Protocol Handlers

- Sampling: Server can request the client to sample LLM responses
- Elicitation: Server can request user approval through the client

## Coverage

- Reference Python client -> C++ SDK server fixture (Streamable HTTP runner)
  - unauthenticated initialize expected to fail with authorization semantics
  - authenticated initialize succeeds and returns server-issued `MCP-Session-Id`
  - each initialize request receives a unique `MCP-Session-Id`
  - non-initialize requests without `MCP-Session-Id` return HTTP 400 when `requireSessionId=true`
  - tools/resources/prompts work end-to-end
  - C++ server initiates `sampling/createMessage` and `elicitation/create`; reference client handlers respond and server-side assertions enforce explicit timeouts
- Reference Python client -> C++ SDK STDIO server fixture (STDIO runner)
  - tools/resources/prompts work end-to-end
  - C++ server initiates `sampling/createMessage` and `elicitation/create`; reference client handlers respond and server-side assertions enforce explicit timeouts
- C++ SDK client fixture -> reference Python server
  - unauthenticated initialize is explicitly verified as HTTP `401` with `WWW-Authenticate: Bearer ...`
  - C++ client unauthorized path additionally requires `401`/authorization evidence (not just generic initialize failure)
  - authenticated initialize succeeds
  - tools/resources/prompts work end-to-end
  - reference server initiates `sampling/createMessage` and `elicitation/create`; C++ client handlers respond and server-side assertions enforce explicit timeouts
- Python v2 reference client -> C++ SDK stateless server fixture
  - `server/discover` negotiates `2026-07-28` without `initialize` or a session ID
  - unauthenticated discovery fails with HTTP `401` and a Bearer challenge
  - tools/resources/prompts, `resultType`, server identity metadata, and cache hints work end-to-end
  - the C++ tool handler verifies per-request protocol, client capabilities, client identity, and absent session state
- C++ SDK stateless client fixture -> Python v2 reference server
  - `server/discover` selects `2026-07-28` and returns the Python server identity
  - tools/resources/prompts, `resultType`, server identity metadata, and cache hints work end-to-end
  - the Python tool handler verifies the C++ client's per-request capabilities and identity

## Verification

- `conan install . --output-folder=build/dev -o "&:with_tests=True" -s build_type=Release --build=missing`
- `cmake -S . -B build/ci -DCMAKE_TOOLCHAIN_FILE=build/dev/conan_generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DMCP_SDK_INTEGRATION_TESTS=ON`
- `cmake --build build/ci --parallel`
- `ctest --test-dir build/ci -C Release -R integration_reference --output-on-failure`

## Interop and conformance lanes

Each lane is a CTest label behind a CMake option (default `OFF`) and a gating
GitLab CI job on Linux (gcc-14). The jobs publish the `ctest --output-junit` file
and the runners' JSON results as artifacts for six months.

| Lane | Option | Label | Directory | GitLab job |
|---|---|---|---|---|
| L3: Python reference SDKs (`mcp` 1.30.0 and 2.2.0) | `MCP_SDK_INTEGRATION_TESTS` | `integration` | `tests/integration` | `interop:linux:python-reference` |
| L4: TypeScript SDK (`@modelcontextprotocol/client` and `/server` 2.4.0, `/node` 2.1.2, `/ext-tasks` 0.2.3) | `MCP_SDK_TS_INTEROP_TESTS` | `interop_ts` | `tests/interop_ts` | `interop:linux:typescript` |
| L5: official conformance suite (`@modelcontextprotocol/conformance` 0.2.0-alpha.12) | `MCP_SDK_CONFORMANCE_TESTS` | `conformance_official` | `tests/conformance_official` | `conformance:linux:official` |

L4 and L5 need Node.js 24 and npm (reasoning in
`tests/conformance_official/README.md`). Their packages are pinned by
`package-lock.json` and installed by an `npm ci` setup test into the build tree.

L4 smoke tests (`tests/interop_ts`):

- `mcp_sdk_interop_ts_client_to_cpp_server`: the TypeScript client, pinned to
  2026-07-28, lists tools on `mcp_sdk_test_integration_cpp_server_modern` over
  Streamable HTTP (bearer token passed through the environment) and requires
  `cpp_modern_echo`.
- `mcp_sdk_interop_ts_cpp_client_to_ts_server`: `mcp_sdk_test_interop_ts_cpp_client`
  negotiates 2026-07-28 with `server/discover` against a `createMcpHandler` server
  and requires the server identity `ts-interop-server` and the tool
  `ts_interop_echo`.

`tests/interop_ts/scripts/run_interop.py` starts each server on an ephemeral
port, runs the client under a hard timeout, always stops the server, and writes
`<build>/tests/interop_ts/results/<direction>.json`. Each test starts a fresh C++
server: a second TypeScript client against one long-lived C++ server fails its
`server/discover` probe, because the C++ server rejects a reused JSON-RPC id from
an unrelated stateless request (suspected defect D2, see
`tests/conformance_official/KNOWN_GAPS.md`).

```
cmake -S . -B build/ci ... -DMCP_SDK_INTEGRATION_TESTS=ON -DMCP_SDK_TS_INTEROP_TESTS=ON -DMCP_SDK_CONFORMANCE_TESTS=ON
ctest --test-dir build/ci -L "conformance_official|interop_ts" --output-on-failure --timeout 300
```

## Manual Testing

To test the reference Python server manually:

```bash
cd tests/integration
python3 fixtures/reference_python_server.py --port 8765 --path /mcp
```
