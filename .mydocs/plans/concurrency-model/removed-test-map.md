# T0.8: tests bound to what the concurrency plan removes or changes

Inventory for plan item T0.8 (`.mydocs/plans/plan-concurrency-model.md`, sections 6.5-6.8, 8.6-8.11, Appendix C). Read-only: nothing was built or run.
Baseline: working tree at `8218cb1` (branch `feat/concurrency-model`), 2026-12-06.

Scope searched: every `*.cpp`/`*.hpp` under `tests/` (including `tests/integration`, `tests/conformance`, `tests/conformance_official`, `tests/interop_ts`), every file under
`examples/`, and every scenario in `tests/extensions/registry/*.json` (62 files, 1147 scenarios). Excluded: `tests/concurrency/gap_*_test.cpp`, `tests/concurrency/cm_*`
and `tests/extensions/registry/cm_*.json` (T0 work in progress; they assert the target model).

Each hit was read. A test is listed when its assertions, its test double (an `override` of a removed virtual) or its synchronisation depends on the item. A plain call
to `stop()` is not a binding.

Columns: **Fate** = what the owning package does with the test. **Row** = model row of plan section 8.1. Scenario ids are the test's registry tag (all found in
`tests/extensions/registry`).

## Group A: APIs removed (D7)

### A. Definite: `Client::waitForDeferredDeletions`, `Router::stopTimeoutWorker` / `isCurrentThreadTimeoutWorker` / `isCurrentThreadAnyTimeoutWorker`, `Transport::closeStreams` / `closeRequestStream`, `mcp::detail::InboundLoop`

| Test file:line | Catch2 case title | Scenario | What it binds | Fate | Row | Replacement effect to assert | Package |
|---|---|---|---|---|---|---|---|
| tests/jsonrpc_router_test.cpp:811 | Router::stopTimeoutWorker does not disable timeouts for subsequent requests | F1-P-973 | `stopTimeoutWorker`, `isCurrentThreadTimeoutWorker` (section 3), `RouterOptions::timeoutPool` (section 2) | delete | CM-09 | A request sent after an earlier one timed out, and after a stop issued from inside the cancel send, still completes with "Request timed out." and its `notifications/cancelled` is on the wire within timeout plus bound | RTR |
| tests/ext_framework_defects_test.cpp:2434 | Lifecycle: dropping last shared_ptr<Client> on any client-owned thread finishes deterministically via waitForDeferredDeletions | F1-P-611 | `waitForDeferredDeletions`, reaper deferral, `std::this_thread::get_id()` of six SDK thread roles (callbackDispatchPool_, asyncWorkPool_, SubscriptionWorker, stdio readerLoop_, Router timeoutPool_, HTTP GET listen inboundLoop_) | delete | CM-08 | Dropping the last `shared_ptr<Client>` inside each callback kind (response callback, listen timeout, subscription event, stdio notification, timeout path, HTTP listen notification) runs `~Client` before the drop returns, on the dropping thread; the handler functor is destroyed | CLI |
| tests/ext_framework_defects_test.cpp:3275 | Lifecycle: waitForDeferredDeletions throws logic_error on every client- and router-owned thread | F1-N-890 | `waitForDeferredDeletions` throwing `std::logic_error` on six thread roles | delete | CM-07 | Negative: `stop()` and dropping the last handle from each of those callback kinds throw nothing, and the callback counter stays fixed after the runtime is drained | CLI |
| tests/ext_framework_defects_test.cpp:4350 | Lifecycle: pre-main static Client holder survives static destruction after reaper exit guard | F1-P-893 | `waitForDeferredDeletions`, `DeferredClientReaper` static exit guard (global holder at :3214-3251) | delete | CM-08 | A Client whose last handle is released by a static holder during static destruction, after the shared runtime's exit holder ran, destroys its handler functor and the process exits with status 0 | CLI |
| tests/ext_framework_defects_test.cpp:4693 | Lifecycle: finished subscription workers do not touch client after marking done during concurrent reap and stop | F1-P-972 | `waitForDeferredDeletions` (:4801), SubscriptionWorker reaping | delete | CM-06 | Teardown-matrix cell "client, subscription open, stop from another thread": every listen future is ready (value or stop error), scope count zero after stop, clean under ASan | CLI |
| tests/ext_framework_defects_test.cpp:4405 | Lifecycle: callback worker stop concurrent with external stop does not run a second partial shutdown | F1-N-971 | `Transport::closeStreams` override and call count (:4440, :4616); stopMutex_ and deferred callback-pool join | rewrite | CM-07 | Negative: concurrent `stop()` from a response callback and from another thread calls `Transport::stop` exactly once and never concurrently; the external stop returns only after the callback body finished | CLI |
| tests/ext_framework_defects_test.cpp:2087 | Subscriptions: cancelSubscription does not call closeRequestStream or send cancel for inactive ids | F1-N-614 | `Transport::closeRequestStream` override in helper `GatedListenTransport` (:1686-1822, override :1723) and its call count | rewrite | CM-09 | Negative: `cancelSubscription` for a never-opened or already-ended id puts no `notifications/cancelled` on the wire and cancels no operation | CLI |
| tests/ext_framework_defects_test.cpp:2126 | Subscriptions: cancelSubscription racing SubscriptionWorker send still cancels stream on non-HTTP transport | F1-P-615 | `GatedListenTransport` override (returns false); SubscriptionWorker | rewrite | CM-09 | A cancel issued while `subscriptions/listen` is still inside `Transport::send` makes the listen future ready at once, and `notifications/cancelled` reaches the wire after the listen request | CLI |
| tests/ext_framework_defects_test.cpp:2178 | Subscriptions: timed-out listen never leaves an uncancelled stream or touches destroyed asyncWorkPool | F1-N-613 | `GatedListenTransport` override; asyncWorkPool | rewrite | CM-09 | Negative: a listen that times out before its send finished leaves no stream without a following `notifications/cancelled`; an HTTP listen that times out inside the token provider sends zero listen POSTs | CLI |
| tests/ext_framework_defects_test.cpp:4232 | Subscriptions: HTTP and gated-worker cancel immediately free cap slot for replacement listen | F1-P-895 | Section 2: `GatedListenTransport` override (returns true); SubscriptionWorker | rewrite | CM-09 | Cancelling while the listen send is in progress frees the subscription cap slot at once: a replacement `listen()` succeeds before the first send returns | CLI |
| tests/transport_http_client_test.cpp:1778 | closeLiveStreams and transport stop clear unconsumed early-cancelled request ids | F1-N-645 | Section 2: `Transport::closeRequestStream` on `makeStreamableHttpClientTransport` (:1820); section 1: see A' | delete | CM-07 | Negative: after transport `stop()`/`start()`, a request reusing id 1 is executed once and is not aborted by a cancel issued before the stop | HCL |
| tests/detail/thread_boundary_test.cpp:179 | InboundLoop reports exception through error reporter | none | `mcp::detail::InboundLoop` and its reporter component "InboundLoop" | delete | CM-01 | An exception thrown by a reader body started with `Runtime::spawnReader` is reported once through the error reporter and the reader ends | STD |

