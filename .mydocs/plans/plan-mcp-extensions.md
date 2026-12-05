# Plan: official MCP extensions in cpp-mcp-sdk

Status: implemented and merged to `main` (merge requests 6, 7 and 8; section 16). Not tagged; `VERSION` is still 0.2.5. Asynchronous authorization (section 16.7) is on branch `feat/async-authorization`. Owner decisions of 2026-12-02 are recorded in section 13. Research snapshot: 2026-12-02. SDK baseline: `main` at `17e06b1`.

This file is committed (owner decision, replacing an earlier "do not commit"). The research reports stay uncommitted. `main` is mirrored to a public repository.

This document is a plan only. Nothing in it authorises starting work, merging, tagging or publishing. Those powers are listed in section 12.

## 1. Scope

Six official extensions plus one supporting component, server side and client side, each with unit tests, cross-SDK integration tests and (where it exists) the official conformance suite. Everything ships in one release, version 0.3.0, from one branch and one merge request.

Two decisions recorded after the research of 2026-12-02, with evidence:

1. **JWT is written directly on OpenSSL.** jwt-cpp 0.7.2 does not compile against jsoncons 1.7.0 (compiled against the exact pins: 12 errors). Its jsoncons trait defines `JSONCONS_NO_DEPRECATED` (traits.h:5) and then uses enum names that jsoncons 1.x hides behind that macro (`json_type::bool_value`, `double_value`, `object_value`, …). The 0.7.3 source has the same lines (read, not compiled); with the trait from unreleased master the same program compiled and passed. Separately, on 0.7.2 a token whose first segment ends in 100 000 `%3d` markers crashed with a stack overflow in the padding parser (upstream issue #432, fixed in 0.7.3).
2. **API keys are not part of the MCP spec.** The spec's authorization framework defines only the OAuth flow (HTTP servers SHOULD conform, `spec/basic/authorization/index.md:19`), while clients and servers MAY negotiate their own custom authentication and authorization strategies (`spec/basic/index.md:226`). The SDK conforms to the spec; applications keep their own challenge schemes.

| ID | Item | Identifier | Stage upstream | SDK today |
|---|---|---|---|---|
| TSK | Tasks | `io.modelcontextprotocol/tasks` | Beta, headed to core | Partial: 25-row checklist in section 6.3 |
| APP | MCP Apps | `io.modelcontextprotocol/ui` | Stable | Constant only (`include/mcp/sdk/meta.hpp:55`) |
| OCC | OAuth Client Credentials | `io.modelcontextprotocol/oauth-client-credentials` | Stable | Missing |
| EMA | Enterprise-Managed Authorization | `io.modelcontextprotocol/enterprise-managed-authorization` | Stable | Missing |
| JWV | Built-in JWT access-token verifier with JWKS (not an extension; added by owner decision) | n/a | n/a | Missing: the application supplies the verifier today |
| SKL | Skills over MCP | `io.modelcontextprotocol/skills` | Beta | Missing |
| CRD | Server Cards | `io.modelcontextprotocol/server-card` | Beta | Missing |

Out of scope, with the unlock path:

- **Events** (`io.modelcontextprotocol/events`). Deferred by owner decision. Unlock: a reference SDK releases it. The requirement rows are kept in Appendix A.
- **Experimental extensions** (DPoP, interceptors, variants, tool annotations, file uploads, filesystems). Upstream may change or remove them without notice. Unlock: the extension reaches Beta, or a new owner decision.
- **Host and UI behaviour.** All `ui/*` postMessage methods, iframe sandboxing, CSP enforcement, SSO login, skill approval UX. These belong to the application, not a protocol SDK.
- **Authorization server and IdP.** Token issuance, ID-JAG issuance and validation, client registration. The SDK is the client and the resource server only.

## 2. Normative inputs

Pin every input by commit in `.docs/requirements/` before feature work (package T0). The pins below are what the research read.

| Input | Source | Pin |
|---|---|---|
| Core 2026-07-28 | modelcontextprotocol/modelcontextprotocol `schema/2026-07-28`, `docs/specification/2026-07-28` | refresh to include #3185, #3516, #3556, #3586 |
| JWT (AU0 + JWV) | RFC 7515, 7517, 7518, 7519, 7523, 8707, 8725, 9068, 10070; OIDC Core §10.1.1 | read in the 2026-12-02 research round; pinned in T0 |
| Extensions framework | SEP-2133, SEP-3392, `extensions/overview` | page as of 2026-12-02 |
| Tasks | ext-tasks `specification/2026-07-28/tasks.md`, `schema/2026-07-28/schema.json`, SEP-2663 | `main` at research date |
| Apps | ext-apps `specification/2026-01-26/apps.mdx` (stable), `specification/draft/apps.mdx` | stable `298e884e`, draft `87bcdc8` |
| OCC, EMA | ext-auth `specification/stable/*/2026-07-28/`, website pages, RFC 10070 §4, ID-JAG draft-04 | `2050149c` |
| Skills | ext-skills `specification/beta/skills.mdx`, `schema/beta/schema.json` | `c040fe2` |
| Server Cards | ext-server-card `schema.ts`, `schema.json`, `docs/discovery.md`, `examples/ServerCard/` | `28db12c` |
| Conformance | modelcontextprotocol/conformance | `96a6f94` (0.2.0-alpha.12) |
| Independent gap inventory | seven research reports of 2026-12-02: tasks gap, apps, auth extensions, skills/events/server cards, SDK seams, JWT RFCs, JWT libraries | saved in `.docs/requirements/ext-research-2026-12-02/` (uncommitted) |

Rule: where the SDK's own record and a pinned input disagree, the pinned input wins.

## 3. State vocabulary and inherited claims

Every requirement row and every package carries exactly one of these states:

1. **missing**: no artifact.
2. **partial**: some clauses landed, the outstanding ones are named.
3. **source-connected**: wired into real product paths, unproven.
4. **locally exercised**: passed real local checks.
5. **acceptance-verified**: the named evidence exists for the accepted commit.

States 1 to 4 are implementation-state claims, never acceptance.

Inherited claims demoted at adoption:

- "Tasks extension implemented" becomes **partial**. Row-level states are in section 6.3.
- "MCP Apps support" (the `kExtensionUiId` constant) becomes **missing**.

## 4. Evidence contract (frozen in T0)

- **Scenario registry.** `tests/extensions/scenario_registry.json`. One entry per scenario: `id`, `polarity` (`positive` or `negative`), `requirement_rows[]`, `lane`, `test_name`. IDs look like `TSK-P-012` or `JWV-N-031`.
- **Binding to tests.** Each Catch2 test case carries its scenario ID as a tag, for example `[TSK-P-012]`. Each integration and conformance test carries the ID in its CTest name or in a sidecar map.
- **Evidence record.** One JSON file per lane run, written once and never edited:
  ```json
  {
    "commit": "<40-hex sha>",
    "lane": "L1-unit-stateless",
    "host": "gitlab",
    "toolchain": {"compiler": "...", "os": "...", "peer_versions": {"mcp": "2.2.0"}},
    "started_at": "...", "finished_at": "...", "exit_code": 0,
    "scenarios": [{"id": "TSK-P-012", "result": "pass", "test": "...", "duration_ms": 12}]
  }
  ```
  Records are produced from `ctest --output-junit` and from the conformance runner's JSON output. They are CI artifacts keyed by commit, not tracked files. The jobs that produce them set an artifact expiry that outlasts the release (today's artifacts expire after one week); acceptance uses only the records of the final commit.
- **Gate script.** `tools/checks/check_extension_scenarios.py` fails when a registry row has no test, a test has no registry row, or (given evidence records) a required scenario is not `pass` for the commit under review.
- **Polarity rule.** A refusal never closes a positive row. A positive row closes only when its named effect is observed. A negative row asserts the absence of the effect (for example: no task created, no token request issued, no file handed to the caller).
- **What does not count:**
  - a filtered or cherry-picked test run presented as a full lane
  - a scripted or mock peer presented as cross-SDK interop
  - a unit test presented as an end-to-end result
  - a test that returns early, accepts either outcome, or only asserts "did not throw"
  - a skipped, blocked or not-run lane
  - a narrative claim with no evidence record
- **Fixes.** Every defect fix ships a regression test that fails on the pre-fix commit and passes after. The pre-fix failure is recorded.

## 5. Invariants

These hold in every package and are encoded in shared test fixtures, not only in prose.

1. **Off by default at run time.** No extension is advertised, and no extension method is served, unless the developer opted in. (A module being compiled in does not enable it.)
2. **Graceful degradation.** A peer that did not negotiate an extension sees core behaviour only, and no errors caused by the extension's absence (except where the spec requires `-32021`).
3. **No inference across requests.** On 2026-07-28 the server reads client extension support from the current request's `_meta` only.
4. **Peer data is untrusted.** Every extension settings object, `_meta` payload, token, JWKS document, skill manifest and server card is validated before use.
5. **No secrets in logs, errors or evidence.** Client secrets, assertions, access tokens and ID-JAGs never appear in output.
6. **Legacy behaviour is unchanged**, except where a row says otherwise. Revisions 2024-11-05 to 2025-11-25 keep their current wire behaviour. The existing 73 core tests and 20 integration tests stay green in every lane.
7. **Existing gates hold.** Coverage stays at or above the profile thresholds (legacy 80 %, stateless 84 %). `tools/checks/run_checks.py` passes. No new compiler or clang-tidy warnings.
8. **Token binding.** Credentials and tokens obtained from one authorization server are never sent to another.
9. **Verification fails closed.** If a token cannot be verified for any reason (unknown key, no usable key set, malformed token), the request is refused. The one bounded exception is JWV-09: keys already cached stay usable up to a configured maximum age while the JWKS endpoint is unreachable.

