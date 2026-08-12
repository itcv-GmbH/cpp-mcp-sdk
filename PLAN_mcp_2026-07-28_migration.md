# Plan: MCP SDK Migration to Spec Revision 2026-07-28

**Context**: The Model Context Protocol released stable revision `2026-07-28`
(the largest revision since remote MCP launched), replacing `2025-11-25`,
which this SDK currently targets (`kLatestProtocolVersion = "2025-11-25"` in
`include/mcp/sdk/version.hpp`). The headline is a **stateless protocol core**:

- `initialize` / `notifications/initialized` handshake retired
  ([SEP-2575](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2575))
- protocol-level sessions and the `Mcp-Session-Id` header removed
  ([SEP-2567](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2567))
- every request self-describes via `_meta` (`io.modelcontextprotocol/protocolVersion`,
  `io.modelcontextprotocol/clientCapabilities`); servers echo
  `io.modelcontextprotocol/serverInfo` in result `_meta`
- new mandatory `server/discover` RPC
- Multi Round-Trip Requests (MRTR) replace server-initiated `roots/list`,
  `sampling/createMessage`, `elicitation/create`; all results carry `resultType`
  ([SEP-2322](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2322))
- `subscriptions/listen` replaces the HTTP GET endpoint and
  `resources/subscribe` / `resources/unsubscribe`
- required `Mcp-Method` / `Mcp-Name` HTTP headers, `x-mcp-header` custom headers
  ([SEP-2243](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2243))
- cacheable list results: `ttlMs` + `cacheScope` on `tools/list`, `prompts/list`,
  `resources/list`, `resources/read`, `resources/templates/list`
  ([SEP-2549](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2549))
- error-code policy: spec-reserved band `-32020..-32099`; `HeaderMismatch`
  `-32001 → -32020`, `MissingRequiredClientCapability` `-32003 → -32021`,
  `UnsupportedProtocolVersion` `-32004 → -32022`; resource-not-found
  `-32002 → -32602`
- `ping`, `logging/setLevel`, `notifications/roots/list_changed` removed;
  log level becomes per-request via `_meta`
- tasks move to the `io.modelcontextprotocol/tasks` extension: poll-based
  `tasks/get`, new `tasks/update`, `tasks/list` removed
  ([SEP-2663](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2663))
- auth hardening: `iss` per RFC 9207 (clients MUST validate a present `iss`
  before redeeming the code), `application_type` in DCR, client credentials
  bound to the issuing authorization server; DCR deprecated in favor of
  Client ID Metadata Documents (CIMD)
- `extensions` field on `ClientCapabilities` / `ServerCapabilities`
- JSON Schema `inputSchema`/`outputSchema` loosened to any 2020-12 keywords,
  `$ref` resolution requirements, composition-keyword resource bounds
  ([SEP-2106](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/2106))
- SSE resumability (`Last-Event-ID`, event ids) removed
- OTel trace context conventions (`traceparent`, `tracestate`, `baggage`) in `_meta`
- deprecations: Roots, Sampling, Logging, DCR (functional ≥ 12 months —
  removal no earlier than the first revision on/after 2027-07-28);
  `includeContext` `"thisServer"`/`"allServers"` (deprecated since 2025-11-25,
  removal follows Sampling); legacy HTTP+SSE transport (deprecated since
  2025-03-26, removal tied to SEP-2596 status)

