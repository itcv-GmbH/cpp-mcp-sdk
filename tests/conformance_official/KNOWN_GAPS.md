# Known gaps: core 2026-07-28 server scenarios and the Tasks extension

Suite `@modelcontextprotocol/conformance` 0.2.0-alpha.12, server mode, against
`cpp_conformance_server_fixture.cpp`, measured on 2026-12-02 at `feat/extensions`
commit `13e07ac`. The frozen 2026-07-28 requirement set names 37 server
scenarios: 33 pass and gate the lane (label `conformance_official`), 4 fail and
are listed below (label `conformance_gap`, non-gating). Nothing below is fixed by
the lane; each entry names the SDK surface involved. The Tasks extension
scenarios run against `cpp_conformance_tasks_server_fixture.cpp`; the one that
fails is in "Tasks extension" below.

Reproduce: `ctest --test-dir <build> -L conformance_gap --output-on-failure`. The
runner writes every check, with the suite's error message, to
`<build>/tests/conformance_official/results/server-<scenario>.json`.

## server-stateless

Re-measured on 2026-12-02 at commit `e7b7551` (Tasks extension merged): 24 checks
pass, 7 fail, none warn. `sep-2575-server-rejects-undeclared-capability` now
passes (`data.requiredCapabilities` is a ClientCapabilities object), and so do
both list-changed delivery checks, which warned before.

| Check | Observed | Required |
|---|---|---|
| `sep-2575-request-meta-invalid-missing-meta` | `server/discover` without `_meta` (header `MCP-Protocol-Version: 2026-07-28`): HTTP 400, `-32020` "MCP-Protocol-Version header does not match io.modelcontextprotocol/protocolVersion in the request body" | `-32602` Invalid params (HTTP 400 passes) |
| `sep-2575-request-meta-invalid-missing-protocol-version` | `_meta` without `io.modelcontextprotocol/protocolVersion`: same `-32020` | `-32602` |
| `sep-2575-request-meta-invalid-missing-client-capabilities` | `_meta` without `io.modelcontextprotocol/clientCapabilities`: `-32600` "MCP schema validation failed", `id: null` | `-32602` carrying the request id |
| `sep-2575-http-server-error-jsonrpc-id` (twice, ids 104 and 301) | the error responses of the probe above and of the unsupported-version probe carry `id: null` | every error response carries the request id |
| `sep-2575-server-unsupported-version-error` | `MCP-Protocol-Version: v999.0.0` with matching `_meta`: `-32600` "Invalid MCP-Protocol-Version", no `data` | `-32022` UnsupportedProtocolVersionError with `data.supported` (a subset of `server/discover` `supportedVersions`) and `data.requested` echoing the request (HTTP 400 passes) |
| `sep-2575-http-server-method-not-found-404-initialize` | `initialize` with a 2026-07-28 `_meta`: HTTP 400, `-32600` (InitializeRequest schema validation) | HTTP 404, `-32601` for a removed method (`ping`, `logging/setLevel`, `resources/subscribe`, `resources/unsubscribe` pass) |

The subscription checks pass: the acknowledgment, subscription-id tagging, the
notification filter, and the delivery of `notifications/tools/list_changed` and
`notifications/prompts/list_changed` to an open `subscriptions/listen` stream.

Configuration note: with `requireSessionId = true` the unsupported-version probe
is answered `-32600` "Missing required MCP-Session-Id" (the session check runs
before version negotiation). The fixture keeps the default `false`.

## tools-call-with-progress

Check `tools-call-with-progress`: "No progress notifications received".
The contract asks for `notifications/progress` 0, 50 and 100 of 100 against the
request's `_meta.progressToken`. `ToolCallContext` carries neither the token nor
a progress emitter, and `Server` does not expose `Router::emitProgress`
(`include/mcp/server/tool_call_context.hpp`, `include/mcp/server/server.hpp`), so
the fixture tool can only run its delays.

## input-required-result-non-tool-request

Check `sep-2322-non-tool-incomplete`: "JSON-RPC error: Unknown prompt:
test_input_required_result_prompt". The scenario needs `prompts/get` to answer
with an `InputRequiredResult` and to accept `inputResponses` on the retry
(2026-07-28 allows it on `prompts/get`, `resources/read` and `tools/call`). In the
public API only tools can: `PromptGetResult` has no `inputRequired` and
`PromptGetContext` has no `inputResponses`/`requestState`
(`include/mcp/server/prompt_get_result.hpp`, `prompt_get_context.hpp`). The fixture
therefore does not register the prompt.