### A'. Same lineage, not named in Appendix C: `StreamableHttpClient::closeRequestStream` / `closeLiveStreams`

Both are 0.3.0-only public methods (`include/mcp/transport/http/streamable_http_client.hpp:70,78`, absent at `v0.2.5`), added in the same commits as the
`Transport` virtuals (`ca4a6cf`, `e7b7551`); `StreamableHttpClientTransport::closeStreams`/`closeRequestStream` only forward to them. The fates below assume HCL
removes them together with the virtuals (section 6.8: per-operation cancellation; the remembered early-cancel and recently-completed id sets have no counterpart).
If HCL keeps them, every row below becomes "keep unchanged".

| Test file:line | Catch2 case title | Scenario | What it binds | Fate | Row | Replacement effect to assert | Package |
|---|---|---|---|---|---|---|---|
| tests/transport_http_client_test.cpp:1395 | StreamableHttpClient::closeRequestStream unblocks send blocked before response headers arrive | F1-P-641 | `closeRequestStream`, `closeLiveStreams` | rewrite (title changes) | CM-09 | Cancelling a request blocked before response headers completes its send with the termination error within the bound; a later request reusing id 701 executes normally | HCL |
| tests/transport_http_client_test.cpp:1468 | closeLiveStreams and StreamableHttpClientTransport::stop unblock send before response headers arrive | F1-P-642 | Section 1 `closeLiveStreams`; section 2 (transport `stop()`) stays | rewrite (drop section 1, title changes) | CM-07 | Transport `stop()` unblocks a send blocked before headers with the termination error within the bound | HCL |
| tests/transport_http_client_test.cpp:1572 | Pre-header cancellation isolates sibling requests and legacy closeRequestStream aborts nothing | F1-N-643 | `closeRequestStream` by id, legacy `false` return | rewrite (title changes) | CM-09 | Negative: cancelling request A's operation completes only A while B's response arrives; on the legacy protocol a cancel aborts no other in-flight request | HCL |
| tests/transport_http_client_test.cpp:1727 | Late closeRequestStream after send completes does not cancel a subsequent request reusing the id | F1-N-644 | id-keyed cancel after completion | delete | CM-09 | Negative: cancelling an operation that already completed changes nothing; the next request reusing its id executes once | HCL |
| tests/transport_http_client_test.cpp:2128 | StreamableHttpClient::closeRequestStream cancels a reused request id blocked before executor dispatch | F1-P-872 | `closeRequestStream`, `closeLiveStreams` while in `headerAnnotationProvider` | rewrite (title changes) | CM-09 | Cancelling an operation blocked in `headerAnnotationProvider` completes it as aborted with zero executor calls | HCL |
| tests/transport_http_client_test.cpp:2425 | closeLiveStreams and transport stop interrupt pollListenStream and SSE resume reconnect backoff immediately | F1-P-875 | Sections 1 and 3 (`closeLiveStreams`, `closeRequestStream`); section 2 (transport `stop()`) stays | rewrite (title changes) | CM-07 | `stop()` cancels the GET-listen and SSE-resume backoff timers: no poll or resume GET is issued afterwards and `stop()` returns within the bound | HCL |
| tests/transport_http_client_test.cpp:3098 | Pre-dispatch send failure does not record request id as recently completed so a pre-registration cancel aborts the retry | F1-P-964 | recently-completed id set, pre-registration `closeRequestStream` | rewrite (title changes) | CM-09 | After a pre-dispatch send failure, cancelling the retry before dispatch completes it as aborted with zero executor calls | HCL |
| tests/transport_http_client_test.cpp:3238 | Late closeRequestStream after clean live SSE stream end does not cancel a subsequent request reusing the id | F1-N-965 | id-keyed cancel after stream end | delete | CM-09 | Negative: as F1-N-644, after a clean live SSE end | HCL |
| tests/transport_http_live_stream_test.cpp:1631 | closeRequestStream before send registers remembers the id and opens no stream | F1-N-406 | remembered early-cancel id | rewrite (title changes) | CM-09 | Negative: an operation cancelled before its send registers opens no live stream and sends no POST | HCL |
| tests/transport_http_live_stream_test.cpp:1693 | closeRequestStream before live stream attaches closes the server stream and leaves no live entry | F1-P-407 | `closeRequestStream` before attach | rewrite (title changes) | CM-09 | Cancelling before the live stream attaches closes the server stream and leaves no live entry | HCL |
| tests/transport_http_live_stream_test.cpp:1786 | closeRequestStream on legacy protocol returns false and remembers nothing | F1-N-408 | legacy `false` return | delete | CM-09 | Covered by the F1-N-643 rewrite (legacy cancel aborts nothing else) | HCL |
| tests/transport_http_live_stream_test.cpp:1812 | closeRequestStream pending id set is bounded and evicts the oldest unused ids | F1-P-410 | bounded remembered-id set | delete | CM-06 | No id set exists; the counting-Responder fixture of CM-06 sees exactly one completion per request across all cells | HCL |
| tests/transport_http_live_stream_test.cpp:463 | closeLiveStreams unblocks a live send and the server sees the stream closed | none | `closeLiveStreams` as the subject | rewrite | CM-07 | Transport `stop()` unblocks the live send with the termination error and the server sees the stream closed (in process and over HTTP) | HCL |
| tests/transport_http_live_stream_test.cpp:365 | Live listen stream delivers acknowledgment, notification and response in process | none | cleanup only (`ScopeExit` -> `closeLiveStreams`, helper :337-340) | rewrite (cleanup only) | CM-07 | Unchanged assertions; cleanup becomes transport stop/operation cancel | HCL |
| tests/transport_http_live_stream_test.cpp:376 | Live listen stream delivers acknowledgment, notification and response over HTTP | none | cleanup only (helper :337-340) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:388 | Live listen stream reassembles events split across reads | none | cleanup only (:405) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:424 | terminateStream ends a blocked live send in process and over HTTP | none | cleanup only (:435, :452) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:505 | HttpServerRuntime stop ends an open live stream promptly | none | cleanup only (:512) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:1421 | Live SSE event split inside data across header read and live tail arrives once | F1-P-400 | cleanup only (helper `runSplitSseScenario` :1371-1402) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:1438 | Live SSE multi-line data event split between data lines across header read and live tail | F1-P-401 | cleanup only (helper :1371-1402) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:1459 | Live SSE event split inside a UTF-8 sequence across header read and live tail | F1-P-402 | cleanup only (helper :1371-1402) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:1482 | Live SSE event split between CR and LF across header read and live tail | F1-P-403 | cleanup only (helper :1371-1402) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:1527 | Live SSE header read with a complete event plus half of a second delivers both in order | F1-P-404 | cleanup only (helper :1371-1402) | rewrite (cleanup only) | CM-07 | as above | HCL |
| tests/transport_http_live_stream_test.cpp:1551 | Live SSE stream reaching EOF with an unterminated trailing event discards it | F1-N-405 | cleanup only (:1573-1577, :1608-1612) | rewrite (cleanup only) | CM-07 | as above | HCL |