Sources: [spec changelog](https://modelcontextprotocol.io/specification/2026-07-28/changelog) ·
[release announcement](https://blog.modelcontextprotocol.io/posts/2026-07-28/) ·
[release](https://github.com/modelcontextprotocol/modelcontextprotocol/releases/tag/2026-07-28) ·
[versioning docs](https://modelcontextprotocol.io/docs/2026-07-28/learn/versioning) ·
[feature lifecycle](https://modelcontextprotocol.io/community/feature-lifecycle)

Local mirrors: `.docs/requirements/mcp-spec-2026-07-28/` (pinned 2026-07-28
spec pages, schema.ts/json, extensions tasks/overview; earlier-revision
changelogs under `legacy/`) and `.docs/requirements/mcp-spec-2025-11-25/`
(the 2025-11-25 revision). These are the authoritative reference for this
plan's compatibility matrix.

**Headline finding: every numbered change in the 2026-07-28 revision is
BREAKING for this codebase.** The SDK is 100% shaped around the removed
2025-11-25 protocol. The spec's design (per-request versioning) deliberately
permits serving both revisions at once — that is the migration strategy below.

---

## Requirements

**R1 — Test coverage ≥ 80%.** Statement coverage of the library sources
(`src/` + `include/mcp`) must be ≥ 80% overall, measured with `llvm-cov`
(macOS / AppleClang) and `lcov` (Linux / GCC) behind a CMake option
(`MCP_SDK_COVERAGE`), reported per module, and enforced by a CI gate that
fails the build below the threshold. No blanket exclusions: file-level
exemptions require a written reason (e.g. platform stubs). The existing
protocol-surface registry (`tests/integration/COVERAGE.md` +
`tests/integration/scripts/reference_coverage_gate.py`) is extended to the
2026-07-28 surface and to both protocol modes; note that gate tracks
test↔surface-item mapping only (several items are still marked Pending), so
the numeric ≥ 80% requirement comes from the new line-coverage gate above,
not from that registry. Coverage must be measured across **both modes**
(legacy + stateless): unit suites run per mode, and the aggregate
requirement is per mode, not the sum.

**R2 — Backward compatibility.** A single build of the SDK must speak
`2024-11-05`, `2025-03-26`, `2025-06-18`, `2025-11-25`, **and** `2026-07-28`,
in both client and server roles, over **version-appropriate transports**:
stdio for all five revisions; Streamable HTTP for `2025-03-26` and later
(`2024-11-05` predates the transport — its HTTP story is HTTP+SSE); legacy
HTTP+SSE for `2024-11-05`/`2025-03-26` peers when the opt-in legacy
compatibility transport is enabled. See the revision profile table below.
Legacy protocol machinery (initialize handshake, sessions, roots/sampling/
logging, blocking `tasks/result`, HTTP+SSE transport) remains fully
functional for legacy peers — it is simply no longer advertised to
2026-07-28 peers. There is no "drop legacy" build flag: R2 is a product
requirement, not a migration convenience.

### Protocol revision profiles

| Revision | Transports (SDK) | Surface deltas vs the SDK's 2025-11-25 baseline |
|---|---|---|
| `2024-11-05` | stdio, HTTP+SSE | Base lifecycle + roots/sampling/logging/tools/resources/prompts + progress/cancellation/pagination; no elicitation, no tasks, no structured tool output, no `completion/complete` |
| `2025-03-26` | + Streamable HTTP (`MCP-Session-Id`; `MCP-Protocol-Version` header not yet required) | + OAuth 2.1 authorization framework, tool annotations, `completion/complete`, audio content; HTTP+SSE soft-deprecated; JSON-RPC batching defined (removed in `2025-06-18` — SDK never implemented batch parsing; verify the archived `2025-03-26` requirement before claiming full interop) |
| `2025-06-18` | Streamable HTTP + `MCP-Protocol-Version` header (MUST), stdio | + elicitation (form mode), structured tool output (`outputSchema`/`structuredContent`), resource links; batching removed; `_meta` on more interfaces |
| `2025-11-25` | same as `2025-06-18` | + URL-mode elicitation, tasks (experimental, core), sampling with tools, CIMD, OIDC discovery, icons, SSE event-id resumability (SEP-1699) |
| `2026-07-28` | Streamable HTTP (stateless), stdio | stateless core, `server/discover`, MRTR + `resultType`, `subscriptions/listen`, cacheable lists, header routing, tasks extension, auth hardening; roots/sampling/logging deprecated |

## Compatibility feasibility — yes, with per-request dispatch

The 2026-07-28 spec was explicitly designed to make this possible:

- Every request self-describes (`MCP-Protocol-Version` header + `_meta`
  version); `server/discover` lets a client learn what a server supports
  before sending anything else. There is no global version handshake to
  switch on — compatibility is decided **per request, per peer**. The spec
  makes this explicit in `basic/versioning.md`: revisions are classed
  Modern (`2026-07-28` and later), Legacy (`2025-11-25` and earlier), and
  Dual-era (an implementation — like this SDK — that serves both); the
  interop matrix is specified per era pair.
- Client-side era detection follows that matrix exactly:
  - stdio: probe with `server/discover`, fall back on any error that is
    not a recognized modern error;
  - Streamable HTTP: attempt a modern request and inspect the body of a
    `400 Bad Request` before falling back;
  - a recognized modern JSON-RPC error (`UnsupportedProtocolVersionError`)
    identifies a modern server → retry with a mutually supported version;
    anything else identifies a legacy server → fall back to `initialize`
    (and, if the legacy server supports it, further to the deprecated
    HTTP+SSE transport).
- Dispatch seam already exists: `request_validator.hpp` parses
  `MCP-Protocol-Version` on every HTTP request. Requests carrying
  `2026-07-28` route to the stateless path (per-request version/capability
  checks from `_meta`); requests carrying `2025-11-25` or older route to the
  legacy path (initialize handshake + session flow).
- Dispatch is transport- and revision-aware: the `MCP-Protocol-Version`
  header exists only on Streamable HTTP (`2025-03-26+`; normative from
  `2025-06-18`); stdio peers are distinguished by first-message shape
  (an `initialize` request ⇒ legacy; a direct request with `_meta` version
  ⇒ stateless); HTTP+SSE lanes are legacy-only by construction.
- Client-side ladder: try `server/discover` first (new servers); if the
  server does not know the method (any pre-2026-07-28 server), fall back to
  the legacy `initialize` handshake and negotiate as today (the spec's own
  rationale for `server/discover` as a stdio compat probe).
- Costs to budget: version-aware error emission (`-32020/-32021/-32022`
  vs `-32001/-32003/-32004`), version-aware result shape (`resultType`,
  `ttlMs`/`cacheScope` present for new peers, absent for old ones), and both
  feature patterns coexisting client-side (serving `roots/list`,
  `sampling/createMessage` etc. for old-version servers while using MRTR
  with new-version servers).

---

## Gap Analysis

### 1. Lifecycle & version negotiation — severely breaking

| Spec 2026-07-28 | SDK today | Where |
|---|---|---|
| No `initialize`/`notifications/initialized` | Full 6-state machine `kCreated→kInitializing→kInitialized→kOperating→kStopping→kStopped`; feature requests hard-gated on `kOperating`; client **auto-sends** `notifications/initialized` (inside `Session::handleInitializeResponse`, `src/lifecycle/session.cpp:710`, invoked from `src/client/client.cpp:2394/2503/2520`), server refuses everything until it arrives | `session_state.hpp`, `src/lifecycle/session.cpp:388-450` |
| Per-request version in `_meta`; mismatch → `UnsupportedProtocolVersionError` (-32022) | Version travels only in the initialize body. Server **silently downgrades** to max supported; only errors (`-32602 InvalidParams` at `session.cpp:593-598`) when its supported set is empty. Client **aborts** (throws `LifecycleError` at `session.cpp:661-666`, resets to `kCreated`) if the server picks an unsupported version | verified directly |
- `server/discover` RPC (server MUST implement; stdio era probe) —
  result carries `supportedVersions`, `capabilities`, `serverInfo` and is
  itself a `CacheableResult` (`ttlMs`/`cacheScope`) | **Absent** —
  zero occurrences repo-wide | — |
| `UnsupportedProtocolVersionError` exists (`-32022`, HTTP 400; `data.supported`/`data.requested`; client SHOULD retry with a mutual version); `-32021` `MissingRequiredClientCapability`, HTTP 400, returned when the server needs a capability the client did not declare | Transport rejects bad version headers with plain **HTTP 400** (`request_validator.hpp:78-92`), not JSON-RPC errors; missing-capability handling is a generic -32601 | `src/transport/http/` |

Also notable: `-32042 UrlElicitationRequired` and `-32002` are the *only* MCP
codes in the `-32000..-32099` band (`include/mcp/sdk/errors.hpp:41-50`). Under
the new allocation policy `-32020..-32099` is spec-reserved, and elicitation
was removed from core — `-32042` needs rehoming or removal.

### 2. Transport / Streamable HTTP — severely breaking

| Spec 2026-07-28 | SDK today | Where |
|---|---|---|
| `Mcp-Session-Id` removed | Header issuance (opt-in `requireSessionId`), per-session server instances, DELETE/404 cleanup, client capture+replay on **every** non-initialize request, session store in runner | `session_header_state.hpp`, `src/transport/http/server.cpp:1305-1416`, `streamable_http_runner.cpp:308-451` |
| `Mcp-Method` / `Mcp-Name` headers required on POST; `x-mcp-header` support | **Not implemented anywhere** (zero grep hits repo-wide). Mechanics per SEP-2243: `Mcp-Method` on all requests; `Mcp-Name` on `tools/call`/`resources/read`/`prompts/get` (Base64 sentinel `=?base64?...?=` for non-header-safe values); `x-mcp-header` mirrors tool params as `Mcp-Param-{name}` (primitive `integer`/`string`/`boolean` only — `number` is prohibited; clients MUST support it and MUST reject tools with invalid annotations by excluding them from `tools/list`) | additive |
| Header–body consistency: `MCP-Protocol-Version` header value **MUST** match `io.modelcontextprotocol/protocolVersion` in the body; servers MAY treat a missing header as `2025-03-26` for pre-2025-06-18 clients; legacy-era artifacts on the modern endpoint (JSON-RPC GET, `Last-Event-ID`, era-mixed session ids) are explicitly not part of this revision | Header validated independently; no body cross-check; no era-selective header handling | BREAKING |
| GET + SSE resumability removed (`Last-Event-ID`, event ids) | GET = SSE bootstrap with `id: <streamId>:<cursor>` events, dedup, retained-buffer resume; client does `GET+Last-Event-ID` retries until response arrives | `server.cpp:858-1003,1488-1563`, `include/mcp/http/sse/encoding.hpp`, `client.cpp:691-743` |
| `subscriptions/listen` (long-lived POST-response stream, acknowledged via `notifications/subscriptions/acknowledged`) replaces GET + `resources/subscribe`/`unsubscribe` | **Absent** | — |
| Per-request `MCP-Protocol-Version` header | Client emits it on all non-initialize requests; server reads it for validation, never emits it | `protocol_version_header_state.hpp:31-42`, conformance `test_streamable_http_transport.cpp:467-509` |
| Stateless routing | Runner keys every dispatch off `MCP-Session-Id`, evicts stale sessions, LRU — all obsolete | `streamable_http_runner.cpp` |

**Concurrency risk**: today the runner gives each session its own `Server`
instance; stateless mode means one instance serves concurrent requests.
Server mutex discipline (`utilityMutex_` etc.) is per-handler, but a
single-instance audit is required.

### 3. Messages: `_meta`, `resultType`, MRTR — breaking, cross-cutting

| Spec 2026-07-28 | SDK today | Where |
|---|---|---|
| Every request carries `io.modelcontextprotocol/protocolVersion` + `clientCapabilities` (+ SHOULD `clientInfo`); results echo `serverInfo` in `_meta` | Client **never emits `_meta`**; only parses it from server responses; `RequestContext.protocolVersion` exists but initialize is the only version carrier | `jsonrpc/request_context.hpp:20`, `client.cpp` outbound builders |
| Per-request `logLevel` in `_meta`; servers MUST NOT emit `notifications/message` for requests without it; MAY send at/above the level on that request's response stream **before the final response**; SHOULD reject unrecognized levels with a standard JSON-RPC error | Log level is session-global via `logging/setLevel` handler | `server.cpp:1640-1667`, `emitLogMessage` `server.cpp:698-733` |
| **All** results carry `resultType: "complete"` \| `"input_required"` (missing → treat as `"complete"`) | No `resultType` in code; list results built by `buildListResponse` (`list_handler_helpers.hpp:36-60`) with bare `result`/`nextCursor` | — |
| MRTR: `input_required` result + `inputRequests`; client retries with `inputResponses` — replaces `roots/list`, `sampling/createMessage`, `elicitation/create` | All three exist as **server-initiated router handlers** on the client (long-lived bidirectional RPC model) | `client.cpp` (roots/sampling/elicitation handlers) |
| MRTR details: `inputRequests` values are `ElicitRequest`/`CreateMessageRequest`/`ListRootsRequest`; at least one of `inputRequests`/`requestState` required; the retry uses a **new JSON-RPC id**; `requestState` is opaque and attacker-controlled — servers must integrity-protect it | — (new pattern) | — |
| `notifications/elicitation/complete` + `elicitationId` removed | Present client-side: URL elicitation flow, `elicitationId` correlation, registered notification handler | `client.cpp`, `include/mcp/client/url_elicitation_*` |
| OTel `traceparent`/`tracestate`/`baggage` conventions | Absent | additive |

This is the **biggest rework**: the client+server currently implement the old
bidirectional pattern (client *serves* `roots/list`, `sampling/createMessage`,
`elicitation/create` on held-open transports). MRTR inverts this into
retry-the-request semantics.

### 4. Server surface — breaking

| Spec 2026-07-28 | SDK today | Where |
|---|---|---|
| `ping`, `logging/setLevel`, `notifications/roots/list_changed` removed | All present and registered: 17 request handlers + `notifications/initialized` handler (`registerCoreHandlers`) | `server.cpp:780-907` |
| `resources/subscribe`/`unsubscribe` gone | Registered at `server.cpp:819/823`, with capability gating | — |
| `ttlMs` + `cacheScope` **required** on `tools/list`, `prompts/list`, `resources/list`, `resources/read`, `resources/templates/list` | No cache fields in any list result builder | `list_handler_helpers.hpp` |
| Tools in deterministic order (SHOULD) | Insertion order (`registerTool` push_back, no sort) | `server.cpp:866-914` |
| `HeaderMismatchError` in schema; `-32001/-32003/-32004` renumbered | No `HeaderMismatch`/`MissingRequiredClientCapability`/`UnsupportedProtocolVersion` symbols anywhere; only server-surface code is `-32002` resource-not-found (`helpers.cpp:137-143`) | — |
| Resource-not-found → `-32602` | `-32002` (`kResourceNotFound`) | `errors.hpp:47` |
| `extensions` field on `ServerCapabilities` | Only `logging/completions/prompts/resources/tools/tasks/experimental` — no `extensions` | `server_capabilities.hpp:24-51` (read directly) |

### 5. Client surface — breaking

- **Serves** removed server-initiated RPCs: `roots/list` (RootsProvider),
  `sampling/createMessage` (task-aware handler), `elicitation/create`
  (form+URL modes), plus `tasks/get|result|list|cancel`; `notifyRootsListChanged()`
  sends the removed `notifications/roots/list_changed`.
- No client `ping()`, no `subscribe`/`unsubscribe` methods, no session-id usage
  on outbound requests — the "stateless client" side is *less* entangled; the
  damage concentrates in the init flow + server-initiated handlers.
- Version mismatch surfaces as raw `LifecycleError` text — no code-level
  classification (`src/lifecycle/session.cpp:661-666`).

### 6. Tasks — breaking interface

Current: `tasks/result` **blocks** via `waitForTaskTerminal`
(`src/util/tasks.cpp:841-889`), `tasks/list` exists, no `tasks/update`, no
subscription notifications. Spec: extension `io.modelcontextprotocol/tasks` —
poll `tasks/get` (already exists), new `tasks/update`, `tasks/list` removed,
handles returnable unsolicited, change notifications over `subscriptions/listen`.
Additional extension facts: task creation results use `resultType: "task"` (an
extension-defined resultType value beyond the core `"complete"`/
`"input_required"`); `input_required` tasks carry an `inputRequests` map
answered via `tasks/update` (empty-result ack, no second connection);
status push is `notifications/tasks` delivered over `subscriptions/listen` (no
`tasks/subscribe` method); tasks carry `ttlMs`/`pollIntervalMs`;
clients opt in via the `io.modelcontextprotocol/tasks` extension capability in
per-request capabilities. Notable: `TaskStatus::kInputRequired` already exists
(`tasks.cpp:250-271`) — the model anticipates MRTR-style input but the wire
format does not.

### 7. Auth — mostly additive, 2 real gaps

- **Gap A:** DCR payload has no `application_type` (`client_registration.cpp:360-397`) —
  the 2026-07-28 spec requires clients to specify it (`"native"` for
  desktop/CLI, `"web"` for remote web apps; non-OIDC servers ignore it).
- **Gap B:** token exchange never validates a present `iss` per RFC 9207
  (`oauth_client.cpp:755-760`) — per the spec: simple string comparison with
  no normalization, validation applies to error responses too, and when the
  authorization server advertises `authorization_response_iss_parameter_supported:
  true`, an absent `iss` must be rejected.
- **Already compliant:** client credentials store is **issuer-keyed**
  (`client_registration.cpp:534-549` — SEP-2352's core requirement); **CIMD
  emit+validate already implemented** (`client_registration.cpp:566-660`) — the
  DCR→CIMD migration is ~80% done. Tokens keyed by resource
  (`oauth_client.cpp:781-802`) is fine (separate dimension from credentials).
- `includeContext`: no server code touches it — the `"thisServer"`/`"allServers"`
  deprecation is a non-issue here.

### 8. Schema validator — low impact

Already speaks drafts 4/6/7/2019/2020-12 via jsoncons (`validator.cpp:54-85`).
Gaps: `$ref` is internal-only (no external resolver, `validator.cpp:123-124`),
no schema size/recursion budgets for composition keywords, no structured-content
bounds. The 2020-12 loosening (SEP-2106) mostly *removes* restrictions — low effort.

### 9. Deprecations — per-feature removal timelines

Roots, Sampling, Logging, and DCR are deprecated as of `2026-07-28`
(`deprecated.md` registry) and remain functional until at least the first
revision released on or after `2027-07-28` (≥ 12 months from release).
Timelines differ:

- **Roots, Sampling, Logging, DCR**: removal no earlier than the first
  revision on/after `2027-07-28`.
- **`includeContext` `"thisServer"`/`"allServers"`** (Sampling): deprecated
  since `2025-11-25`; removal follows Sampling.
- **HTTP+SSE transport**: deprecated since `2025-03-26`; removal is
  scheduled **three months after SEP-2596 reaches Final** — potentially
  earlier than `2027-07-28`, so its 12-month assumption must not be baked in.

The SDK currently **advertises** `roots`/`sampling`/`logging` capabilities
unconditionally in its codecs — under the lifecycle policy, new-mode
implementations should stop advertising them while keeping legacy-mode
support. The legacy HTTP+SSE transport already sits behind an opt-in flag
(`enableLegacyHttpSseCompatibility`); its removal schedule needs tracking
against SEP-2596 status.

### 10. Tests / conformance

Everything is pinned to legacy semantics: `lifecycle_test.cpp` (init ordering,
downgrade), `client_test.cpp` (auto-initialized), `server_test.cpp` (~20 suites
incl. ping/setLevel/subscribe/tasks), `transport_http_*_test.cpp` (9+ suites on
GET/SSE/Last-Event-ID/session headers), `conformance/test_streamable_http_transport.cpp`
(enforces no-version-on-initialize, session rules), `sdk_version_test.cpp`
(version-constant format). **No test targets `server/discover`, MRTR,
`resultType`, cacheable lists, `subscriptions/listen`, `-32022`, or
`Mcp-Method`.**

---

## Migration Plan

**Strategy: single build, per-request version dispatch (R2).** The
"dual-mode" is not a build-time or even a configuration-time flag — it is a
per-request dispatch on the protocol version each request carries
(`MCP-Protocol-Version` header / `_meta`), per the feasibility analysis
above. One process serves 2024-11-05 through 2026-07-28 peers
simultaneously. A legacy-mode session object keeps today's state machine for
old peers; a new stateless path validates per request for new peers. The
option to *restrict* a deployment to a single version (e.g. `2026-07-28`
only) exists as a server configuration, but the default is the full matrix.
This avoids a big-bang cutover and lets us ship incremental interop.

**P0 — Foundation (small, unblocks everything; no behavior change)**
1. `version.hpp`: add `2026-07-28` constant + supported-set ordering; keep all
   legacy constants (now "grandfathered implementation-defined" territory).
   Update `sdk_version_test`.
2. `errors.hpp`/`error_factories.hpp`: add `kHeaderMismatch = -32020`,
   `kMissingRequiredClientCapability = -32021`, `kUnsupportedProtocolVersion = -32022`
   + `HeaderMismatchError`; keep `-32001/-32003/-32004` as legacy aliases used
   only in legacy mode; add `-32602` resource-not-found mapping for new mode;
   decide `-32042` fate (rehome to implementation-defined range or drop after
   elicitation rework).
3. `_meta` constants + RequestContext/result plumbing
   (`io.modelcontextprotocol/protocolVersion|clientCapabilities|clientInfo|serverInfo|logLevel`).
4. `extensions` field on both capability structs + codec — a map of
   extension identifiers to per-extension settings objects (identifiers
   follow `_meta` key naming rules with a mandatory prefix).
5. `resultType` emission (`"complete"`) in the result builders.
6. **Coverage baseline (R1)**: add `MCP_SDK_COVERAGE` CMake option wired to
   `llvm-cov`/`lcov`, instrument and measure the current suite **before any
   behavior changes**, record per-module baselines, and stand up the CI gate
   at the current level. Without this, regressions during the migration are
   invisible.

**P1 — New transport (largest chunk)**
1. Emit/parse `Mcp-Method` + `Mcp-Name` on POST (client `makePostRequest`,
   server `handlePost`): `Mcp-Method` on all requests, `Mcp-Name` for
   `tools/call`/`resources/read`/`prompts/get` with Base64 sentinel encoding
   (`=?base64?...?=`) for non-header-safe values. `x-mcp-header` support:
   mirror annotated tool params as `Mcp-Param-{name}` headers (primitive
   `integer`/`string`/`boolean` only — `number` is prohibited); clients MUST
   support it and MUST reject (exclude from `tools/list`) tools whose
   annotations violate the constraints.
2. Server: `subscriptions/listen` POST stream with per-type opt-in +
   `subscriptionId`; retire GET SSE bootstrap and `resources/subscribe`/
   `unsubscribe` **for new-version peers only** (kept for legacy peers).
3. Drop SSE event ids / `Last-Event-ID` resume for new-mode streams
   (re-issue semantics); legacy-mode streams keep them.
4. No session issuance/capture/replay for new-version peers; **re-key the
   runner** from per-session `Server` instances to one shared instance for
   stateless requests — plus concurrency audit (legacy session dispatch
   stays as-is).
5. Version mismatch now returns JSON-RPC `-32022` for new-version requests
   (retaining HTTP 400 and legacy code paths for old-version requests).

**P2 — Stateless lifecycle**
1. Client new mode: skip initialize entirely, emit per-request `_meta`
   (version/caps/info), stop auto-`notifications/initialized`; soft `-32022`
   handling instead of aborting.
2. Server new mode: per-request version/capability evaluation from `_meta`,
   `serverInfo` echoed in result `_meta`, `server/discover` (both transports;
   stdio probe).
3. Keep legacy paths fully intact, dispatched per peer version (R2) — this
   preserves ~all existing tests, pinned per version (see P6). No build-time
   flag.

**P3 — Feature surface rework**
1. MRTR: `InputRequiredResult`/`inputRequests`/`inputResponses` types; migrate
   roots (deprecated), sampling (deprecated), elicitation ("complete"
   notification + `elicitationId` removal; correlator → server-owned
   `requestState`). The legacy server-initiated RPC paths remain functional
   and dispatch-gated for pre-2026-07-28 peers (R2).
2. Per-request `logLevel`; drop `logging/setLevel` + ungated
   `notifications/message`; retire `ping` and `notifications/roots/list_changed`.
3. Cacheable results: `ttlMs`/`cacheScope` on the five list/read methods +
   deterministic tool ordering (sort by name; user-overridable).
4. Tasks extension: add `tasks/update`, drop `tasks/list` + blocking
   `tasks/result` in new mode, unsolicited handles, notifications via
   `subscriptions/listen`; keep legacy tasks under legacy mode.

**P4 — Auth hardening** (parallel with P3): `application_type` in DCR payload;
`iss` validation (validate *when present*, per RFC 9207) before code
redemption; issuer-binding tests; CIMD precedence align against conformance.

**P5 — Schema & polish** (parallel): external `$ref` resolver, schema
size/recursion budgets, OTel `_meta` passthrough, extension framework docs
(tasks as first official extension).

**P6 — Verification: coverage gate + version matrix (incremental, not a
tail phase)**
1. **Coverage gate (R1)**: CI enforces ≥ 80% statement coverage of library
   sources per mode; `COVERAGE.md` extended to the 2026-07-28 protocol
   surface (methods/notifications, incl. `server/discover`, MRTR,
   `subscriptions/listen`, `tasks/update`) and to both modes, keeping the
   existing 100%-surface-items gate. Each phase's acceptance includes
   "touched modules at ≥ 80% before the phase is done" (baseline from P0
   item 6).
2. **Version matrix tests (R2)**: automated interop matrix over all five
   revisions on version-appropriate transports, both roles:
   - stdio — all five revisions: 5 × 5 = **25** client↔server pair lanes
   - Streamable HTTP — `2025-03-26` through `2026-07-28` (`2024-11-05`
     predates the transport): 4 × 4 = **16** pair lanes
   - legacy HTTP+SSE (opt-in compat transport) — `2024-11-05`, `2025-03-26`:
     2 × 2 = **4** pair lanes

   **45 pair lanes total.** The harness driver is parametric
   (transport, client revision, server revision as data), so old client ↔
   new server, new client ↔ old server, old ↔ old (regression), and
   new ↔ new all fall out of the same matrix, alongside the stdio
   `server/discover` compat probe.
3. **Per-version test pinning**: legacy suites run against a peer configured
   for the legacy version (default); new suites for discover, MRTR
   round-trip, `resultType`, headers, caching, `subscriptions/listen`,
   tasks/update, `-32022`.
4. Rebuild conformance suite on `tests/conformance/` to run the full matrix
   per suite.

### Sequencing & risks

- Dependencies: P0 → P1 → P2 → P3; P4/P5 parallel after P0; P6 throughout.
- Top risks:
  1. Single-instance server concurrency under stateless load (audit required).
  2. Large test churn — legacy pins stay cheap only if per-request dispatch
     (R2) is kept clean; a build-time flag would silently drop compatibility.
  3. The 12-month clock on roots/sampling/logging — new-mode capability
     advertisement must stop now (legacy peers unaffected).
  4. `-32042` band conflict under the new error-code allocation policy.
  5. Coverage drag: the dual-surface (legacy + stateless) makes 80% overall
     statement coverage a per-mode floor twice over — hence the P0 baseline,
     and per-phase module gates rather than a single end-of-project push.
  6. Matrix inflation: the compatibility matrix is **45 pair lanes**
     (stdio 25 + Streamable HTTP 16 + legacy HTTP+SSE 4), not a tidy 20 —
     keep the harness parametric (transport, client revision, server
     revision as data) and profile-driven so per-revision deltas
     (batching in `2025-03-26` only, version-header requirement from
     `2025-06-18`, SSE resumability in `2025-11-25`) stay data, not code
     special cases.
- Recommended immediate first PR: **P0 + `server/discover` + `Mcp-Method` /
  `Mcp-Name`** — all additive and shippable without breaking anything.