## 6. Packages

| ID | Deliverable | Depends on |
|---|---|---|
| T0 | Truthing: pins, registry, gate script, lanes, confirmed defects | none |
| F1 | Extension framework: the shared seams every extension needs | T0 |
| TSK | Tasks extension completed to the 2026-07-28 spec | F1 |
| APP | MCP Apps, server and client helpers | F1 |
| AU0 | OAuth foundation: token endpoint client, client authentication, JWT signing | T0 |
| OCC | OAuth Client Credentials | AU0, F1 |
| EMA | Enterprise-Managed Authorization | AU0, F1 |
| JWV | Built-in JWT access-token verifier with JWKS | AU0 |
| SKL | Skills over MCP, modern and legacy sessions | F1 |
| CRD | Server Cards | F1 |
| REL | Docs, examples, version 0.3.0, the final merge request | all |

Rules for new code:

- **Layout** (forced by `tools/checks`): `include/mcp/ext/<name>/x.hpp` maps to namespace `mcp::ext::<name>`, one top-level class or struct per public header. Sources go in `src/ext/<name>/` and are listed in `CMakeLists.txt`.
- **Tests:** unit tests are `tests/ext_<name>_*_test.cpp`, added with `mcp_add_test`, with CTest labels `ext;ext_<name>`.
- **Language level:** C++17, which is what the build pins. README and AGENTS.md say C++20 and are corrected in REL.

### 6.1 T0: truthing

Deliverables:

1. Vendored, pinned specs and schemas for the six extensions and the JWT RFCs listed in section 2, plus the refreshed core snapshot, listed in `MANIFEST.md`.
2. The scenario registry, the gate script and the evidence record writer.
3. The lanes of section 7 defined on GitLab CI (gating) and mirrored on GitHub Actions (advisory), with any lane missing on GitLab recorded as a blocker. The Node version the conformance suite and the TypeScript packages need is established here.
4. Each suspected defect below turned into a failing test, or recorded as refuted with the test that refutes it:

| ID | Suspected defect (from code reading, not yet reproduced) | Where |
|---|---|---|
| D1 | A modern `tasks/get` is rejected at parse time: the validator maps it to `GetTaskRequest`, and the pinned core schema has no task types | `src/schema/validator.cpp:829`, `src/jsonrpc/messages.cpp:466` |
| D2 | The router never evicts seen request ids and all stateless requests share one sender, so a second client reusing an id gets `-32600` | `src/jsonrpc/router.cpp:92-100,441-447` |
| D3 | `RequestContext::streamId` is consumed by the HTTP runner but never assigned, so server notifications on stateless HTTP may not reach the originating stream | `src/server/streamable_http_runner.cpp:443` |
| D4 | The client's result validation may reject results that carry extension fields | `src/client/client.cpp:407-418` |

5. Open facts, each resolved or carried as an explicit risk:
   - which Apps revision governs core 2026-07-28
   - whether `tools/list` may vary by client capability
   - which AI Catalog `specVersion` consumers accept
   - whether Skills clients must declare the capability
   - the exact result shape the TypeScript SDK 2.4.0 uses for Skills on legacy sessions
   - whether python-sdk#3800 and #3776 affect `mcp==2.2.0`
   - yaml-cpp: licence, and that it parses the frontmatter the Skills spec allows. A different library needs a new owner decision.
   - the JWT RFC pins for AU0/JWV are read; T0 collects the worked-example vectors (RFC 7515 A.2/A.3, RFC 7517 A.1/A.3) and locates the library test suites named in section 6.8 for porting

Acceptance: the gate script runs in CI and fails on a deliberately broken registry; D1 to D4 each have a recorded failing or refuting test; every lane either produces an evidence record or is listed as a blocker.

### 6.2 F1: extension framework

The existing tasks wiring is hard-coded. F1 turns it into shared seams. F1 cannot be closed on its own (section 8).

| Row | Requirement |
|---|---|
| F1-01 | Typed accessor for handlers: "did this client declare extension X, and with which settings". One call that works for modern requests (per-request `_meta`) and legacy sessions (negotiated at `initialize`). |
| F1-02 | Ergonomic opt-in on both sides: add an extension to server or client capabilities without rebuilding the whole capabilities object; `SimpleServer` gains the same hook. |
| F1-03 | Extension method registry: a method is bound to an extension id; when the extension is not enabled the server answers `-32601`; `-32021` helper with `data.requiredCapabilities.extensions[id]`. Tasks gating moves onto it. |
| F1-04 | `Mcp-Name` mapping is extensible per method, on client emit and server validate (`-32020` on mismatch). |
| F1-05 | Tool, resource and prompt handler contexts expose the raw request `_meta`. |
| F1-06 | HTTP route hook on the server runner: extra GET routes next to the MCP endpoint, plus `OPTIONS` support in the runtime. |
| F1-07 | Client `resultType` handling is extensible; unknown values stay invalid. |
| F1-08 | Settings validation: invalid ids and non-object settings are dropped; an unknown `revision` string means the extension is not enabled. |
| F1-09 | Client-side typed access to the server's advertised extensions in both modes. |
| F1-10 | Fixes for D2, D3 and D4 if T0 confirmed them. |

Unit tests (positive and negative for each row), including: accessor parity between modern and legacy; an extension method returns `-32601` when disabled and dispatches when enabled; header mismatch returns HTTP 400 with `-32020`; a custom route is served and an unknown path still returns 404; `OPTIONS` preflight; unknown `revision` disables the extension; a tool handler sees the caller's `_meta`.

Integration tests: Python `mcp==2.2.0` generic extension framework (`Extension`, `advertise`) against the C++ server and client, both directions, modern mode and legacy `initialize`, with an arbitrary test extension id. Conformance: `legacy-extensions` scenarios once conformance PR #518 merges (non-gating until then).

### 6.3 TSK: Tasks

Current state per requirement (IMPL = implemented, PART = partial, MISS = missing; S = server, C = client):

