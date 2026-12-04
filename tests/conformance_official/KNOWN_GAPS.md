# Known gaps: core 2026-07-28 server scenarios and the Tasks extension

Suite `@modelcontextprotocol/conformance` 0.2.0-alpha.12, server mode, against
`cpp_conformance_server_fixture.cpp`, measured on 2026-12-02 at `feat/extensions`
commit `13e07ac`. The frozen 2026-07-28 requirement set names 37 server
scenarios: 33 pass and gate the lane (label `conformance_official`), 4 fail and
are listed below (label `conformance_gap`, non-gating). Nothing below is fixed by
the lane; each entry names the SDK surface involved. The Tasks extension
scenarios run against `cpp_conformance_tasks_server_fixture.cpp` (see "Tasks
extension" below: all nine wired scenarios pass).

Reproduce: `ctest --test-dir <build> -L conformance_gap --output-on-failure`. The
runner writes every check, with the suite's error message, to
`<build>/tests/conformance_official/results/server-<scenario>.json`.

## server-stateless

Re-measured on 2026-12-03 at `feat/extensions` (`e3af66a`): 25 checks pass, 6
fail, none warn. `sep-2575-server-rejects-undeclared-capability` passes
(`data.requiredCapabilities` is a ClientCapabilities object), both list-changed
delivery checks pass, and the schema-validation error probe (id 104) now echoes
its request id.

| Check | Observed | Required |
|---|---|---|
| `sep-2575-request-meta-invalid-missing-meta` | `server/discover` without `_meta` (header `MCP-Protocol-Version: 2026-07-28`): HTTP 400, `-32020` "MCP-Protocol-Version header does not match io.modelcontextprotocol/protocolVersion in the request body" | `-32602` Invalid params (HTTP 400 passes) |
| `sep-2575-request-meta-invalid-missing-protocol-version` | `_meta` without `io.modelcontextprotocol/protocolVersion`: same `-32020` | `-32602` |
| `sep-2575-request-meta-invalid-missing-client-capabilities` | `_meta` without `io.modelcontextprotocol/clientCapabilities`: `-32600` "MCP schema validation failed" | `-32602` |
| `sep-2575-http-server-error-jsonrpc-id` (id 301) | the error response of the unsupported-version probe carries `id: null` | every error response carries the request id |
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

## Long-lived server (`requirements_2026-07-28`)

`mcp_sdk_conformance_official_server_requirements_2026-07-28` (label
`conformance_gap`) runs the whole requirement set against one fixture process, as
a deployed server sees it.

Stateless cross-request JSON-RPC id reuse (defect D2, plan section 6.1) was fixed
in commit `63c4193` (regression-tested by `F1-P-001` and `F1-P-002` in
`tests/ext_framework_defects_test.cpp`): an id is refused only while an earlier
request with that id from the same sender is still in flight, and each stateless
HTTP request is its own sender. Re-verified against
`mcp_sdk_conformance_official_server_requirements_2026-07-28` on 2026-12-03:
`dns-rebinding-protection`, `completion-complete`, and all other 31 gating core
2026-07-28 scenarios pass against the single long-lived fixture. The aggregate
test stays under `conformance_gap` only because it also runs the four failing
core scenarios listed above.

The same run also executes what the requirement set runs without scoring (the
ten `tasks-*` extension scenarios and the pending `json-schema-2020-12`,
`http-header-validation`, `http-custom-header-server-validation`). The `tasks-*`
scenarios fail there because the core fixture does not serve the tasks tools;
their own tests run against the Tasks fixture (next section).
`tasks-status-notifications` returns one SKIPPED check without contacting the
server. None of them affects the suite's exit code and none is a core gap; their
checks are in the same JSON result.

## Tasks extension

Measured on 2026-12-02 against `cpp_conformance_tasks_server_fixture.cpp`, one
fresh fixture per scenario. All nine scenarios the harness runs pass and gate the
lane (`conformance_official`). `tasks-status-notifications` is not registered: it
only returns a SKIPPED check at this pin.

`tasks-dispatch-and-envelope` failed two checks when the lane was first wired: a
`tasks/update` whose `inputResponses` held a never-issued key with an arbitrary
value was rejected at parse time, and the error carried `id: null`. Both were
fixed in the SDK: only the values of outstanding keys are validated, and a
2026-07-28 request that fails schema validation is answered with its own id.