## Group B: APIs deprecated to no-ops (D7)

No test or example uses `Router::applySharedPools`, `StreamableHttpServerRunnerOptions::sharedCompletionPool` or `sharedTimeoutPool`.
Deprecating a field makes every remaining use a deprecation warning (invariant 9: no new warnings), so the package that deprecates rewrites the test.
`tests/server_streamable_http_runner_test.cpp:1512` (F1-P-462) and `:1944` (F1-N-785) use a test-owned `completionPool` that is never handed to the SDK: not bound.

| Test file:line | Catch2 case title | Scenario | What it binds | Fate | Row | Replacement effect to assert | Package |
|---|---|---|---|---|---|---|---|
| tests/jsonrpc_router_test.cpp:811 | Router::stopTimeoutWorker does not disable timeouts for subsequent requests | F1-P-973 | Section 2: `RouterOptions::timeoutPool` shared by two routers (listed and counted in group A) | delete | CM-09 | see group A | RTR |
| tests/jsonrpc_router_test.cpp:983 | Router destruction waits for a timeout handler that runs on a shared timeout pool | none | `RouterOptions::timeoutPool`; destructor waits for the running timeout handler | rewrite | CM-07 | Destroying the router while the outbound sender blocks inside the timeout's `notifications/cancelled` send waits for that sender to return, then returns; the request future holds "Request timed out." | RTR |
| tests/coverage_server_test.cpp:454 | coverage: routerOptionsOverride pools merge; async modern handler decorates on the shared pool | none | `RouterOptions::completionPool`, `timeoutPool` through `routerOptionsOverride` | rewrite | CM-16 | A configuration that still sets the deprecated pool fields compiles (warning suppressed locally), the fields are ignored, and a late legacy-handler response is still decorated with `_meta` serverInfo | RTR |
| tests/server_test.cpp:2521 | Task worker dropping the last Server reference invokes no errorReporter or task store write after Server destruction | TSK-N-783 | `routerOptionsOverride->completionPool` as a test synchronisation instrument (pool-idle wait :2675-2677, `join` :2685) | rewrite | CM-05 | Task work that drops the last Server reference: zero error-reporter calls and zero task-store writes after the Server is destroyed; the pool-idle wait becomes a drain of the runtime | RTR |
| tests/server_test.cpp:2823 | ToolTaskContext mutators after worker drops the last Server reference do not invoke task store | TSK-N-924 | `routerOptionsOverride->completionPool` (:2941-2950, `join` :2999) | rewrite | CM-05 | `ToolTaskContext` mutators called after the work dropped the last Server reference return false and never reach the task store | RTR |

## Group C: contracts that change