## input-required-result-tampered-state

Check `sep-2322-reject-tampered-state`: "Server accepted tampered requestState and
returned complete result." The fixture tool detects the modified state (it keeps
every issued `requestState` and accepts only exact matches) but cannot answer
with a JSON-RPC error: every handler outcome, including a thrown exception, becomes
a `CallToolResult` with `isError: true` (`executeToolCall` in
`src/server/detail/helpers.cpp`). The SDK has no built-in `requestState` integrity
protection either.

## Long-lived server: cross-request id reuse

`mcp_sdk_conformance_official_server_requirements_2026-07-28` (label
`conformance_gap`) runs the whole requirement set against one fixture process, as
a deployed server sees it. Besides the four scenarios above it fails scenarios
that pass on a fresh process, because a stateless request is rejected when an
earlier, unrelated request used the same JSON-RPC id: HTTP 400, `-32600`
"Duplicate request id for sender within session." Observed on
`dns-rebinding-protection` (`localhost-host-valid-accepted`) and
`completion-complete`; which scenarios collide depends on run order. Two
independent `server/discover` POSTs with `id: 0` reproduce it directly. This is
suspected defect D2 (plan section 6.1). The per-scenario tests start a fresh
fixture for each scenario, so D2 does not decide their outcome; the same defect
makes a second TypeScript SDK client fail against one long-lived C++ server (L4,
see `tests/integration/README.md`).

The same run also executes what the requirement set runs without scoring (the
ten `tasks-*` extension scenarios and the pending `json-schema-2020-12`,
`http-header-validation`, `http-custom-header-server-validation`). The `tasks-*`
scenarios fail there because the core fixture does not serve the tasks tools;
their own tests run against the Tasks fixture (next section).
`tasks-status-notifications` returns one SKIPPED check without contacting the
server. None of them affects the suite's exit code and none is a core gap; their
checks are in the same JSON result.

## Tasks extension

Measured on 2026-12-02 at commit `e7b7551` plus this lane's changes, against
`cpp_conformance_tasks_server_fixture.cpp`, one fresh fixture per scenario. Eight
of the nine scenarios the harness runs pass and gate the lane
(`conformance_official`); `tasks-status-notifications` is not registered (it
only returns a SKIPPED check at this pin). One fails:

### tasks-dispatch-and-envelope

7 of 9 checks pass (8 scenario checks plus `wire-schema-valid`), among them the
removed `tasks/result` and `tasks/list` (`-32601`), the legacy `task` param,
strong consistency and `-32602` for an unknown task. Two checks fail, both on one
request:

| Check | Observed | Required |
|---|---|---|
| `tasks-result-type-complete-on-non-task-responses` | The fixture's `confirm_delete` task is `input_required` (key `confirm`). The suite sends `tasks/update` with `inputResponses: {"unknown-key": {"ignored": true}}`, correct `Mcp-Name` and `_meta`. The server answers HTTP 400, `{"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid JSON-RPC message: MCP schema validation failed: [... #/$defs/UpdateTaskRequest/allOf]"}}`. | The `{"resultType":"complete"}` ack. tasks.md "Task Update Requests", Response: a server SHOULD ignore `inputResponses` mapped to a key that is not outstanding, "including keys that were never issued". |
| `wire-schema-valid` | The same error response carries `id: null` although the request has a readable id. | `JSONRPCErrorResponse.id` is the request id (string or integer). |

Cause: `jsonrpc::parseMessage` validates every task message against the vendored
ext-tasks schema (row TSK-26). There `UpdateTaskRequest.params.inputResponses`
maps each key to an `InputResponse` (`CreateMessageResult`, `ListRootsResult` or
`ElicitResult`), so a value such as `{"ignored": true}` under a key that is not
outstanding makes the whole request invalid before `TaskReceiver::handleTasksUpdateRequest`
(`src/util/tasks.cpp`), which would ignore the key, ever sees it. The mapping is
`extensionMethodDefinitionName` in `src/schema/validator.cpp` (line 867); the
HTTP transport turns the parse failure into the `id: null` error in
`src/transport/http/server.cpp` (line 1803, `makeJsonRpcErrorBody` without the
request id; the same path as `sep-2575-http-server-error-jsonrpc-id` above). The
pinned schema and the spec's SHOULD disagree on such a request; the fix (validate
only outstanding keys, or validate the envelope and leave the values to the
handler) changes the TSK-26 validation contract, so it is not made here.