| Row | Requirement | S | C |
|---|---|---|---|
| TSK-01 | Advertise the extension in `server/discover` | IMPL | n/a |
| TSK-02 | Client declares the extension per request | IMPL | PART: no convenience API |
| TSK-03 | Never return `CreateTaskResult` without a declaration | IMPL | n/a |
| TSK-04 | `-32021` with `requiredCapabilities` when a task is required | IMPL | PART: surfaced raw |
| TSK-05 | Client handles both `CallToolResult` and `CreateTaskResult` | n/a | PART: raw JSON, no typed handle |
| TSK-06 | Server decides per request whether to create a task | PART: static per tool | n/a |
| TSK-07 | Task fields incl. nullable `ttlMs`, `pollIntervalMs` | IMPL | IMPL, lenient |
| TSK-08 | Flat `CreateTaskResult`, durable before the response | IMPL | n/a |
| TSK-09 | `tasks/get` returns the status variant, with `inputRequests` | IMPL, blocked by D1 | PART: raw |
| TSK-10 | `-32602` for unknown or expired task; TTL honoured | PART: tool tasks never expire | n/a |
| TSK-11 | `failed` only for JSON-RPC errors, with `statusMessage` | PART: a handler cannot produce `failed` | n/a |
| TSK-12 | In-task input: `input_required` plus `inputRequests` | PART: no handler API | n/a |
| TSK-13 | `inputRequests` keys unique for the task's lifetime | MISS | PART |
| TSK-14 | Never send `inputRequests` the client did not declare | MISS | n/a |
| TSK-15 | `tasks/update` ack, stale keys ignored, partial allowed | IMPL | PART: no fulfil loop |
| TSK-16 | `tasks/cancel` is an idempotent ack; handler gets a cancel signal | PART: terminal task returns `-32602`; no signal | PART: raw |
| TSK-17 | `notifications/cancelled` never cancels a task | IMPL | n/a |
| TSK-18 | `notifications/tasks` via `subscriptions/listen` with agreed ids and ownership check | PART: off by default, no auth check, ack echoes all ids | PART: untyped, errors dropped |
| TSK-19 | `-32021` for a task subscription without a declaration | IMPL | n/a |
| TSK-20 | No progress or log notifications on the task stream | IMPL | n/a |
| TSK-21 | `Mcp-Name: <taskId>` on get, update, cancel | MISS | MISS |
| TSK-22 | `tasks/result` and `tasks/list` removed for modern peers | IMPL | n/a |
| TSK-23 | Unguessable ids, per-request auth binding | IMPL; PART for subscribe | n/a |
| TSK-24 | Client polls to terminal, respects `pollIntervalMs`, handle is persistable | n/a | MISS |
| TSK-25 | MRTR input is resolved before the task is created | MISS | n/a |
| TSK-26 | Task messages are validated against the vendored ext-tasks `schema.json`, not the hand-written subset. Every modern task method parses off the wire (the fix for D1, if confirmed) | MISS | MISS |
| TSK-27 | `execution` is not emitted on `tools/list` for 2026-07-28 peers (it is not in that revision's `Tool` schema) | MISS | n/a |

One behaviour change is visible to existing users: on 2026-07-28 connections, cancelling a finished task returns an ack instead of `-32602` (TSK-16). The test at `tests/coverage_tasks_test.cpp:1195-1203` pins the old behaviour and is replaced. Legacy connections keep `-32602`, as the 2025-11-25 spec requires.

Unit tests: one positive and one negative scenario per row, plus: wire-level parse of every modern task method through `parseMessage`; handler API (task id, request input and wait, fail with JSON-RPC error, cancel signal, TTL and poll interval); key reuse rejected; undeclared input kind never sent; subscribe to another principal's task refused; typed client handle, poll helper with a fake clock, fulfil loop. Concurrency tests run under ThreadSanitizer.

Integration tests:

- **Conformance (gating):** `tasks-lifecycle`, `tasks-capability-negotiation`, `tasks-wire-fields`, `tasks-request-state-removal`, `tasks-mrtr-input`, `tasks-request-headers`, `tasks-dispatch-and-envelope`, `tasks-required-task-error`, `tasks-mrtr-composition`, against a C++ fixture server exposing the tools the suite requires (`greet`, `slow_compute`, `failing_job`, `protocol_error_job`, `confirm_delete`, `multi_input`, `test_tool_with_task`).
- **TypeScript requester (gating):** the `@modelcontextprotocol/ext-tasks` v2 client against the C++ server.
- **C++ client against a reference server:** no released reference server exists (Python `mcp` 2.2.0 and 2.3.0 have no tasks support). Recorded deviation DEV-1 in section 9.
- **C++ client against C++ server over real HTTP and stdio**, including `subscriptions/listen` end to end. This is self-interop and is labelled as such.

### 6.4 APP: MCP Apps

Server side:

| Row | Requirement |
|---|---|
| APP-01 | Register a UI resource: URI must start with `ui://`; content `mimeType` is exactly `text/html;profile=mcp-app`; exactly one of `text` or `blob`. Violations are rejected at registration. |
| APP-02 | Typed `_meta.ui` on the resource: `csp` (`connectDomains`, `resourceDomains`, `frameDomains`, `baseUriDomains`), `permissions` (`camera`, `microphone`, `geolocation`, `clipboardWrite`), `domain`, `prefersBorder`. Emitted on the content item and on the list entry. |
| APP-03 | Link a tool to a UI resource: `_meta.ui.resourceUri` and `visibility` (subset of `model`, `app`; default both). The deprecated flat `ui/resourceUri` key is off by default and can be switched on; when on it carries the same value. |
| APP-04 | Every tool's `resourceUri` must be readable. This is checked when the server starts, not at registration, so registration order does not matter; an unreadable link stops the start. A UI resource may be left out of `resources/list` but must be readable. |
| APP-05 | `clientSupportsApps(context)`: true only if the client's `mimeTypes` contains the exact MIME string. Works in modern and legacy mode. |
| APP-06 | A linked tool returns non-empty `content` with and without the extension. `tools/list` does not vary by client capability; branching happens inside `tools/call`. |
| APP-07 | Server advertises `extensions["io.modelcontextprotocol/ui"] = {}` when enabled. |

Client side:

| Row | Requirement |
|---|---|
| APP-08 | Opt-in declaration with `mimeTypes`, sent at `initialize` (legacy) or on every request (modern). |
| APP-09 | `_meta` on tools, resources and contents is passed through unchanged. |
| APP-10 | Helper to resolve a tool's UI resource: nested key first, then the flat key, and only if the value starts with `ui://`. |
| APP-11 | Typed parse of `_meta.ui` that tolerates unknown keys. |

Unit tests: each row both polarities; wrong MIME string, non-`ui://` URI, both `text` and `blob`, invalid `visibility` value all rejected; a client that sends `mimeTypes` without the exact string is treated as unsupported; fallback content asserted byte for byte with and without the declaration; nested key wins over a conflicting flat key.

Integration tests:

- Python `mcp==2.2.0` client (`advertise`) against a C++ Apps server: lists the tool, reads the `ui://` resource, checks MIME and `_meta.ui`, calls the tool with and without the declaration.
- C++ client against a Python `mcp==2.2.0` server built with `mcp.server.apps.Apps`.
- Known upstream issues that can make these fail for reasons outside this SDK: python-sdk#3800 (per-request capabilities do not reach handlers on stateless HTTP) and python-sdk#3776 (legacy `initialize` drops `capabilities.extensions`, unreleased fix). If T0 confirms them on 2.2.0, the affected direction runs over the transport that works and the gap is recorded as DEV-2.
- Validation of every emitted tool and resource against the ext-apps generated schema.
- No official conformance scenarios exist for Apps.

### 6.5 AU0: OAuth foundation

Today the SDK implements only `authorization_code` with PKCE, sends no client authentication at the token endpoint, does not parse the token response, and has no JWT code.

| Row | Requirement |
|---|---|
| AU0-01 | Token endpoint client: form-encoded POST, parse of the RFC 6749 success and error responses, `expires_in` recorded. |
| AU0-02 | Client authentication: `client_secret_basic`, `client_secret_post`, `private_key_jwt`. The method is chosen from AS metadata; default `client_secret_basic` when the field is absent. |
| AU0-03 | JWS signing and verification primitives for ES256 and RS256 through OpenSSL. Signing sits behind a signer interface so a key can live in an HSM or KMS. JWV reuses the verification half. |
| AU0-04 | Client assertion: `iss` = `sub` = client id; `aud` = the AS issuer as the sole value, never the token endpoint URL; `exp`, `iat` and a unique `jti`; header `typ` `client-authentication+jwt`; `alg` chosen from `token_endpoint_auth_signing_alg_values_supported`. (7523 §2-3; 8414 §2; 10070 §4.) |
| AU0-05 | AS metadata gains `token_endpoint_auth_methods_supported`, `token_endpoint_auth_signing_alg_values_supported`, `grant_types_supported`, `authorization_grant_profiles_supported`, `jwks_uri`. `authorization_endpoint` is no longer required. |
| AU0-06 | The metadata `issuer` must equal the issuer used to build the discovery URL, else the document is not used. |
| AU0-07 | The HTTP client takes a token provider: a token is re-acquired before expiry and once after a 401. |
| AU0-08 | `resource` (RFC 8707) is sent on every token request. Token endpoints must be HTTPS. Tokens never go in a query string. |
| AU0-09 | Tokens and credentials are bound to the issuing AS (invariant 8). |

Unit tests: token response parsing incl. malformed and error bodies; each authentication method's exact request bytes; assertion claims and header; signature verified with the public key; `alg: none` refused; issuer mismatch refused; plain-HTTP endpoint refused; refresh on expiry with a fake clock; exactly one retry after 401; a token from AS A is never sent after switching to AS B. Tests are named so the auth-off CI job excludes them, and the module compiles to stubs when `MCP_SDK_ENABLE_AUTH=OFF`.

### 6.6 OCC: OAuth Client Credentials

| Row | Requirement |
|---|---|
| OCC-01 | Client: `grant_type=client_credentials` with a JWT assertion (recommended) or a client secret, with `resource` and optional `scope`. No dynamic registration, no browser. |
| OCC-02 | Client: full discovery chain from a 401 challenge or the well-known fallbacks. |
| OCC-03 | Client: declare the extension; server: advertise it. Settings are `{}`. |
| OCC-04 | Server: resource-server behaviour is proven for client-credentials tokens: 401 with `resource_metadata`, audience check, 403 `insufficient_scope`. |
| OCC-05 | HTTP transport only. |

Unit tests: exact token request for both authentication modes; no `client_id` in the body in JWT mode; missing credentials fail before any network call.

Integration tests:

- **Conformance (gating):** `auth/client-credentials-jwt` and `auth/client-credentials-basic` against a C++ client fixture.
- Python `mcp==2.2.0` `ClientCredentialsOAuthProvider` and `PrivateKeyJWTOAuthProvider` against a C++ resource server that uses the built-in verifier (JWV), with a small test-owned authorization server in the Python fixture issuing JWT access tokens.
- C++ client against a Python `mcp==2.2.0` resource server, same test AS.
- Negative: wrong audience returns 401; missing scope returns 403; expired token triggers exactly one re-acquisition.

### 6.7 EMA: Enterprise-Managed Authorization

| Row | Requirement |
|---|---|
| EMA-01 | Client: RFC 8693 token exchange at the IdP: `grant_type=urn:ietf:params:oauth:grant-type:token-exchange`, `requested_token_type=urn:ietf:params:oauth:token-type:id-jag`, `subject_token` with a configurable type (`id_token`, `saml2`, `refresh_token`), `audience` = the resource AS issuer, `resource` always sent, optional `scope`. |
| EMA-02 | Client: the response must carry `issued_token_type` = the ID-JAG URN and `token_type` = `N_A`. |
| EMA-03 | Client: `grant_type=urn:ietf:params:oauth:grant-type:jwt-bearer` with `assertion=<ID-JAG>` at the resource AS, with client authentication. Never a redirect to the authorization endpoint. |
| EMA-04 | Client: `authorization_grant_profiles_supported` is read as advisory, not required. |
| EMA-05 | Client: when the access token expires, the ID-JAG is re-presented or a new one is obtained. No refresh token is assumed. |
| EMA-06 | Declaration and advertisement, settings `{}`. |
| EMA-07 | The identity assertion is supplied by the application through a callback. The SDK performs no SSO. |

Unit tests: exact bytes of both requests; wrong `issued_token_type` or `token_type` refused; RFC 6749 error bodies surfaced as typed errors; no authorization URL is ever built in this flow; the subject token never appears in logs.

Integration tests:

- **Conformance (gating):** `auth/enterprise-managed-authorization` against a C++ client fixture. The harness acts as IdP, AS and MCP server.
- C++ client (jwt-bearer leg) against a Python `mcp==2.2.0` AS using its `exchange_identity_assertion` hook.
- Python `IdentityAssertionOAuthProvider` against a C++ resource server that uses the built-in verifier.
- The spec pins ID-JAG draft-04; drafts 05 and 06 add stricter rules. Tests assert draft-04 behaviour and that draft-06 error codes (`invalid_target`, `access_denied`) are handled.

### 6.8 JWV: built-in JWT access-token verifier

Added by owner decision, written directly on OpenSSL (no JWT library; rationale in section 1). No MCP extension requires it; it removes the need for every server application to write its own verifier. No size estimate is given: the research figure of 250 to 350 lines covered only signing, verification and key import, not strict parsing, duplicate-key detection or the JWKS cache.

| Row | Requirement |
|---|---|
| JWV-01 | Implements the existing `OAuthTokenVerifier` interface. Opt-in. Application-supplied verifiers keep working unchanged. |
| JWV-02 | Structure: exactly three segments; strict base64url with no padding characters and no percent-encoding; header and payload are UTF-8 JSON objects; duplicate member names rejected (pre-scanned, because jsoncons keeps the first silently); configured token length cap; JWE and nested JWT refused. (7515 §2, §4, §5.2; 7519 §4, §7.2; 8725 §3.7.) |
| JWV-03 | Header: `alg` must be on the allowlist (RS256 and ES256 only by default); `alg: none` and HMAC refused; `crit` refused (no extensions understood); `jku`, `x5u`, `jwk`, `x5c` never followed or trusted; `kid` treated as an untrusted opaque lookup string. (7515 §4.1, §5.2; 8725 §3.1, §3.10; 9068 §4.) |
| JWV-04 | Signature over the exact received `header.payload` bytes. ES256: exactly 64 octets of raw R‖S, converted to DER via `ECDSA_SIG_set0` + `i2d_ECDSA_SIG` for `EVP_DigestVerify`; `crv` exactly `P-256`. RS256: key at least 2048 bits measured on the modulus. Any failed cryptographic operation refuses the token. (7515 §5.2(8); 7518 §3.3, §3.4; 8017 §8.2.2; 8725 §3.3.) |
| JWV-05 | Claims: `iss` exact match; `aud` present and containing one of the configured audiences, as string or array, case-sensitive; `exp` required with `now < exp`; `nbf` when present with `now >= nbf`; one configurable leeway for both (no RFC number for the skew). (7519 §4.1.3-5; 9068 §2.2, §4.) |
| JWV-06 | JWK selection: `kty` must match the algorithm; a JWK `alg` differing from the header `alg` excludes the key; inconsistent `use`/`key_ops` keys are skipped; unusable keys are skipped without failing the set; candidate keys for a kid-less token are capped. (7517 §4-5; 7515 App. D.) |
| JWV-07 | Scope: space-delimited `scope` string. A missing required scope yields the insufficient-scope result with `error="insufficient_scope"`, the required scopes and `resource_metadata` in the challenge; all required scopes in one challenge; an opt-out for deployments that carry no scope claim. (8693 §4.2; 6750 §3.1.) |
| JWV-08 | Every other failure returns 401 `invalid_token` with `resource_metadata`; verification fails closed (invariant 9); the token and its parts never appear in logs or evidence. |
| JWV-09 | JWKS retrieval over HTTPS with certificate verification, through the existing discovery fetcher; response size limit; cache with a configured refresh interval and a configured maximum age; at most one refetch per interval for an unknown `kid`. While the JWKS endpoint is unreachable, tokens signed by a key already in the cache keep verifying until the cached set exceeds the maximum age; a token whose key is not in the cache is refused; past the maximum age every token is refused. (8414 §2; 8725 §3.8. Refetch convention from OIDC §10.1.1; cache, limits and throttle are SDK policy, not RFC.) |
| JWV-10 | Opt-in strict mode for the RFC 9068 profile: `typ` must be `at+jwt` or `application/at+jwt` (media-type rules, so case-insensitive) and `iss`, `exp`, `aud`, `sub`, `client_id`, `iat`, `jti` must be present. (9068 §2.2, §4.) |
| JWV-11 | `audienceBound` set only after the audience check passed; task isolation key derived from issuer and subject, stable for the same principal; the application can authorize the `sub` (8725 §3.8). |
| JWV-12 | A token verification that has to wait (a JWKS fetch, a verifier on the verification executor) never holds an HTTP I/O thread: the request is parked and continues when the result is in (section 16.7). |

Unit tests, positive and negative for each row, in volume (owner request), with tests ported from established JWT libraries. Sources, in order of authority:

1. **RFC worked examples:** RFC 7515 App. A.2 (RS256 known-answer) and A.3 (ES256 known-answer); RFC 7517 App. A.1/A.3 (JWK sets); RFC 7519 §3.1 example. According to the library research, jwt-cpp's own suite does not include the RFC 7515 Appendix A vectors.
2. **Ported from established libraries (candidates):** the negative suites of PyJWT and jose (node); jwt-cpp's boundary tests (exact `exp` boundary, audience-array subsets, type confusion); cpp-jwt issue #102 (algorithm confusion); libjwt's 2026 advisories (algorithm confusion, forged `alg: none`); the NDSS 2026 JWT-library study (`https://www.ndss-symposium.org/wp-content/uploads/2026-f697-paper.pdf`) as a checklist of confusion classes. None of these suites has been read yet, and the advisory identifiers come from a research report and are unchecked: T0 reads each source, records what is actually ported, and keeps the licence notice of every ported file.
3. **Round-trip vectors:** cross-implementation tokens generated by PyJWT in the integration fixtures (below) must verify, and vice versa.

Concrete negative corpus (each its own test case):

- **Structure:** wrong segment count; `=` padding; whitespace in segments; percent-encoded characters (including the jwt-cpp `%3d` recursion class, impossible by construction; port one vector as documentation); non-object header; non-object payload; duplicate member names (must reject even though jsoncons keeps the first); trailing data after the JSON; 5-segment JWE form; oversize token; a JWKS document with duplicate `kid`s and with garbage bytes.
- **Header:** missing `alg`; `alg: none`; HS256 with the RSA public key as the HMAC secret; RS256 verified with the EC public key; `crit` present; `jku`/`x5u` present with the fetcher recorder observing zero URL fetches; hostile `kid` strings (URLs, traversal, binary) handled as opaque strings.
- **Signature:** RFC 7515 A.2/A.3 exact bytes; a 63- and a 65-octet ES256 signature rejected (leading-zero truncation class); ES256 from a non-P-256 key (P-384); RSA 1024 bits rejected; modulus measured in bits, not octets (the RFC 7518 §6.3.1.1 extra-leading-zero trap).
- **Claims:** issuer variants (scheme change, trailing slash, case) all rejected by exact match; `aud` string, array, absent, object; `exp` absent, exactly now (known RFC 7519 §4.1.4 boundary — reject, and document), one second future, fractional value; `nbf` future with and without leeway; leeway boundaries with the fake clock; `scope` absent, space-delimited, comma-separated (rejected as literal), array (rejected).
- **JWKS:** rotation causes exactly one refetch per switch; a second unknown `kid` within the throttle interval produces no fetch; a kid-less token tries at most the capped candidates; plain-HTTP `jwks_uri` refused; oversize JWKS refused; `x5c` ignored without a chain validator. Outage, with a fake clock: endpoint down and key cached within the maximum age (accepted, positive scenario); endpoint down and `kid` not cached (refused); endpoint down and cache past the maximum age (refused); endpoint down with an empty cache (refused).

Positive set: both algorithms round-trip; JWK `n`/`e` and `crv`/`x`/`y` key import (RFC 7517 A.1/A.3 vectors); a one-element `aud` array and a multi-element array containing the resource; strict mode accepting `at+jwt` and `application/at+jwt`; the token never appearing in captured logs. The whole JWV suite is excluded from the auth-off build.

Integration tests:

- The OCC and EMA interop lanes run the C++ resource server with this verifier, against JWT access tokens issued by the test authorization server, which is a different implementation (Python fixture), making the round-trip cross-implementation.
- Key rotation during a run: the test AS switches signing keys and publishes both; the first token signed with the new key is accepted after exactly one JWKS refetch, and a still-unexpired token signed with the old key keeps verifying. After the AS removes the old key and the cache refreshes, a token signed with it is refused.
- JWKS outage during a run: the test AS stops serving its JWKS; a token signed with a cached key is accepted, a token signed with an unknown key is refused.
- The conformance auth scenarios are client-side only and do not exercise the verifier.

### 6.9 SKL: Skills

The spec requires protocol 2026-07-28. By owner decision the SDK also serves Skills on legacy sessions (2025-11-25 and earlier), as the TypeScript and Python SDKs do.

Build: a Skills build option, on by default. Skills needs TLS and auth on (OpenSSL provides SHA-256); with the defaults that is already the case and nothing else has to be set. Explicitly turning TLS or auth off while Skills is on is a configure-time error that names the fix (turn Skills off as well); an explicit option is never overridden silently. yaml-cpp becomes a default dependency (`conanfile.py`, `cmake/Dependencies.cmake`, the installed CMake config). The auth-off CI lane sets Skills off.

Server side:

| Row | Requirement |
|---|---|
| SKL-01 | Advertise the extension (`directoryRead` setting, default false). `capabilities.resources` is declared as well. |
| SKL-02 | `skills/list` with pagination, `resultType`, `ttlMs`, `cacheScope`. A skill's manifest is never split across pages. |
| SKL-03 | `skills/get` by URI, also for unlisted skills. Unknown URI returns `-32602`. |
| SKL-04 | `Skill` object: `uri`, `frontmatter` identical to the file's frontmatter, `resources` as a complete array of `{uri, digest, size}` or exactly `"dynamic"`. Digest is `sha256:` plus 64 lowercase hex characters over the bytes served. The manifest includes `SKILL.md`. |
| SKL-05 | The last segment of the skill path equals the frontmatter `name`. `SKILL.md` is served as `text/markdown`. |
| SKL-06 | `resources/directory/read` exists only when `directoryRead` is true. Direct children only; child directories use `inode/directory`; a non-directory returns `-32602`. |
| SKL-07 | Registration from a directory on disk and from memory. Warn above 512 files or 16 MiB. |
| SKL-08 | Legacy sessions: the extension is advertised through `capabilities.extensions` at `initialize` and the same methods are served. The result shape follows the TypeScript SDK 2.4.0 (it omits `ttlMs` and `cacheScope`); T0 records the exact shape. |

Client side:

| Row | Requirement |
|---|---|
| SKL-09 | `skills/*` is called only after the server advertised the extension, in `server/discover` or at `initialize`; directory read only when `directoryRead` is true. |
| SKL-10 | Before a file is handed to the caller: size and digest are verified, and the file is in the manifest. |
| SKL-11 | `SKILL.md` frontmatter is compared field by field with the manifest. |
| SKL-12 | Nothing is fetched on connect, on list or on get. Files are read only on request. |
| SKL-13 | A skill is identified by server and URI, never by URI scheme alone. |

Unit tests: each row both polarities; digest of known vectors; a tampered byte, a wrong size and an unlisted file are each refused; frontmatter mismatch refused; YAML edge cases (quoting, multi-line strings, nested maps, non-string scalars) round-trip to the JSON the spec expects; malformed YAML rejected at registration; pagination boundaries; path traversal in a skill directory refused; `"dynamic"` manifests; directory read disabled returns `-32601`; a read counter proves no prefetch; the same server answers a modern and a legacy client.

Integration tests:

- **Conformance (gating):** server `sep-2640-skills-enumeration`, `-manifest`, `-directory`; client `sep-2640-client-no-prefetch`, `-verify-digest`, `-verify-size`, `-verify-frontmatter`.
- **TypeScript SDK v2.4.0 (gating):** both directions, on a modern connection and on a legacy session.
- Python: not in 2.2.0 or 2.3.0. Added when a release ships it.
- Every modern result validated against `ext-skills/schema/beta/schema.json`.

### 6.10 CRD: Server Cards

Not negotiated. Plain HTTP.

Server side:

| Row | Requirement |
|---|---|
| CRD-01 | Build a card from the server's identity: required `$schema`, `name` (pattern `publisher/name`, 3 to 200 characters), `version`, `description` (1 to 100 characters); optional `title`, `websiteUrl`, `repository`, `icons`, `remotes`, `_meta`. Invalid cards are rejected at construction. |
| CRD-02 | Serve `GET <mcp-endpoint>/server-card` with media type `application/mcp-server-card+json`, before authentication. |
| CRD-03 | CORS: `Access-Control-Allow-Origin: *`, `Allow-Methods: GET`, `Allow-Headers: Content-Type, If-None-Match`, `Expose-Headers: ETag`; `OPTIONS` preflight returns 2xx. |
| CRD-04 | `Cache-Control: public, max-age=3600`, a strong `ETag`, and `304` for a matching `If-None-Match`. |
| CRD-05 | The card does not contradict `server/discover` (name, version, title, description, protocol versions). |
| CRD-06 | Optional AI Catalog document at `/.well-known/ai-catalog.json`. |

Client side:

| Row | Requirement |
|---|---|
| CRD-07 | Fetch and validate a card; resolve URL templates, variables and headers; honour `ETag` and `Cache-Control`. |
| CRD-08 | `extensionsInfo` is exposed as trusted only if the card came over HTTPS from the same origin as `remote.url`, without a cross-origin redirect, and not from an inline catalog entry. |
| CRD-09 | Runtime values from `server/discover` win over the card. |

Unit tests: the upstream fixtures (3 valid, 6 invalid cards) plus boundary lengths and patterns; every header asserted; `304` path; a card that disagrees with discover is rejected at server start; each of the four trust conditions violated in turn; a `http://` card never yields trusted `extensionsInfo`.

Integration tests:

- A real HTTP round trip between the C++ client and the C++ server (self-interop).
- Conformance `sep-2127-server-card` (16 checks plus preflight) once conformance PR #605 merges; non-gating until then.
- No released reference SDK implements Server Cards. Recorded deviation DEV-3.
- Known upstream defects to work around, not copy: the `$schema` URL returns 404, and `schema.json` rejects fractional numbers and `null` in `JSONValue`.

### 6.11 REL: docs, examples, release readiness

- One example per extension under `examples/`, built in CI.
- `docs/extensions.md` lists each supported extension, its stage, the pinned spec commit and the supported protocol revisions (the extensions overview says SDK docs should do this). README Features and Compliance, `docs/api_overview.md`, `docs/security.md` and `docs/dependencies.md` describe proved behaviour only.
- README and AGENTS.md corrected from C++20 to C++17.
- `tests/integration/COVERAGE.md` gains extension sections and `reference_coverage_gate.py` is extended to gate them.
- Changelog entry incl. the TSK-16 behaviour change and the new default dependency (yaml-cpp).
- Version 0.3.0 prepared in lockstep: `VERSION`, README `GIT_TAG`, `docs/dependencies.md`, the consumer example, the documented Conan range. New constants pinned in `tests/sdk_version_test.cpp`.
- The single merge request into `main`.

## 7. Test lanes

Every lane is a CTest label behind a CMake option, so it runs locally first. GitLab CI is the gating host. GitHub Actions mirrors the lanes; its results are advisory.

| Lane | What runs | Today |
|---|---|---|
| L1 | Unit and in-process tests, legacy and stateless modes, Linux, macOS, Windows MSVC | both hosts |
| L2 | Auth-off build (`MCP_SDK_ENABLE_AUTH=OFF`) | both hosts |
| L3 | Integration against Python reference SDKs (`mcp` 1.30.0 and 2.2.0) | GitHub only; **to be added to GitLab** |
| L4 | Integration against TypeScript packages (SDK 2.4.0, ext-tasks), pinned by lockfile | **neither; to be added to GitLab, mirrored on GitHub** |
| L5 | Official conformance suite (`@modelcontextprotocol/conformance`, pinned) | **neither; to be added to GitLab, mirrored on GitHub** |
| L6 | AddressSanitizer and UBSan on L1; ThreadSanitizer on tasks and subscription tests | builds exist locally; not confirmed in CI |
| L7 | Coverage gate, `run_checks.py`, clang-tidy, clang-format | both hosts |

- A lane that does not exist is a blocker for the rows that need it. It is never a reason to drop those rows.
- GitLab CI is the primary and gating host (more runners, faster turnaround, per owner). `.gitlab-ci.yml` may be edited freely by the implementer. GitHub Actions runs the same lanes as a mirror; its results are advisory.
- The existing GitHub Actions failures are outside this plan and the owner fixes them separately: the Windows jobs fail at link time because that workflow does not pass `compiler.cppstd=17` to Conan, and one Linux job was killed by a runner shutdown signal (cause not established).
- The interop lanes reuse the existing `.linux-base` Docker template with added `pip install` and `npm ci` steps, pinned by lockfile; the macOS and Windows runners do not run them (as on GitHub today: ubuntu-24.04 only). The required Node version and where it is installed from are settled in T0; neither has been verified yet.

Per-extension interop peers, as verified on 2026-12-02:

| Extension | Python 2.2.0 | TypeScript | Conformance (merged) |
|---|---|---|---|
| Tasks | no | requester only (ext-tasks 0.2.3) | 9 server scenarios, no client scenarios |
| Apps | server and generic client | not checked | none |
| OCC | client; no AS grant | not checked | 2 client scenarios |
| EMA | client (jwt-bearer leg) and AS hook | client incl. IdP leg (not verified against a release tag) | 1 client scenario |
| Skills | no | yes, v2.4.0 | 3 server and 4 client scenarios |
| Server Cards | no | no | none (PR #605 open) |

## 8. Joint closing gates

Dependencies unlock starting a package, never completing it.

- **F1 closes with TSK and APP.** The framework is done only when Tasks runs on it and Apps uses it.
- **AU0 closes with OCC.** The foundation is done only when a real client-credentials flow passes conformance.
- **JWV closes with OCC.** The verifier is done only when it accepts a client-credentials token from a real authorization server end to end, and refuses the negative set.
- **Server and client halves of each extension close together.** A server-only or client-only extension is partial.
- **Any package whose acceptance needs L3, L4 or L5 stays in progress until that lane exists on GitLab CI.**

## 9. Recorded deviations

A deviation is not an approved reduction in scope. Each one names its unlock path.

| ID | What | Why | Rows | Unlock |
|---|---|---|---|---|
| DEV-1 | C++ tasks client is not tested against a reference server | No released reference server implements the 2026-07-28 tasks extension | TSK-05, 09, 15, 16, 21, 24 client side | A Python or TypeScript release with a tasks server; then add the lane and re-open the rows |
| DEV-2 | One Apps interop direction may be limited to one transport | python-sdk#3800 and #3776, if confirmed on 2.2.0 | APP-05, APP-08 | A Python release with the fixes; bump the pin |
| DEV-3 | Server Cards have no cross-SDK interop | No SDK has released it; conformance PR open | CRD-02 to CRD-09 | conformance#605 merges, or an SDK releases it |

Rows under a deviation can reach **locally exercised** at most. They become acceptance-verified only after the unlock. The release notes list them.

## 10. Milestone gates

All work happens on one branch, `feat/extensions`. Milestones are checkpoints on that branch, not merges. The branch is brought up to date with `main` at each milestone.

| Gate | Packages | What an outside reviewer can observe |
|---|---|---|
| M0 | T0 | The gate script fails on a broken registry. D1 to D4 each have a recorded test result. Every lane has an evidence record or a blocker entry. |
| M1 | F1, TSK | The nine conformance tasks scenarios pass against the C++ server for one commit. A handler can create, fail, cancel and request input on a task through public API. |
| M2 | APP, AU0, OCC, EMA, JWV | Python interop passes in both directions for Apps. The three conformance auth scenarios pass. A C++ server with the built-in verifier accepts a real client-credentials token and refuses the negative set. |
| M3 | SKL, CRD | The seven Skills conformance scenarios pass. TypeScript interop passes on modern and legacy sessions. A card served by the SDK validates against the pinned schema and fixtures. |
| M4 | REL | Docs match the evidence. One commit has passing evidence records for every lane and every non-deviated row. The merge request is ready. |

Consequence of the single merge request: it will be large. The milestone spot-checks on the branch are the review; the final merge request review confirms the evidence rather than re-reading every line.

## 11. Verification loops

- **Self-audit before a claim.** Before a package is reported as locally exercised: review the diff against the pinned spec text, attempt the falsification test for every fix, and record any check that was dropped for harness reasons, with the reason, verbatim.
- **Independent spot-check at every milestone gate.** A separate reviewer agent that has not seen the implementation session samples at least five rows per package in the gate. For each it reads the spec clause, reads the test, and runs it. Its report goes to the owner unedited. One mismatch reopens the affected rows and demotes every unsampled row of that package to partial until re-checked.
- **Lessons become gates.** A defect found during execution adds a registry scenario or a stricter check, not just a one-off fix.

Forbidden outcomes, by name: self-graded acceptance; a filtered run reported as a lane; self-interop reported as cross-SDK interop; a refusal test closing a positive row; a package closed on its interface; a silent shortcut documented after the fact; "implemented end to end" while a lane is blocked; debug code left in the accepted commit.

## 12. Separated powers

The implementer never does these alone:

| Action | Authorised by |
|---|---|
| Starting work on this plan | owner |
| Pushing the branch (expected once per milestone) | owner |
| Editing `.gitlab-ci.yml` | implementer (owner granted free edit rights on 2026-12-02) |
| Editing `.github/workflows/` | owner, after seeing the diff |
| Fixing the existing GitHub Actions failures | owner does this separately |
| Merging to `main`; pushing to GitHub (`itcv`) or GitLab (`origin`) `main` | owner |
| Version bump, tag, Conan publish | owner |
| A third-party dependency not named in this plan | owner. Named, and covered by adopting the plan: yaml-cpp (shipped); and test-only: the conformance package, the TypeScript SDK, the ext-tasks package, PyJWT |
| Changing a pinned spec commit or a reference SDK pin | owner |
| Accepting or extending a deviation | owner |
| Declaring a milestone gate passed | owner, after the reviewer agent's report |

## 13. Decisions

Decided by the owner on 2026-12-02:

| # | Question | Decision |
|---|---|---|
| 1 | Release shape | One release |
| 2 | Version | 0.3.0 |
| 3 | Branching | One branch, one merge request at the end |
| 4 | Events | Deferred until a reference SDK releases it |
| 5 | Interop lanes | Python, TypeScript and conformance lanes on GitLab CI (gating), mirrored on GitHub Actions (advisory) |
| 6 | Existing GitHub CI failures | Not part of this plan; the owner fixes them separately |
| 7 | YAML parser for Skills | yaml-cpp |
| 8 | Skills build option | On by default |
| 9 | Independent spot-check | A separate reviewer agent, reporting to the owner |
| 10 | Added to scope | Built-in JWT access-token verifier with JWKS; Skills on legacy connections |
| 11 | Not added | DPoP |
| 12 | JWT implementation | Written directly on OpenSSL, with a large ported test corpus (owner, after the jwt-cpp/jsoncons compile evidence and the recursion proof) |
| 13 | API keys (unspecified custom challenge scheme) | Not in scope. The SDK conforms to the spec's OAuth authorization framework; other challenge schemes stay with the applications that use them (owner) |
| 14 | CI hosting | GitLab CI is the primary and gating host; the implementer may edit `.gitlab-ci.yml` freely (owner). GitHub Actions runs the same lanes as a mirror |
| 15 | Pre-tag consumer dry-run | None. Consumers upgrade on their own schedule (owner) |
| 16 | JWKS endpoint unreachable | Tokens signed by cached keys keep verifying up to a configured maximum age; unknown keys are refused |
| 17 | TLS or auth explicitly off while Skills is on | Configure-time error |
| 18 | Research reports | Saved in the repository, uncommitted |
| 19 | This plan document | Committed on the new branch `feat/extensions`; not pushed |

Set by the implementer, no objection raised:

| Question | Default |
|---|---|
| C++ standard for new code | C++17, as the build pins; the docs are corrected |
| Deprecated flat `ui/resourceUri` key | Off by default, opt-in |
| TLS off while Skills is on | Treated like auth off (decision 17): a configure-time error. The owner's answer named auth only |

## 14. Definition of done

The work is done when, for one named commit on `feat/extensions`: every requirement row in section 6 that is not under a recorded deviation is acceptance-verified by an evidence record from that commit; every lane in section 7 exists on GitLab CI and has a passing record for that commit; the 73 core and 20 integration tests that pass today still pass; the gate script, coverage gate and lint checks pass; `docs/extensions.md` describes only behaviour that has evidence; every deviation is listed with its unlock path; and the owner has declared gate M4 passed. GitHub Actions results are reported but do not gate. Merging, tagging 0.3.0 and publishing are recorded separately and are not part of this definition.

## 15. Implementation record (2026-12-02)

State on 2026-12-02 (superseded in parts by section 16): work happened on `feat/extensions` (22 commits on top of `17e06b1`). Each package was implemented by a separate agent in its own worktree, merged and re-verified by the coordinator, then spot-checked by reviewer agents that had not seen the implementation; their findings were fixed in three rounds and the fixes of the first round were re-checked. The last round of fixes (subscription cancel over HTTP, shared SSE buffer caps, extension start validators, card-client deadlines, JWKS retrieval budget) passed its tests and the full verification below but was not reviewed again.

### 15.1 State per package

On 2026-12-02 every row was **locally exercised** at most, because no evidence record from GitLab CI existed. Section 16 records the first pipeline that produces them. The scenario counts below are those of 2026-12-02.

| Package | Rows | Unit scenarios (L1) | Python (L3) | TypeScript (L4) | Conformance (L5) | Rows without any cross-implementation scenario |
|---|---|---|---|---|---|---|
| F1 | 10 | 64 | 15 | 0 | 0 | F1-03 to F1-07, F1-10 |
| TSK | 27 | 84 | 0 | 8 | 12 | TSK-05, 13, 14, 17 to 20, 23, 24, 27 (client rows fall under DEV-1) |
| APP | 11 | 32 | 23 | 0 | 0 | APP-04 |
| AU0 | 9 | 89 | 0 | 0 | 0 | all (exercised indirectly through the OCC and EMA lanes) |
| OCC | 5 | 29 | 12 | 4 | 0 | none |
| EMA | 7 | 22 | 11 | 2 | 0 | none |
| JWV | 12 | 336 | 13 | 0 | 0 | JWV-02, 03, 10, 11, 12 |
| SKL | 13 | 54 | 0 | 7 | 11 | SKL-07 |
| CRD | 9 | 51 | 0 | 0 | 0 | all (DEV-3) |

879 registered scenarios in total. Every row has at least one positive and one negative unit scenario; the gate script enforces this for all 103 rows.

### 15.2 Verification run on the final tree (local, macOS arm64, Apple Clang, Node 26)

| Check | Result |
|---|---|
| Gating tests, all lanes (`ctest -LE "conformance_gap|reference_gap"`) | 220 of 220 pass: 104 unit, 38 Python interop, 60 conformance, 18 TypeScript interop |
| Known-gap tests | 9 fail as recorded: 4 are `mcp` 2.2.0 defects (python-sdk #3776, #3800), 5 are core 2026-07-28 conformance gaps that predate this work (15.4) |
| Auth-off build (`with_auth=False`, `with_skills=False`) | builds; 1 + 84 tests pass |
| AddressSanitizer + UBSan, unit lane | 104 of 104 pass (one test-code bug found and fixed) |
| ThreadSanitizer, tasks, subscriptions, transport, JWKS, client | 48 of 48 pass |
| Coverage gate | passes: legacy 83.50 % (threshold 80), stateless 85.17 % (threshold 84) |
| Package contract (`conan create` with `test_package`) | passes |
| `run_checks.py` including the scenario gate | passes |
| clang-format | no finding in new code; 124 findings remain in six files, all present at the baseline (local clang-format version differs from the one the code was formatted with) |

Not run on 2026-12-02: GCC 14 and MSVC builds, Linux, Node 24, and every GitLab job. All of them have run since (section 16).

### 15.3 Deviations recorded during implementation

| ID | What | Why | Unlock or decision needed |
|---|---|---|---|
| DEV-1 | As planned: the C++ tasks client has no cross-implementation peer | No released reference server implements 2026-07-28 tasks | unchanged |
| DEV-2 | Confirmed: on legacy sessions `mcp` 2.2.0 servers drop `capabilities.extensions`, and stateless servers do not see what a legacy client declared at `initialize`; four scenarios run non-gating under `reference_gap` | python-sdk #3776 (fixed on `main` 2026-10-27, not in 2.3.0). The stateless case has no upstream issue: #3800 (open) is related but reports the 2026-07-28 per-request path, and upstream may not intend legacy-on-stateless to work (checked 2026-12-04) | a Python release after 2.3.0 for the first two; for the other two an upstream answer, or drop the scenarios |
| DEV-3 | As planned: Server Cards have no cross-implementation test | nothing released; conformance PR open | unchanged |
| DEV-5 | Closed on 2026-12-05 (section 16.7): the server's authorization step is asynchronous, so JWV-12 is met | The original row named the executor hook as the mechanism; the mechanism is now a parked request | none |
| DEV-6 | Scenario registry is one file per package and lane under `tests/extensions/registry/`, not a single `scenario_registry.json` | Parallel packages could not share one file | none; the gate reads the directory |
| DEV-7 | Conformance suite pinned to the published npm package 0.2.0-alpha.12 (commit `f44482b`), not `96a6f94` | `96a6f94` is unpublished; the Skills checks are identical | none |
| DEV-8 | TypeScript peers are `@modelcontextprotocol/client` and `server` 2.4.0, `node` 2.1.2, `ext-tasks` 0.2.3; there is no `@modelcontextprotocol/sdk` 2.4.0 | the v2 SDK is split into packages | none |
| DEV-9 | `tasks-status-notifications` (conformance) is not wired | the pinned suite only returns a skipped check for it | a suite release that implements it |
| DEV-10 | APP-04 holds for every server that advertises Apps through `enableApps()`; a server that writes the capability by hand and never calls an Apps helper is not checked | core has no dependency on `ext/apps`; the check is installed by the helper | documented; none planned |
| DEV-11 | Version files were not changed to 0.3.0 | version bump is an owner action (section 12) | owner |
| DEV-12 | Closed on 2026-12-03: the GitHub workflow builds again (macos-15, bounded compile jobs, `compiler.cppstd=17` on Windows, auth-off with Skills off) and mirrors the TypeScript interop, conformance and sanitizer lanes as advisory jobs | the owner asked for it | none |

### 15.4 Findings outside the plan's scope

The official conformance suite, run for the first time, shows five core 2026-07-28 server gaps that predate this work (`tests/conformance_official/KNOWN_GAPS.md`): seven failing checks in `server-stateless` (error codes for a missing or unsupported protocol version, HTTP status for `initialize`, list-change notifications on listen streams), no progress access from tool handlers, no input-required results for prompts, and no JSON-RPC error return from plain tool handlers. They run non-gating under `conformance_gap`.

### 15.5 Behaviour changes for existing users

Listed in `CHANGELOG.md` under "Unreleased". The ones most likely to be noticed: yaml-cpp is a default dependency and `with_auth=False` also needs `with_skills=False`; discovery compares issuers exactly; a rejected bearer token gets `error="invalid_token"`; a client secret without a pinned issuer is refused; HTTP client connects time out after 30 s; `Client::start()` can throw on an authorization failure; `subscriptions/listen` responses stream live and are cancelled by closing the stream; cancelling a finished task on 2026-07-28 returns an ack.

## 16. Review resolution record (2026-12-03)

An external review of `17e06b1..e3af66a` (`REVIEW_FEAT_EXTENSIONS.md`, not committed) reported 7 blocking and 8 important findings and two groups of nits. All were confirmed except one sub-claim (tools registered in a later `SimpleServer::configure()` call were already covered by the start check).

### 16.1 How it was resolved

| Step | What | Result |
|---|---|---|
| Round 1 | twelve agents, one per file area, each with a failing test first | every finding fixed |
| Re-check 1 | fourteen independent reviewers, plus a completeness pass over every sub-claim | new defects in the fixes: client teardown, authorization-server fallback sending credentials to a second issuer, Server Card templates refusing valid `{baseUrl}` forms, SSE keep-alive comments, callback deadlock in `SseStreamChannel`, form validation refusing multi-select enums |
| Round 2 | eight agents | fixed |
| Re-check 2 | four reviewers on the riskiest areas | client teardown again, a use-after-free in request cancellation, session queue leak, `rebind()` race |
| Round 3 | four agents | fixed |
| Re-check 3 | two reviewers (client, HTTP client) | probe race with `start()`, timeouts disabled after a stop, SSE size limit refusing valid events |
| Round 4 | two agents | fixed; not reviewed again |

Linux GCC 14 sanitizer runs in a local container found three more problems on the way (two test-side reference cycles under LeakSanitizer, a shared exception object flagged by ThreadSanitizer, a task recorded as completed instead of cancelled during `Server::stop()`); all fixed.

### 16.2 Verification of the final tree

| Check | Result |
|---|---|
| GitLab pipeline 31694 (`b839f95`) | 13 of 13 jobs pass, including Windows MSVC, both sanitizer lanes, coverage, the three interop and conformance lanes, and `evidence:collect` (10 evidence records written and verified) |
| GitHub Actions run 47138054094 (`b839f95`, advisory) | all jobs pass except Windows Debug (one racy test, fixed in `f0208e8`) and one macOS job GitHub never started (runner capacity) |
| Local macOS, all lanes | 221 of 221 gating tests; 168 repeated runs of the lifecycle suites without a failure |
| Local Linux GCC 14, AddressSanitizer + UBSan and ThreadSanitizer | 105 of 105 each |
| Local coverage gate | legacy 84.30 %, stateless 85.74 % |
| Auth-off build, package contract (`conan create`) | pass |

1134 scenarios are registered (253 added by the review rounds); the gate still enforces a positive and a negative scenario for each of the 103 rows.

### 16.3 Open after the review

| ID | What | Decision needed |
|---|---|---|
| REV-1 | Closed by the second review (section 16.4), which re-read the round-4 changes and the router fix `db2dc92` | none |
| REV-2 | A request sent from an inbound handler on the stdio reader thread does not wait for the era probe (documented in `client.hpp`) | none planned |
| REV-3 | `Router`'s inbound completion pool is not joined by `Client::stop()`, so an error reporter can still be called after `stop()` returns when an asynchronous request handler throws late; predates the branch | none planned |
| REV-4 | Closed on 2026-12-05: scenarios SKL-N-820 and SKL-N-821 test the Windows branch of the Skills file reader with junctions and symbolic links, at registration and at read time. Run on a Windows machine with MSVC 19.4x; with the reparse-point checks disabled, three of the registration cases fail. The read-time cases are covered by a second check (final path), so they pass either way | none |
| REV-5 | Behaviour changes for existing users grew: `CHANGELOG.md`, section Changed | owner reads it before the version decision (DEV-11) |

### 16.4 Second external review (2026-12-04)

A second review of `e3af66a..db2dc92` confirmed the first review's blocking findings, all but one important finding and both nits as resolved, and named three important defects and four nits. They were fixed by the coordinator directly (no agent pool), with regression tests.

| Finding | Result |
|---|---|
| Important 1: a `Router` destroyed from its own dedicated timeout worker destroyed that worker's thread pool on the worker (use-after-free on POSIX, hang on Windows) | fixed: the pools go to a helper thread. Without the fix the new test fails under Linux AddressSanitizer (heap-use-after-free, then a hang) |
| Important 2: `Client::discover()` on a legacy-mode client was sent without the 2026-07-28 HTTP headers | fixed: the probe pushes the version in either mode and a failed probe restores the legacy header state |
| Important 3: unbounded `-32022` retry in `discoverPeer()`, and a retry version that stayed after a fallback | fixed: one retry; a failed probe keeps no retry version; `setProtocolMode(kStateless)`, the stateless configuration and the legacy fallback reset the version |
| Important 3, proposed restriction of the retry to versions from 2026-07-28 on | done on 2026-12-04 by owner decision (section 16.5) |
| Nit 1: a sampling entry of `inputRequests` was not checked against `CreateMessageRequest` | fixed |
| Nit 2: a zero size limit meant "unlimited" to the SSE parser and "the 8 MiB default" to the Server Card fetcher | fixed at the two callers: zero accepts no payload |
| Nit 3: the enterprise-managed flow resolves the token endpoint host before the identity assertion and again at connect | kept on purpose: the first resolution refuses a blocked target before the identity provider is contacted |
| Nit 4: directory budget multiplication, `#ifdef _WIN32`, extra `notifications/tasks` | budget saturates; a `tasks/update` that answers the last outstanding request no longer notifies; `#ifdef _WIN32` stays, because the repository's clang-tidy configuration (`readability-use-concise-preprocessor-directives`) rejects `#if defined(_WIN32)` there |

### 16.5 Owner decisions of 2026-12-04

| Decision | Result |
|---|---|
| Remove `SessionOptions::threading` | removed with `SessionThreading`, `HandlerThreadingPolicy` and `Executor`; nothing in `src/` read them. Source-breaking for code that set the option |
| Refresh the embedded `2025-11-25` schema | `schema.json` and `schema.ts` are upstream `c4c367f9`; the load-time `NumberSchema` patch is gone, the `ElicitResult.content` patch stays (still `integer` upstream) |
| Restrict the `-32022` retry to stateless revisions | the retry selects only from revisions `>= 2026-07-28`. With one such revision in the SDK the retry cannot fire today; it takes effect with the next revision. The two tests that pinned a retry with `2025-11-25` now assert that no retry happens |

### 16.6 After the merge: examples against a real identity provider (2026-12-04)

`feat/extensions` was merged to `main` as `24ce7eb` (merge request 6). Follow-up on branch `test/examples-e2e`:

| Item | Result |
|---|---|
| `oauth_client_credentials`, `jwt_resource_server` end to end | CTest label `idp_e2e` (`tests/idp_e2e/`), against Keycloak 26.8.2 in Docker: client secret, `private_key_jwt`, wrong secret, wrong audience |
| `enterprise_managed_authorization` end to end | Keycloak accepts the ID-JAG as the MCP authorization server (experimental feature `identity-assertion-jwt`). The enterprise IdP is a stand-in in the test script: Keycloak cannot issue an ID-JAG (keycloak#49998 open) and no server image was found that can |
| `consumer_find_package` | built against the installed SDK and run under `ctest -L examples` |
| Scenario registry | the `idp_e2e` tests are not registered as a lane in `tests/extensions/registry/`; they have their own CI job on both hosts |
| DEV-2 wording | corrected: python-sdk#3800 is related to the two stateless gap scenarios, not the same case |

### 16.7 Asynchronous authorization (owner decision of 2026-12-05, closes DEV-5)

Branch `feat/async-authorization`, from `main` at `0ec054a`.

**Problem.** The HTTP runtime called its request handler on an I/O worker and waited for the response. The server verified the bearer token inside that call, with its transport lock held. A verification that needed a JWKS retrieval therefore held one worker and the lock for up to `fetchTimeout` (10 s); with `tokenVerificationExecutor` the worker waited for the executor instead.

**Design.**

| Layer | Change |
|---|---|
| HTTP runtime | `setDeferrableRequestHandler()`: the handler returns a response, or nothing. For nothing the session keeps a timer wait pending (which keeps it alive, bounds the wait with `deferredRequestTimeout`, 30 s then `503`, and gives `stop()` something to cancel) and no thread waits. `resume(continuation)` may be called from any thread; the continuation runs on the session's strand and returns the response. The first of resume, deadline and stop wins |
| Token verifiers | `OAuthAsyncTokenVerifier::verifyTokenAsync()` returns the result when it is known now, otherwise calls a completion later. The JWT verifier implements it on `JwksCache::resolveAsync()`, which registers the lookup with the retrieval in flight; retrievals run on `refreshExecutor` or on a thread the cache starts |
| Streamable HTTP server | `handleRequestDeferrable()`. A request is handled in one pass unless its token cannot be verified at once. Then the first pass stops at the authorization step, which runs before anything is changed or called, and a second pass repeats the request with the verification result. The handlers were not rewritten into continuations |
| Runner | uses the deferrable path; its per-request cleanup runs once the response exists |

**Decisions taken while implementing.**

| Question | Decision | Reason |
|---|---|---|
| Precedence when both an executor and an asynchronous verifier are configured | the executor | it is an explicit option |
| Stale key set, no refresh executor | the request that finds it waits for the refresh (parked) | keeps the cache's documented rule "refreshed before use"; a withdrawn key is refused by that same request |
| Second pass finds a different verification request (session or scope resolver changed) | verifies again, waiting on the worker | rare; avoids an unbounded chain of deferrals |
| A deferred request that is never resumed | `503` after `deferredRequestTimeout` | a custom fetcher or verifier may never answer |
| Executor drops the verification task | the token is refused at once | as before, where the dropped task broke its promise |

**Not changed.** `StreamableHttpServer::handleRequest()`, `AccessTokenVerifier::verify()`/`verifyToken()` and `JwksCache::resolve()` still wait on the calling thread. A verifier that is neither asynchronous nor behind an executor still runs on the I/O worker with the transport lock held.

**Observed while reading the runner; fixed on 2026-12-05 (branch `fix/delete-after-refusal`).** The runner removed a session's server, and the transport's session with it, on every HTTP `DELETE` that carried a valid session id, whatever the response status was (so also after a `401` or `405`), and on every `404` (so also for an unknown path). It now asks the transport (`StreamableHttpServer::sessionState()`) and removes only a session the transport no longer holds as active. Three tests in `tests/server_streamable_http_runner_test.cpp` fail without the fix. This predates the extensions work.

**Independent review (two reviewers, read-only, before the first push).** The runtime, server and runner part had no defect; two remarks were taken up (the scope resolver runs twice for a deferred request, now documented; a handler that cannot defer no longer pays for a resume function). The cache and verifier part had two defects, both fixed:

| Finding | Fix | Test |
|---|---|---|
| A verification waiting for a retrieval shared ownership of the key cache, so the cache (and its refresh executor) could be destroyed on the retrieval thread | the verifier keeps the cache outside the state it shares with waiting verifications | JWV-P-412, which fails without the fix |
| Starting a retrieval on the cache's own thread joined the previous thread on the calling I/O thread, under the transport lock, while that thread could still be running callbacks | the new thread joins the previous one | none of its own |

**Tests.** JWV-P-406 to P-412 and JWV-N-406 to N-409 (`tests/extensions/registry/jwv_async.json`), and `tests/transport_http_deferred_test.cpp` for the runtime. JWV-P-410 parks six requests on a server with two event-loop threads and still gets the metadata document and a `401` answered.

## Appendix A: Events (deferred)

Not part of this release. Unlock: a reference SDK (Python `mcp` or the TypeScript SDK) releases Events. At that point the spec is re-pinned, the rows below are re-checked against it, and a new owner decision starts the work.

State on 2026-12-02: spec pin ext-events `c77b843`, added 2026-11-19. Open upstream issues on webhook 410 semantics (#21) and the verification handshake (#22), and one open question marked wire-breaking. Error codes `-32023` to `-32027` are not yet allocated in the core schema. Python PR #3822 and TypeScript PR #3209 are open. Conformance scenarios exist only in open PRs #521 and #541.

Prerequisite not in F1: the `subscriptions/listen` filter must accept extension keys, and `Mcp-Param-*` headers must be mapped per method.

Server side:

| Row | Requirement |
|---|---|
| EVT-01 | Advertise the extension (`listChanged` setting). Without it, `events/*` returns `-32601`. A client declaration is never required. |
| EVT-02 | Event type registry: `name`, `description`, `delivery` modes, `inputSchema`, `payloadSchema`. `events/list` with pagination. |
| EVT-03 | `notifications/events/list_changed` only on a listen stream that asked for `eventsListChanged`. |
| EVT-04 | `events/poll`: opaque cursor, `null` or absent means "now", `maxAgeMs`, `maxEvents`, `truncated`, `hasMore`, `nextPollMs`. `truncated` is true whenever the server applied its own replay ceiling. |
| EVT-05 | `events/stream`: `active`, `event`, `heartbeat`, `error`, `terminated` notifications, each with the subscription id; heartbeat always sent; resources released on cancel; streams exempt from the request concurrency cap. |
| EVT-06 | `events/subscribe` (webhook): `https` URL only; secret is `whsec_` plus base64 of 24 to 64 bytes, else `-32602`; a principal is required, else `-32024`; `refreshBefore` is `null` only if `ttlMs: null` was requested; subscription key is (principal, url, name, arguments). `events/unsubscribe`. |
| EVT-07 | No delivery before the endpoint is verified (challenge echo or allowlist). |
| EVT-08 | Delivery: `webhook-id`, `webhook-timestamp`, `webhook-signature` (`v1,` HMAC-SHA256 over `id.timestamp.rawBody`), `X-MCP-Subscription-Id`; timestamp and signature regenerated per retry; 410 and 413 are not retried; `lastError` limited to the six categories. |
| EVT-09 | SSRF protection at delivery time: resolve, check against special-purpose address ranges, connect to the validated IP with the original Host and SNI, never follow redirects. |
| EVT-10 | Error codes `-32023` to `-32027` with their `data` fields; `Mcp-Name` and `Mcp-Param-*` validated (`-32020`). |
| EVT-11 | Authorization checked at subscribe time and at delivery time. |

Client side:

| Row | Requirement |
|---|---|
| EVT-12 | `events/*` is sent only to a server that advertised the extension; routing headers are set. |
| EVT-13 | Poll loop: 1000 ms floor, immediate re-poll on `hasMore`, a `null` cursor is never persisted, dedup by `eventId` per subscription. |
| EVT-14 | Stream consumer: three missed heartbeats means the stream is dead; reconnect with jitter from the last cursor. |
| EVT-15 | Webhook secret generated from a CSPRNG; refresh before `refreshBefore`. |
| EVT-16 | Webhook receiver helper (headers plus raw body in, verdict out): verifies the signature over the raw body, accepts multiple signatures during rotation, rejects deliveries older than 5 minutes, dedups on `webhook-id`, answers `verification`, surfaces `gap` and `terminated`. Accepts standard and URL-safe base64 secrets. |