| Test file:line | Catch2 case title | Scenario | What it binds | Fate | Row | Replacement effect to assert | Package |
|---|---|---|---|---|---|---|---|
| tests/ext_framework_defects_test.cpp:3879 | Lifecycle: Client::stop throws logic_error without half-stopping transport from non-callback owned threads | F1-N-892 | `Client::stop()` throwing `std::logic_error` on kTransportInbound, kStdioReader, kSubscriptionWorker, kAsyncWorker and the Router timeoutPool_ worker | delete | CM-07 | `stop()` from the HTTP listen notification handler, a stdio notification handler, a subscription event, a task-augmented sampling handler and the timeout path returns, throws nothing, leaves the transport stopped, and no callback starts afterwards | CLI |
| tests/ext_framework_defects_test.cpp:3583 | Lifecycle: Client::stop joins Router timeout worker so no timeout handler runs after stop returns | F1-P-891 | `stop()` joining the router timeout thread; probe is reporter component "Router::handleRequestTimeout" | rewrite (title changes) | CM-07 | `stop()` from another thread while a user callback (the error reporter) runs on the timeout path returns only after that callback returned; nothing of the client starts afterwards | CLI |
| tests/ext_framework_defects_test.cpp:1826 | Lifecycle: stop() and ~Client() wait for stdio readerLoop_ during unexpected subprocess disconnect | F1-P-610 | `stop()` joining the stdio reader thread while it destroys a user functor | rewrite (title changes) | CM-07 | `stop()` during an unexpected subprocess exit returns only after the user functor destroyed on the disconnect path finished; nothing of the client runs afterwards | STD |
| tests/ext_framework_defects_test.cpp:4193 | stateless client: stdio notification handler calling sendNotification during start probe does not stall or fall back to legacy | F1-P-894 | notification handler invoked inline on the stdio reader before `start()` returns (:4222 reads the flag at once) | rewrite | CM-03 | A notification handler that calls `sendNotification` during the discover probe runs on the handler executor, its notification reaches the peer, and `start()` completes in stateless mode (flag awaited, not read at once) | CLI |
| tests/ext_framework_defects_test.cpp:3689 | Lifecycle: Client::stop releases stopMutex_ before destroying user functors and completes shutdown from callback worker | F1-P-892 | `stop()` from a callback worker (legal today and after); title names stopMutex_ | keep unchanged | CM-07 | (unchanged) `stop()` from a response callback completes the HTTP shutdown including the session DELETE; a functor destructor re-entering `stop()` on another thread returns | CLI |
| tests/ext_framework_defects_test.cpp:1521 | Subscriptions: 8 concurrent open Streamable HTTP listen streams do not starve listTools or callTool | F1-P-372 | comment relies on `kClientAsyncWorkerCount = 4` (:1577); assertions do not | keep unchanged | CM-15 | (unchanged) eight open listen streams do not delay `listTools`/`callTool` | CLI |
| tests/jsonrpc_router_test.cpp:381 | Router forwards active progress notifications and stops after completion | none | progress callback runs inline in `dispatchNotification` (plain vector read at once, :410) | rewrite | CM-03 | Exactly one progress callback for the active token runs on the callback strand before the response; none runs after the response was routed | RTR |
| tests/jsonrpc_router_test.cpp:433 | Router routes progress notifications by token without leaks | none | progress callbacks inline (:473-528) | rewrite | CM-03 | Each token's callbacks run on the callback strand, only for live tokens of matching type, none after their response | RTR |
| tests/jsonrpc_router_test.cpp:1042 | Router can be destroyed from its own timeout handler on a dedicated timeout worker | none | destroy from inside the timeout path; title names the dedicated worker | keep unchanged | CM-08 | (unchanged) the destructor returns inside the router's own callback and the future holds "Request timed out." | RTR |
| tests/jsonrpc/router_concurrency_test.cpp:228 | Router shutdown with in-flight requests completes without throwing | none | `sendRequest` invoked the outbound sender before returning (:263 reads the counter at once) | rewrite | CM-06 | All 100 outstanding futures hold an error after destruction (sender count awaited, not read at once) | RTR |
| tests/coverage_server_test.cpp:758 | coverage: handleNotification drops removed modern notifications but serves legacy ones | none | user notification handler inline in `Server::handleNotification` (:778) | rewrite | CM-03 | The legacy notification reaches the handler on the callback strand; the modern one never does (asserted after draining) | SRV |
| tests/coverage_server_test.cpp:854 | coverage: notifications/cancelled cancels open subscriptions by int and string request ids | none | stream-end callback inline in `handleNotification` (comment :922 "cancel is synchronous") | rewrite | CM-03 | `notifications/cancelled` by int and string id ends the matching subscription and its stream-end callback runs once on the callback strand; an unmatched id ends nothing | SRV |
| tests/server_modern_test.cpp:339 | modern removed notifications are dropped; legacy notifications dispatch | none | user notification handler inline (plain `bool`, :363) | rewrite | CM-03 | as coverage_server_test.cpp:758 | SRV |
| tests/ext_framework_server_test.cpp:524 | F1-03: an enabled extension's method and notification dispatch in both modes | F1-P-030 | extension notification handler inline (:548) | rewrite | CM-03 | The extension notification handler runs once per notification in both modes, on the callback strand | SRV |
| tests/ext_framework_server_test.cpp:551 | F1-03: a disabled extension's method answers -32601 and its handlers never run | F1-N-030 | negative read right after a synchronous dispatch (:574) | rewrite | CM-03 | Negative: after the callback strand is drained, the disabled extension's handlers ran zero times | SRV |
| tests/ext_framework_server_test.cpp:876 | Subscriptions: a caller cannot cancel another caller's subscription that uses the same request id | F1-N-006 | stream-end callbacks inline (:915-916) | rewrite | CM-03 | Negative: after draining, only Bob's subscription ended and Alice's stream-end callback never ran | SRV |
| tests/client_test.cpp:2080 | Client tracks URL elicitation completion notifications and ignores unknown IDs | none | client notification handler inline in `Client::handleNotification` (:2139-2161) | rewrite | CM-03 | The completion handler runs once for the known id on the callback strand, never for unknown or declined ids | CLI |
| tests/coverage_server_infra_test.cpp:767 | Session handler registration overwrite, role, stateless mode and async request | none | `Session::sendRequestAsync` placeholder callback inline (plain `bool`, :813) | rewrite | CM-03 | The stateless placeholder reaches the callback exactly once, on the callback strand | CLI |
| tests/coverage_client_test.cpp:615 | Coverage client: sampling task workers report rejections and failures | none | reporter component "Client::asyncWorkPool" (:726-731) and managed-post refusal of the removed pool | rewrite | CM-03 | A non-std exception from a task-augmented sampling handler is reported once through the error reporter; a task-augmented request handed to `handleRequest()` after `stop()` is refused with an error and creates no task (changed at M3, fix-check N4: before, the task was created and cancelled) | CLI |
| tests/coverage_client_test.cpp:970 | Coverage client: sendRequestAsync callback exceptions go through the pool reporters | none | reporter component "Client::callbackDispatchPool" (:1005-1010) | rewrite | CM-03 | A std and a non-std exception thrown by response callbacks are each reported once through the error reporter; later callbacks still run | CLI |
| tests/transport_http_server_test.cpp:896 | HTTP server verifies bearer tokens inline when no verification executor is configured | none | synchronous verifier runs on the calling thread (`verificationThreadId == this_thread`, :924) | rewrite | CM-03 | With no verification executor, a synchronous `OAuthTokenVerifier` runs on the blocking executor (fixture assertion), never on an I/O thread, and the request is answered 200 | HSV |
| tests/concurrency/destructor_safety_test.cpp:213 | Destroying active StreamableHttpServerRunner is bounded and releases HTTP resources | none | runner destruction waits for a running handler (pinned by plan 6.5) | keep unchanged | CM-07 | (unchanged) destruction waits for the running handler, then returns; the response is delivered and the port is rebindable | HSV |
| tests/concurrency/destructor_safety_test.cpp:180 | Client destructor is bounded with in-flight async work | none | a pending `sendRequestAsync` callback never runs after destruction | keep unchanged | CM-07 | (unchanged) see open item 4 | CLI |
| tests/client_test.cpp:540 | Client stop prevents pending async callbacks and teardown does not hang | none | a pending `sendRequestAsync` callback never runs after `stop()` | keep unchanged | CM-07 | (unchanged) see open item 4 | CLI |
| tests/client_test.cpp:580 | Client destructor stops async callback execution without explicit stop | none | as :540, via the destructor | keep unchanged | CM-07 | (unchanged) see open item 4 | CLI |
| examples/jwt_resource_server/main.cpp:145 (and README.md:10) | (example, no case) | none | comment "the verifier checks tokens on the HTTP I/O threads" | rewrite (comment) | CM-03 | Text states that a synchronous verifier runs on the blocking executor | HSV |

## Counts

Rows per group (group B's first row is the group A test, counted once in A):

| Group | Rows | delete | rewrite | keep unchanged |
|---|---|---|---|---|
| A (definite) | 12 | 7 | 5 | 0 |
| A' (conditional on HCL removing the two `StreamableHttpClient` methods) | 24 | 4 | 20 (11 of them cleanup only) | 0 |
| B | 4 | 0 | 4 | 0 |
| C | 26 | 1 | 18 | 7 |

Rows per package (A, B, C; A' separately):

| Package | A | B | C | Total | A' |
|---|---|---|---|---|---|
| RTR | 1 | 4 | 4 | 9 | 0 |
| CLI | 9 | 0 | 12 | 21 | 0 |
| HCL | 1 | 0 | 0 | 1 | 24 |
| SRV | 0 | 0 | 6 | 6 | 0 |
| HSV | 0 | 0 | 3 | 3 | 0 |
| STD | 1 | 0 | 1 | 2 | 0 |
| Total | 12 | 4 | 26 | 42 | 24 |

Examples: none uses a removed or deprecated API; one comment (jwt_resource_server) states a changing contract. CM-16 ("examples unchanged except those that used
removed 0.3.0-only APIs") therefore applies to all examples.

## Group D: active scenarios of T0 itself that a later package retires

Added after the grounding sweep of 2026-12-06 (plan Appendix D.8). The inventory above excluded the `gap_*` suites. These active cases pass today because they
observe a contract the plan changes, or because a defect of another row masks the effect. Each one is retired or rewritten in the commit of the package named.

| Scenario or cell | What it observes today | Changes with | Fate | Package |
|---|---|---|---|---|
| GAP-P-604 (`gap_contracts_test.cpp`) | stdio: a request handler runs on the transport reader thread, and the next notification runs there after it returned | D4, D5 (handlers leave the reader; G-04) | rewrite to CM-03/CM-10: the handler does not run on the reader | STD |
| GAP-P-605 (`gap_contracts_test.cpp`) | HTTP: a request carried in a POST response is handled on the caller's thread before the call returns | D4 (Appendix C: where request handlers run) | rewrite to CM-03 | CLI, HCL |
| GAP-P-606 (`gap_contracts_test.cpp`) | HTTP: a request on the GET listen stream and the next notification run on the listen thread, in turn | CM-03, D4, D5 | rewrite to CM-03 | CLI, HCL |
| GAP-P-603 (`gap_contracts_test.cpp`) | A throwing error reporter on the router's timeout path is contained and the next timeout still fires | RTR removes the timeout pool (6.6) | rewrite onto the runtime timer, or delete with the pool | RTR |
| GAP-N-303 (`gap_http_server_test.cpp`) | A resume function called after `stop()` and destruction drops its continuation at once | HSV, if a stopped runtime drops continuations asynchronously | keep; relax the immediate check to a bounded wait if needed | HSV |
| GAP-P-505, GAP-P-509 to GAP-P-511 (`gap_http_runner_test.cpp`) | Depend on the documented spare server and on which request triggers a factory call | HSV's single registry | keep the assertion, rewrite the set-up | HSV |
| Matrix cells `server-stdio/legacy-handler-future-pending/external-thread/stop` and `.../task-work-function/stop` | All three effects pass | They pass only because the read loop is parked on the handler future (G-04) and so never reads the late message; the sibling cells, where the loop sits in the read, fail under G-28 | expected to fail if G-04 is fixed before G-28; both close in STD | STD |

## Registry scenarios that will be retired

All retired ids are on extension row F1-10 ("fixes for D2, D3 and D4", required, polarity both). F1-10 has 61 positive and 50 negative scenarios today; after every
retirement below it keeps 55 positive and 44 negative, so the row stays covered without new scenarios. To keep each retired effect traceable, the replacement
scenario should list both rows (`"rows": ["CM-xx", "F1-10"]`); the gate needs no change for that.

Definite:

| Retired id | Polarity | Replacement that keeps the effect | Row F1-10 positive / negative after retirement |
|---|---|---|---|
| F1-P-973 | positive | RTR, CM-09 positive (timeout after an earlier timeout and after stop from the cancel send) | positive: CM-09 replacement + 55 remaining F1-P-*; negative unaffected |
| F1-P-611 | positive | CLI, CM-08 positive (last handle dropped in each callback kind, destroyed before the drop returns) | positive: CM-08 replacement; negative unaffected |
| F1-N-890 | negative | CLI, CM-07 negative (stop/drop from each callback kind throws nothing; counter fixed after drain) | negative: CM-07 replacement + 44 remaining F1-N-*; positive unaffected |
| F1-N-892 | negative | CLI, CM-07: the contract inverts. Positive replacement: stop from the five origins completes; negative replacement: no `std::logic_error`, no callback after stop | both: CM-07 pair |
| F1-P-893 | positive | CLI, CM-08 positive (static-destruction release after the runtime exit holder, exit status 0) | positive: CM-08 replacement |
| F1-P-972 | positive | CLI, CM-06 matrix cell (client, subscription open, stop from another thread) | positive: CM-06 cell |
| F1-N-645 | negative | HCL, CM-07 negative (a cancel issued before stop never reaches an operation after restart) | negative: CM-07 replacement |

Conditional (only if HCL removes `StreamableHttpClient::closeRequestStream`/`closeLiveStreams`):

| Retired id | Polarity | Replacement | Row F1-10 |
|---|---|---|---|
| F1-N-644 | negative | HCL, CM-09 negative (cancelling a completed operation affects no later operation reusing its id) | negative: CM-09 replacement |
| F1-N-965 | negative | same CM-09 negative, after a clean live SSE end | negative: CM-09 replacement |
| F1-N-408 | negative | the rewritten F1-N-643 (legacy cancel aborts nothing else) | negative: F1-N-643 |
| F1-P-410 | positive | CM-06 counting-Responder fixture (exactly one completion per request) | positive: CM-06 |

Scenarios whose test is rewritten keep their id. Their case title must change where it names a removed mechanism: F1-N-614, F1-P-615, F1-N-613, F1-N-971, F1-P-891,
F1-P-610, and (A' only) F1-P-641, F1-P-642, F1-N-643, F1-P-872, F1-P-875, F1-P-964, F1-N-406, F1-P-407. Titles that go stale while the test stays valid:
F1-P-892 (stopMutex_), F1-P-612 (Client::mutex_), F1-P-613 and F1-N-613 (asyncWorkPool), jsonrpc_router_test.cpp:1042 (dedicated timeout worker).

## Open items: not classified

1. **Appendix C omission.** `StreamableHttpClient::closeRequestStream` and `closeLiveStreams` (0.3.0-only) are not listed; group A' depends on HCL's decision.
   `Server::applySharedThreadPools` (0.2.5, `include/mcp/server/server.hpp:89`) is not in Appendix C or D7 either; no test or example uses it.
2. **DEV-2 versus stop.** `tests/jsonrpc_router_test.cpp:593` ("Router destruction completes promptly and resolves blocked inbound requests") and
   `tests/jsonrpc/router_concurrency_test.cpp:302` ("Router shutdown during concurrent dispatchRequest completes all promises") require router destruction to
   return within 150 ms / 500 ms while legacy handler futures are pending, and to complete them with an error. `tests/concurrency/destructor_safety_test.cpp:213`
   (pinned by plan 6.5) requires runner destruction to wait for a pending legacy future whose body is running. Today the difference comes from the HTTP I/O thread
   blocking on `.get()`. The blocking-executor adapter of 6.6 must decide whether `stop()` waits for a pending legacy future; until RTR/HSV decide, these two router
   tests can be neither kept nor rewritten.
3. **Synchronous return values on the router.** 12 test cases in 5 files (`jsonrpc_router_test.cpp`, `jsonrpc/router_concurrency_test.cpp`,
   `concurrency/concurrent_routing_test.cpp`, `coverage_server_infra_test.cpp`, `runtime_limits_test.cpp`) assert the `bool` of `Router::dispatchResponse`;
   `jsonrpc_router_test.cpp:534` and `:702` assert `emitProgress` right after `dispatchNotification(notifications/cancelled)`. Plan 6.6 keeps `sendRequest` and
   `dispatchRequest` only; if RTR posts inbound dispatch to the strand, these bind.
4. **Plan ambiguity on pending callbacks at stop.** Invariant 4 ("exactly one completion ... on stop, destruction") versus 6.5 step 1 ("no callback starts after
   `scope.close()`"). `destructor_safety_test.cpp:180`, `client_test.cpp:540` and `:580` pin "a pending `sendRequestAsync` callback is never invoked". Listed in C
   as keep unchanged on the 6.5 reading.
5. **stdio `run()` at EOF.** 18 in-memory `run(input, output, ...)` cases (`server_stdio_runner_test.cpp`, `coverage_server_infra_test.cpp`,
   `ext_apps_server_test.cpp`) read the output after `run()` returns and expect every response written; true today because handlers run inline on the reader.
   STD must keep "run() drains in-flight requests at EOF" or they change. Plan section 6.8 does not say.
6. **Which thread calls user executors and resume functions.** JWV-N-404 (`auth_oauth_client_jwt_server_test.cpp:621`, asserts the verification executor is
   called on the thread of the synchronous `handleRequest`), JWV-P-406 (`:678`, resume runs on the key-retrieval thread) and JWV-P-408 (`:747`, resume runs on the
   verification-executor thread). They stay valid only if HSV keeps the synchronous `handleRequest` pipeline on the caller and calls `HttpResumeFunction` inline.
7. **Contracts with no binding test found.**
   - "Session not initialized" after a runner restart or while a session closes: no test asserts the string or the JSON-RPC error. Every
     DELETE/eviction test already expects 404.
   - `serializeExecutorCalls` on the built-in HTTP path: all 17 settings in tests use a user `RequestExecutor`, which D9 keeps.
   - Pool sizes and thread counts: no test asserts an SDK thread count.
   - Serial stdio versus concurrent HTTP handlers: no test asserts handler ordering or overlap. The only positional stdio output assertion
     (`coverage_server_infra_test.cpp:272`) orders reader framing errors.

## Examined, not bound

F1-P-370 and F1-P-371 (they tolerate deferred destruction through `eventually`), F1-P-612, F1-P-613, F1-P-373, F1-P-617, F1-N-617, `client_test.cpp:486` (the callback
thread is compared with the caller's thread), `client_test.cpp:612`, the serializeExecutorCalls tests at `transport_http_client_test.cpp:937`, `:1000`, `:1056` and
`:1101` (user executors), `transport_http_server_test.cpp:927` and `:972` (user executor), JWV-P-308, JWV-P-311, JWV-N-322, JWV-P-404, JWV-P-405, JWV-N-405 and
JWV-P-412 (thread comparisons against user executors only), TSK-P-781, TSK-N-921, `transport_http_runtime_test.cpp:336` (does not assert the thread count),
`transport_threading_test.cpp:539` (accepts 202 or 404), `coverage_server_test.cpp:489`, `coverage_server_infra_test.cpp:639` (comment only, polls), TSK-17
notification tests (negative and still true), and `examples/bidirectional_sampling_elicitation` (relies on the target behaviour, CM-10).

## M3 outcome: rows of CLI, HCL and STD (client half)

Recorded on 2026-12-09 for gate M3 (plan Appendix G). Every row above that names CLI, HCL or STD was compared with the tree: the case was looked up by its scenario
tag, or by its title when it has none, and its body was compared with the body at `f9ef667`, comments and white space left out. "Planned" is the Fate column above.
The registry case of every scenario below equals the Catch2 title.

**HCL's decision on group A'.** `StreamableHttpClient::closeLiveStreams()` and `closeRequestStream()` stay public. They cancel the operations of one client, hold
no thread, and the early-cancel and recently-completed id sets behind them stay as well. Only the two `Transport` virtuals are removed (Appendix C); the SDK's own
HTTP transport cancels a listen through its private interface (`src/transport/http_client_transport.hpp`), and a transport of an application gets
`notifications/cancelled`. By the rule stated in A', all 24 rows are "keep unchanged": each case has its old title and its old body, and none of the four
conditional registry ids is retired.

| Row | Planned | Done | Where the effect is asserted now |
|---|---|---|---|
| F1-P-611 | delete | rewritten, id kept | "Lifecycle: dropping the last shared_ptr<Client> inside a call the client made destroys the client"; CM-P-068, CM-N-072 |
| F1-N-890 | delete | deleted, id retired | CM-N-065 (stop from each callback kind throws nothing and no callback starts afterwards), CM-N-072 |
| F1-P-893 | delete | rewritten, id kept | "Lifecycle: a Client released by a static holder during static destruction is destroyed there" |
| F1-P-972 | delete | rewritten, id kept | "Subscriptions: a listen stream that ends at once and a concurrent stop leave nothing that touches the client" |
| F1-N-971 | rewrite | rewritten | "Lifecycle: stop from a response callback and stop from another thread stop the transport once". The `closeStreams` override and its count went with the virtual |
| F1-N-614 | rewrite | rewritten | "Subscriptions: cancelSubscription sends no cancel for an id that was never opened or has ended" |
| F1-P-615 | rewrite | rewritten | "Subscriptions: a cancel issued while the listen request is being sent ends the listen at once and follows the request on the wire". Fails when the cancel that follows the request is taken out |
| F1-N-613 | rewrite | rewritten | "Subscriptions: a listen that times out before its request was sent leaves no stream without a cancel". Fails when the cancel that follows the request is taken out |
| F1-P-895 | rewrite | rewritten | "Subscriptions: a cancelled listen frees its slot at once for a replacement listen" |
| F1-N-645 (HCL) | delete | section 2 deleted, section 1 kept, id kept | "closeLiveStreams clears unconsumed early-cancelled request ids". Section 2 called `Transport::closeRequestStream` on the transport of `makeStreamableHttpClientTransport()`, which is gone. The transport's `stop()` clears the ids through the function that section 1 tests |
| `InboundLoop` case (STD) | delete | deleted, no replacement | The class is gone. Its successor (`src/runtime/reader_thread.hpp`) is private, so no test may include it, and the one body the SDK gives it is `noexcept`: a read that fails becomes a report and a disconnect on the deliver strand (GAP-P-009 for a message over the size limit). The exception boundary around the body cannot be reached through the public API |
| F1-N-892 | delete | rewritten, id kept: the contract inverted | "Lifecycle: Client::stop returns and stops the transport when a handler or the timeout path calls it"; CM-N-065 |
| F1-P-891 | rewrite (title changes) | retitled, body unchanged | "Lifecycle: Client::stop returns only after a call of the error reporter on the timeout path has returned" |
| F1-P-610 (STD) | rewrite (title changes) | rewritten | "Lifecycle: stop() and ~Client() wait for a user functor that is being destroyed after the stdio child exited" |
| F1-P-894 | rewrite | rewritten, title kept | The handler's flag is awaited, not read at once |
| F1-P-892 | keep unchanged | retitled, one section title changed, assertions unchanged | "Lifecycle: Client::stop destroys user functors with nothing locked and completes shutdown from a response callback" |
| F1-P-372 | keep unchanged | unchanged | One comment corrected: it named `kClientAsyncWorkerCount`, which is gone |
| `client_test.cpp`, URL elicitation completion | rewrite | rewritten, title kept | The handler's effect is awaited |
| `coverage_server_infra_test.cpp:767` | rewrite | unchanged | Nothing to rewrite: `Session::sendRequestAsync()` is a compatibility wrapper that touches no transport and no thread. It calls the callback with the placeholder on the calling thread, as before |
| `coverage_client_test.cpp:615` | rewrite | rewritten, title kept | See the row in group C |
| `coverage_client_test.cpp:970` | rewrite | rewritten, retitled | "Coverage client: sendRequestAsync callback exceptions are reported and do not stop later callbacks" |
| `destructor_safety_test.cpp:180` | keep unchanged | assertions changed (decision D19, Q12) | Title kept. The pending callback has run once, with an error, when the destructor returns, and does not run again |
| `client_test.cpp:540` | keep unchanged | rewritten, retitled (D19, Q12) | "Client stop completes a pending async callback with an error and teardown does not hang" |
| `client_test.cpp:580` | keep unchanged | rewritten, retitled (D19, Q12) | "Client destructor completes a pending async callback with an error without explicit stop" |
| GAP-P-604 (group D, STD) | rewrite | rewritten, active | "contracts: a stdio client's request and notification handlers run on the handler executor" |
| GAP-P-605, GAP-P-606 (group D, CLI and HCL) | rewrite | rewritten, active | "contracts: an HTTP client's handlers for messages in a POST response run on the handler executor, not on the caller's thread"; "... on the GET listen stream run on the handler executor" |

Differences from the plan, in short: of the six ids that CLI and HCL were to retire, one is retired (F1-N-890). The other five were kept because the effect could
still be tested in the same place (F1-P-611, F1-P-893, F1-P-972, F1-N-892, F1-N-645). The three cases of open item 4 changed with the owner's answer to Q12. The
matrix cells of group D (`server-stdio/...`) belong to the server half of STD and stay for M4.

Open items this closes: 1 (first sentence: the two `StreamableHttpClient` methods stay, see above; `Server::applySharedThreadPools` is SRV's) and 4 (answered by
decision D19, Q12: `stop()` calls a pending callback once with an error before it returns).

Not changed here, for REL (decision D18, wording): titles and comments of active scenarios outside the three packages that still say "completion pool", "timeout
pool" or "timeout worker" (`gap_contracts_test.cpp`: GAP-P-601, GAP-P-602, GAP-P-603; `gap_router_test.cpp`: GAP-P-102, GAP-N-104 and the comments around them).

## HSV H1-residual follow-up: workerThreadCount test re-points (2026-12-10)

`HttpServerOptions::workerThreadCount` is runner-only since the runtime migration (H1): a standalone `HttpServerRuntime`
ignores it and the runner consumes it (it sizes the runner's private runtime). The tests bound to the old meaning:

| Row | Planned | Done | Where the effect is asserted now |
|---|---|---|---|
| `transport_http_runtime_test.cpp:346` "HttpServerRuntime worker thread count is configurable" | rewrite (title changes) | rewritten | "HttpServerRuntime runs on the process runtime by default and on the runtime it is given": the default section asserts the standalone runtime serves on the process runtime; the injected section asserts `Runtime{ioThreads=1}` sizing. Runner-side sizing stays witnessed by the live runner tests (`server_streamable_http_runner_test.cpp`, `gap_http_runner_test.cpp`) |
| GAP-P-316, GAP-P-317 (G-76) | re-point | re-pointed, titles changed | "http runtime: with one I/O thread a second connection is answered while another connection's handler is parked" / "... with two I/O threads ...": `probeWhileParked` builds an explicit `Runtime{ioThreads=N}` (workerThreadCount is a dead knob on the standalone path). The rows stay proved by the parked-handler probe |
| Standalone `workerThreadCount` assignments (`transport_http_deferred_test.cpp`, `transport_http_live_stream_test.cpp`, `transport_http_runtime_test.cpp`, `auth_oauth_client_jwt_server_test.cpp`, `gap_http_server_test.cpp`) | dead knob | removed | No assertion depended on them (the knob governs nothing on the standalone path); the live runner-side uses are untouched |
