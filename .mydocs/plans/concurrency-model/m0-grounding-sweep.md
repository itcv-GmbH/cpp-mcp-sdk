# Gate M0: grounding sweep of every pre-fix scenario (2026-12-06)

Four read-only reviewer reports, unedited. They were commissioned after round 1 of the spot-check (`m0-spot-check.md`) found a prefix scenario that demanded behaviour nobody had promised and an active scenario that pinned a defect of another row. Each reviewer classified every scenario of its slice: U = ungrounded prefix assertion, P = active case pins a defect, T = timing decides. They read the working tree on top of `d3119df`; nothing was built or run. What was done about the findings is in the plan, Appendix D.8.

---

## Report: SweepRouterHttpClient

Checked 43 scenarios (31 prefix, 11 active, 1 planned) and flagged 9: 5 U, 4 P, 0 T.

## Flagged scenarios

| id | class | file:line of the assertion | what it demands | why it is ungrounded / which row it pins | suggested action |
|---|---|---|---|---|---|
| GAP-P-104 | U | `tests/concurrency/gap_router_test.cpp:430-437` | A request armed with a 100 ms timeout before `stopTimeoutWorker()` still completes with "Request timed out." | `router.hpp:163-166` says the opposite: once the call returns, "no timeout handler from the stopped worker will run"; only a *later* `sendRequest()` gets a new worker. Today's code does what the header says. The "lose its timeout" clause of G-18 is about a request that races the stop. D.4 narrowed G-18 to the use after free, which N-103 already covers. RTR removes this API (App. C, D7), so the case can never become active. | Drop. If the race clause is wanted, test a request sent *after* the stop; the header promises that one a new worker. |
| GAP-N-104 | U | `gap_router_test.cpp:661`; setup at `:620`, `:629` | An injected `timeoutPool` whose last reference the router holds is not destroyed on its own worker. | The case first drops the caller's references (`options.timeoutPool.reset()`, `pool.reset()`). `router_options.hpp:26,30` forbids that: "The caller owns the lifetime of the pool; it must outlive all Routers using it". `router.cpp:503` also treats such pools as externally owned. The self-join only happens after that precondition is broken. No plan rule says the router will tolerate it, and D7 turns the field into a no-op. Confidence is moderate, because the `shared_ptr` type invites this use. | Cite a contract: change `router_options.hpp:26,30` to say the router may hold the last reference and releases it off its own workers (then CM-08 grounds the case). Otherwise drop it. |
| GAP-N-603 | U | `gap_contracts_test.cpp:1166` | The lock-order paragraph in `router.hpp:56-64` is removed unless some code path nests outbound then inbound. | The paragraph is a conditional rule ("when both are needed: outbound first"). The d3119df record shows 0 nestings in either direction (21 outbound sites, 10 inbound sites), so the code never breaks it. A rule that is never exercised is not a stale one. Invariant 6 asks for exactly this kind of "documented below" rule. The only justification is the text of G-31. The case turns green only when M2 removes both mutexes (RTR/REL), and that is not a G-31 confirmation. | Reword it as an active guard, "no router path nests inbound → outbound" (passes today). Stop counting it among G-31's confirmed stale statements. |
| GAP-P-230 | U | `gap_http_client_test.cpp:1363` | `setAvailabilityCallback({})` called from a second thread returns while the running callback is still waiting for it. | Contradicts `sse_stream_channel.hpp:31-34`: "Clearing or replacing the callback waits for any in-flight invocation of the previous callback on other threads". Plan 6.8:283 keeps the public interface. `AsyncScope::join` (6.3:202, "from outside, that means until empty") keeps the same wait. D8 keeps waiting for a running callback without limit. Changing a callback threading contract is the owner's call (section 14:585), and no decision is recorded. The deadlock is the documented consequence of a callback that waits for its own replacer. A `close()` from another thread does not wait today. | Drop, or get an owner decision first and cite it. G-32 for the channel is then only reachable through that decision. |
| GAP-P-231 | U | `gap_http_client_test.cpp:1396` | `clearHook()` called from another thread returns while the hook that handed work to that thread is still running. | Contradicts `request_cancellation.hpp:159-161`: `clearHook` "waits until any in-flight hook invocation on another thread has returned". The plan does not change this: 6.3 `CancelSource` says nothing about deregistration, the join rule at 6.3:202 applies, and section 14 reserves the change to the owner. | Same as GAP-P-230. |
| GAP-P-603 | P | `gap_contracts_test.cpp:1233` | The throwing error reporter is called a second time with component "Router::timeout callback". | That second report exists only because `handleRequestTimeout` calls `options_.errorReporter(...)` directly (`router.cpp:957`, `:968`) instead of `reportError()`, so the reporter's exception escapes to the boundary. This is the G-16 pattern: the row names the identical call at `router.cpp:1086`, and N-101 is its prefix case. Routing all three calls through `reportError()`, the natural G-16 fix, turns this CHECK red. RTR also removes the timeout pool and its boundary (6.6:244). Confidence is moderate, because G-16's text names only `:1086`. | Keep "the next timeout still fires" and "a throwing reporter is contained". Drop the CHECK on the component name. Record the case's retirement at RTR. |
| GAP-P-604 | P | `gap_contracts_test.cpp:1373-1374` | stdio: the request handler runs on the transport reader thread, and the notification that follows runs on the same thread after the handler returned. | This is the mechanism of G-04 (a handler on the single reader deadlocks when it awaits the peer). SRV/STD close G-04 with D4 (handlers on the handler executor). D5 makes request handlers concurrent while notifications go to the callback strand (6.4). Both CHECKs go red when G-04 closes. | Retire with D4: list it with CM-03/CM-10 as replacements (`removed-test-map.md:7` excludes the gap suites). Or keep only `requestThread != this_thread`. |
| GAP-P-605 | P | `gap_contracts_test.cpp:1406-1408` | HTTP: the handler for a request carried in a POST response runs on the caller's thread, and its answer is posted before `ping` returns. | Pins the inline delivery that M4, 6.4 and D4 replace (App. C: "Where request handlers run → handler executor"). It goes red when CLI/HCL land. No single Appendix A row names this, so it pins a planned contract change rather than a recorded defect, with the same effect on CI. | Same as GAP-P-604. N-608 already observes the caller-thread fact itself. |
| GAP-P-606 | P | `gap_contracts_test.cpp:1431-1432` | The handler for a request on the GET listen stream and the following notification run on the listen-loop thread, one after the other. | The listen loop is an SDK I/O thread. CM-03 ("User code never runs on an I/O thread"), M4 and D4/D5 change both facts, so it goes red at CLI/HCL. | Same as GAP-P-604. |

No T: every prefix case that fails today does so on one of these:
- a bound on something that never happens while the gate is held;
- a deterministic state or exception check;
- a crash;
- a text check.

## Grounding of the non-flagged prefix scenarios

- GAP-P-101: plan 6.6:242 (a ready legacy future completes at once) and the RTR acceptance at 8.6:421.
- GAP-P-102: plan 6.6:242 and D7 (the injected completion pool becomes a no-op).
- GAP-P-103: plan 6.5:230, inv 4, CM-06. The error-response shape matches what `~Router` does (`router.hpp:112`).
- GAP-P-105: spec `.docs/requirements/mcp-spec-2026-07-28/spec/basic/index.md:50-51`. Only ids still awaiting a response are forbidden; the router already applies this rule to inbound ids (`router.cpp:609-613`).
- GAP-P-110: plan 6.5:235, CM-08, safety (use after free).
- GAP-N-101: doc `router_options.hpp:19-20` ("If not set, errors are silently suppressed") and `router.hpp:89`.
- GAP-N-102: inv 4. A send that fails must not leave an entry counting against `maxConcurrentInFlightRequests`.
- GAP-N-103: safety (use after free at `router.cpp:1096`).
- GAP-P-201: CM-09 and D9.
- GAP-P-202: CM-09 and plan 6.6:240.
- GAP-P-204: CM-11 and D9.
- GAP-P-205: CM-11 and D9.
- GAP-P-210: plan 6.8:264 (`sessionTerminationTimeout`, 2 s), inv 5, no-hang.
- GAP-P-215: plan 6.8:263 and 8.8:447 (the listen loop restarts after an error).
- GAP-P-216: plan 8.8:447 (restart after a 404 followed by re-initialisation).
- GAP-P-220: doc `streamable_http_client_options.hpp:50-51` (`errorReporter`).
- GAP-P-225: inv 2, inv 6, plan 6.8:260, no-hang. `Impl::mutex` is held across the user's executor call. I read "Legacy … serializes all operations" (`streamable_http_client.hpp:35`) as meaning HTTP exchanges, not a getter.
- GAP-N-201: spec `mcp-spec-2025-11-25/spec/basic/transports.md:213-217` (a 404 ends the session) and plan 6.8:260 ("installs nothing"). `terminateSession` already bumps the epoch (`client.cpp:2170-2172`); the 404 branch does not.
- GAP-N-601: doc `client.hpp:110` names a `SessionOptions::threading` member that does not exist.
- GAP-P-601: doc `streamable_http_server_runner_options.hpp:28-30` promises `hardware_concurrency` workers; `streamable_http_runner.cpp:50` uses 4.
- GAP-N-602: same doc against the same code.
- GAP-N-604: doc `oauth_server_authorization_options.hpp:32-33` ("A task the executor drops refuses the token"), no-hang.
- GAP-N-605: the source comment at `streamable_http_server_authorization.cpp:482-483` contradicts the by-reference capture of the task.
- GAP-N-606: plan 6.5:234, inv 5, CM-07 (App. C changes `client.hpp:415-419`).
- GAP-N-607: plan 6.5:234, inv 5, CM-07.
- GAP-N-608: plan App. C and D4. REL rewrites "router/I/O thread" in `handler_types.hpp:26`, `router.hpp:67-71` and `client.hpp:120-124`.

Active scenarios checked and not flagged, because no Appendix A row records what they assert as a defect:
- GAP-P-203, P-207, P-208 are the controls with `serializeExecutorCalls` off, which D9 keeps.
- GAP-P-206 and P-211 assert that `stop()` returns and the session DELETE is sent, which 6.8:264 keeps.
- GAP-P-218 is the restart after `stop()`/`start()` that 8.8:447 asks for.
- GAP-P-602's deferred handler body still runs off the caller's thread under 6.6:242.

## What I could not judge

- **GAP-N-105:** planned, with no test case to judge.
- **GAP-N-608:** whether it shows a stale statement depends on wording. On HTTP the caller's thread carries out the exchange, so calling it an "I/O thread" is arguable. The case is grounded through D4 and the REL rewrite, not as a statement that is wrong today, yet D.4 counts it as confirmed stale.
- **GAP-P-601 depends on the core count.** With `hardware_concurrency() ≤ 4`, the documented count matches the code's 4, so the prefix case passes today and `run_isolated_scenarios.py --verify` would report it on such a runner. N-602 covers the same claim without this dependency.
- **GAP-N-102 precondition:** `REQUIRE(firstFailed)` at `gap_router_test.cpp:563` relies on running out of file descriptors so that arming the timer throws. Once timers run on an executor that already exists (RTR, 6.6:240), arming cannot fail that way. The case would then fail on the precondition, not the defect; it should SKIP when the failure cannot be forced.
- **Retirement is not recorded for four cases:**
  - P-104 and N-103 call `stopTimeoutWorker()`, which RTR removes.
  - P-602 and P-603 exercise the completion and timeout pools that 6.6:244 removes.

  `removed-test-map.md:7` excludes all `gap_*` suites, so none of these four has a recorded retirement.
- **Hard-coded strings that are not defects (no class applies):** P-220 checks the exact component "StreamableHttpClientTransport" and message, and P-602 checks the component "Router::dispatchRequest". A later rewording turns these red for a cosmetic reason.
- **Error shape in P-103 and P-110:** both require a JSON-RPC error response. Section 9.2 effect (a) also allows the future to hold an exception. I treated the error-response shape as grounded by `~Router`'s documented behaviour, but the plan does not pin it.
- **Nothing was built or run.** The reasons the cases fail today come from reading the code and the d3119df evidence records.

---

## Report: SweepHttpServerStdio

**Checked 49 scenarios (42 prefix, 7 active). Flagged 7:** 3 Class U, 3 prefix Class T, and 1 active case with the same timing risk as the T cases. No Class P found.

## Flagged scenarios

| id | class | assertion | what it demands | why it is ungrounded / timing could decide | suggested action |
|---|---|---|---|---|---|
| GAP-P-312 | U | `tests/concurrency/gap_http_server_test.cpp:810` (the parked handler is only released at `:815`) | `stop()` called in handler B returns within 10 s while handler A of the same runtime is still parked | This contradicts the plan. Section 6.5 (plan `:232`) says that when `stop()` returns, no handler of the object is running except frames inside `stop()`. The `join()` rule (`:202`) waits for every invocation not inside `join()`. D8 (`:603`) says `stop()` waits for a running user callback without limit. A correct HSV fix makes B's `stop()` wait until A gives up after about 30 s, so the case stays red after the fix. | Reword: release A before waiting on `stopReturnedSignal`, and optionally assert that `stop()` has not returned while A is parked. Or drop it: P-309 already covers `stop()` from a handler. |
| GAP-P-307 | U | `gap_http_server_test.cpp:684` | On a 409 for a stream id that is still open, `StreamClosedHandler` is called with that id (`"listen-dup"`) | The handler's doc says "the transport has already freed the stream … whoever tracks the id can release it" (`streamable_http_server.hpp:37-44`). Here the stream is still open. The runner's handler (`streamable_http_runner.cpp:779-794`) cancels the subscription for that id, which is the live first one. Appendix D.4, row G-27 (plan `:909`) itself says the fix needs a report that cannot cancel that stream. | Drop the `closed.ids()` check and keep the 409 check and the "first stream untouched" check. Reword once HSV defines a not-opened report that cannot reach the open stream. |
| GAP-P-409 | U | `gap_server_stdio_test.cpp:1574`, `:1578` | After an initialize that timed out, the same client accepts and sends a second initialize and completes the handshake | Nothing promises this. The documented state machine only moves forward (`session.hpp:79-80`), and `session.cpp:514` enforces "initialize only from Created". Plan 6.7 says nothing about it; row G-23 (`:671`) names the stuck state, not a fix. The spec has no retry rule and forbids cancelling initialize (`cancellation.md:39`), so the server may still process the first initialize and then receive a second. Invariant 7 says wire behaviour stays unchanged unless a row names the change. A fix that moves the session to a terminal failed state also closes G-23 and fails this case. | Get an owner decision: retry or terminal failure. Until then, reword to "not wedged" (a later request fails with a clear error; `stop()` and a fresh client work), or drop. |
| GAP-P-306 | T, plus U on the doc | `gap_http_server_test.cpp:660-661` | Immediately after the push returns, the stream is freed and the closed report has been delivered by an availability callback that calls `close()` inside itself | **Timing:** plan 6.8 (`:283`) has HSV post availability callbacks to the consumer's strand. Then `close()` runs after the push returns, and the immediate checks race on a correct fix. **Doc:** the callback breaks the `SseStreamSource` rule "possibly under an internal lock: it must only post/notify" (`sse_stream_source.hpp:35-37`; `live` is declared as `SseStreamSource` in `sse_stream_response.hpp:24`). The plan does not lift that rule, and the real consumer posts (`http_server_runtime.cpp:388-395`). A callback that obeys the doc would not deadlock today, so this part of G-26 only applies to callbacks that break the doc. | Wait with a bound for `streamCount()==0` and the closed report. Either have HSV relax `sse_stream_source.hpp:35-37`, or drop the case. |
| GAP-P-313 | T | `gap_http_server_test.cpp:902` | `stop()` of an idle runtime takes under 500 ms in each of 5 cycles | The failing check is a 500 ms bound on a `stop()` that does return (about 2.0 s today, row G-74). With default workers (hardware concurrency, capped at 256) on a loaded or sanitizer runner, a correct stop can take over 500 ms. No contract sets 500 ms; plan 6.5 (`:233`) only says the wait is bounded. | Bound it just below the 2 s internal wait (for example 1.5 s), or detect the lost `cancelAll` post directly. |
| GAP-P-314 | T | `gap_http_server_test.cpp:920` | Same, after one finished request | Same as P-313 | Same as P-313 |
| GAP-P-315 | T (active case, gates CI) | `gap_http_server_test.cpp:943` | Same, with an idle open connection | This case is active, so the same 500 ms bound gates CI on every lane, including ASan and TSan, and can flake on slow runners | Same bound change |

## Prefix scenarios not flagged

**HTTP server**
- GAP-P-301: doc `oauth_server_authorization_options.hpp:32-36` (a dropped task refuses the token; `handleRequest()` waits on the calling thread), plus no-hang
- GAP-P-302: safety (lane L6, ASan) plus doc `oauth_server_authorization_options.hpp:31-34` (`verifyToken()` runs on the executor for every request; each task holds the verifier); the deferrable path does the same at `streamable_http_server_authorization.cpp:527-551`
- GAP-N-301: plan 6.8 (`:281`, `handleRequest` "blocks its caller only, never under a lock"), plus no-hang
- GAP-P-303: inv 2 / M4, plus no-hang
- GAP-P-304: inv 2 and plan 6.2 (`:190`, a synchronous verifier runs on the blocking executor), plus no-hang
- GAP-P-305: inv 2 and G-26, plus no-hang; `streamable_http_server.hpp:30-34` ("MUST NOT re-enter") has to be rewritten in HSV
- GAP-P-308: doc `streamable_http_server.hpp:42-44` (a stream that could not be opened is reported so whoever tracks the id can release it)
- GAP-N-302: doc `streamable_http_server.hpp:119-122` (records are open streams; a refused stream is not open). Weak, see section 4.
- GAP-P-309: plan 6.5 (`:234`) / inv 5 / CM-07, plus no-hang
- GAP-P-310: safety (the moved-from destructor dereferences a null `impl_`)
- GAP-P-311: safety (the defaulted move-assignment destroys an `Impl` with joinable threads, which calls `std::terminate`), plus plan 6.5 (`:235`, a destructor is `stop()`)
- GAP-P-316: plan 6.8 (`:281`, the synchronous `setRequestHandler` runs on the handler executor) and 6.2; this replaces `http_server_runtime.hpp:29-30`

**HTTP runner**
- GAP-P-501: plan 6.5 (stop step 2 makes every outbound future ready before the join) / inv 4, plus no-hang
- GAP-P-502: CM-12 and plan 6.8 (`:277`); replaces the options doc `:20` ("each accepted request resets the idle timer")
- GAP-P-503: plan 6.8 (`:277`, only entries with no request in flight are evicted); replaces the options doc `:25` (LRU eviction)
- GAP-P-506: spec `transports.md:213-214` (a terminated session gets 404); runner stop stops the servers per `docs/api_overview.md:102`
- GAP-N-502: plan 6.8 (`:274` the session entry owns the transport stream state; `:282` stop cancels every session)
- GAP-P-507: safety (segfault, G-14)
- GAP-P-508: safety
- GAP-P-509: inv 6 / M4 (no SDK lock held across the user's factory) and plan 6.8 `:280`, plus no-hang
- GAP-P-510: inv 6 / M4 and plan 6.8 `:280`, plus no-hang
- GAP-P-511: inv 6 / M4 and plan 6.8 `:280`, plus no-hang, plus spec `transports.md:213-214`
- GAP-N-503: plan 6.8 (`:279`, senders capture the entry, not the id string); the stateless and single servers are separate instances (`docs/api_overview.md:65`, `:83-88`)

**stdio**
- GAP-P-401: CM-10 / plan 6.4 (`:221`), plus no-hang
- GAP-P-402: CM-10, plan 6.8 (`:269`) and spec `tasks.md:443`, `:459`
- GAP-P-403: CM-10 and plan 6.8 (`:286`, the reader never runs a handler)
- GAP-P-411: CM-10 / M4
- GAP-P-404: plan 6.8 (`:288`) / inv 5, plus no-hang
- GAP-P-405: plan 6.8 (`:288`) / G-28 / inv 5, plus no-hang
- GAP-P-406: doc `inbound_loop.hpp:49`, `:67-68`, plus safety (assigning to a joinable thread calls `std::terminate`)
- GAP-P-407: safety (the destructor joins its own thread, which calls `std::terminate`) / CM-08
- GAP-P-408: plan 6.8 (`:270`) / inv 6, plus no-hang
- GAP-P-410: safety (`std::terminate`) and inv 4
- GAP-N-401: doc `inbound_loop.hpp:48` (`join()` is safe from any thread), plus safety (two concurrent joins race)
- GAP-N-402: doc `client.hpp:84-86`, CM-13 / plan 6.7 (`:249`), plus safety
- GAP-N-403: CM-13 plus safety (data race under TSan)

**Active cases checked for Class P (none pins a defect row)**
- GAP-P-317: no row pinned.
- GAP-N-303: doc `streamable_http_server.hpp:93` ("runs continuations only while it is running"); row G-34 was refuted.
- GAP-N-304: neutral on G-79 now that the verifier checks are gone.
- GAP-P-504: CM-12 and the spec's 404 rule.
- GAP-N-501: CM-12. `lateNotificationCalled` needs a send to a deleted session to return without throwing; no row calls that a defect.
- GAP-P-505: CM-12 / plan 6.8 `:278`.

## What I could not judge
- **GAP-P-302:** the doc (`:31-34`) and the deferrable path both support the late task still calling the verifier. If HSV fixes G-79 generically ("no user callback once the request is answered"), `verifier->calls() == 1U` at `:522` becomes ungrounded.
- **GAP-P-305:** if HSV posts `streamOpenedHandler` to the handler executor (M4) instead of calling it on the caller's thread outside the lock, the immediate `result == "1"` check races. The plan does not say which.
- **GAP-N-302:** no doc says a refused stream record is freed when an exception escapes. The grounding rests on what `streamCount()` means.
- **GAP-N-503:** single-client mode documents "no isolation". Treating the stateless server's broadcast reaching the legacy GET as wrong rests only on plan 6.8 `:279`.
- **GAP-P-505 (active) and GAP-P-509..511:** they depend on the spare-server and lazy factory-call counts (`streamable_http_runner.hpp:28-33`). Those are documented, but HSV's registry redesign could break them without any defect being involved.
- **GAP-N-303:** `continuationAlive.expired()` assumes a stopped runtime drops the continuation synchronously. An asynchronous drop in HSV would turn this active case red without a defect.
- **T-risk for P-313/314/315:** I don't know whether CI lane L1 runs these under sanitizers or how many cores the runners have. Everything here comes from reading only; nothing was built or run.

---

## Report: SweepClientSubsStdio

**47 scenarios checked (44 prefix, 3 active), 8 flagged: all class U. No class P or T found.**

| id | class | file:line of the assertion | what it demands | why it is ungrounded / which row it pins / why timing could decide | suggested action |
|---|---|---|---|---|---|
| GAP-N-703 | U | tests/concurrency/gap_client_test.cpp:872 | `ClientSubscription::cancel()` does not return while a handler call runs on another thread | The header (client_subscription.hpp:41-49) only says cancel cancels and is thread-safe. The 6.5 promise "nothing running when it returns" covers `stop()` of Client, Server, Router, the runners and the HTTP runtimes. ClientSubscription is not on that list. In 6.3, cancellation is posted to a strand, not waited for. G-41 is kind P: protecting user captures is what the plan author wants, not a promise anyone made | Cite a contract: the owner adds a 6.7 rule plus header text (with an exemption for calls from inside the handler). Otherwise drop it, or reword to the grounded form: no subscription handler runs after `Client::stop()` returns |
| GAP-N-704 | U | gap_client_test.cpp:891 | `unregisterSubscriptionHandler` waits for a handler call that is running | This is a registration call. No header, doc or 6/7 rule says unregistering waits; neither the Router nor `registerNotificationHandler` waits. The demand is stronger than what 6.5 asks even of `stop()` | Drop, or cite a contract (owner decision plus header text) |
| GAP-P-706 | U | gap_client_test.cpp:929 | dropping the last ClientSubscription sends `notifications/cancelled` | The only basis is reading M5 + 6.5 ("a destructor is stop()") as covering ClientSubscription, which 6.5's handle list leaves out. The headers say the handle "exposes cancellation" (client.hpp:318-321, client_subscription.hpp:17-28) and say nothing about dropping it. `listen()` and `listenTasks()` are not `[[nodiscard]]`, so discarding the handle and keeping the handler is valid use today. Appendix C's table of contract changes does not list this one | Owner decision: add ClientSubscription to the 6.5 handle list, to Appendix C's contract changes and to the header. Otherwise drop |
| GAP-N-706 | U | gap_client_test.cpp:944 | after the drop, nothing on the stream reaches the handler | Same as P-706 | Same as P-706 |
| GAP-N-708 | U | gap_client_test.cpp:1089, :1091 | `RequestOptions::timeout` limits the whole MRTR round, including the user input fetcher's time, and no retry is sent once it has passed | `timeout` is undocumented (request_options.hpp:17). The spec (lifecycle.md:249-264) asks for a timeout per sent request. 6.7 only says rounds become completion chains. D8 waits for user callbacks without limit. The round already has a bound: at most 5 attempts, each with its timeout, plus fetcher time. Ending a round by `stop()` is covered by the active P-708 | Drop, or cite a contract (owner decision: a documented round-deadline option, listed in Appendix C) |
| GAP-P-710 | U | gap_client_test.cpp:1154 | the parked `ping` ends with an error | The fixture answers `ping`: matrix_stdio_server.cpp:104-128 hands over to `StdioServerRunner`, and session.cpp:886-889 allows ping before initialize. Under 6.4/M4/D4/CM-10, which arrive with CLI (the package that closes G-60), the handler runs off the reader, so the pong is read and the handler gets a success, before `stop()` or racing it. The error outcome exists only while G-04 (handler on the reader thread) is still there, so the case can pass only after a narrow fix the plan rejects | Reword: keep "`stop()` returns" and "handler finished" (both from 6.5) and drop or relax `endedWithError`. Or make the fixture swallow that ping, so the error follows from 6.5 step 2 |
| GAP-P-010 | U (weak) | gap_stdio_transport_test.cpp:1074 | resident memory grows by less than 8 MiB while the child writes 16 MiB to stderr | The growth is real and unbounded (G-68, "not a concurrency defect"), but none of the allowed groundings applies. No header or doc promises a bound: `StdioClientOptions` has no stderr setting and `RuntimeLimits` does not cover stderr. The spec (transports.md:35-36) lets a client capture stderr. No 6/7 rule, no UB, no hang. The STD scope in 8.11 names no stderr policy | Cite a contract: one line in the STD scope or the `StdioClientOptions` doc choosing discard, forward or a bounded buffer. The case is then grounded as written |
| GAP-P-011 | U (weak) | gap_stdio_transport_test.cpp:1123 | `start()` stops HTTP again when the stdio half throws (strong exception guarantee) | api_overview.md:238 ties stopping HTTP to stdio EOF and to `stop()` only; nothing documents a rollback on throw. Today's weaker guarantee holds: `stop()` and `~CombinedServerRunner` stop HTTP. The STD acceptance only says `stop()` stops both transports | Cite a contract (document what a failing `start()` leaves running), or drop |

**Grounding of the non-flagged prefix scenarios**
- GAP-P-701: doc client_subscription.hpp:41-46 (cancel sends `notifications/cancelled`, no ownership caveat); docs/extensions.md:76 (cancel frees the cap slot); M5
- GAP-N-701: doc client.hpp:318-327 (listen throws, so the caller never gets a handle) plus docs/extensions.md:76; the shared-owner path already cleans up the same way (active N-705)
- GAP-P-702: doc client.hpp:310-313 ("Either way the future … resolves"); inv 4 (send-failure path)
- GAP-N-702: inv 4 (timeout and send-failure paths); M6
- GAP-N-707: doc correction: client.hpp:313-315 contradicts `finishSubscription`, which removes the handler; G-44 (S)
- GAP-N-711: plan 6.7 (requests during the probe are queued) and 8.7 acceptance ("sent after it, once"); no-hang
- GAP-P-712: inv 4 (stop path); plan 6.5 step 2 and its guarantee (see section 4)
- GAP-P-713: inv 4 (send-failure path); doc client.hpp:149-156 (the 403 is an exception; the callback is the only channel)
- GAP-N-712: inv 4; plan 6.6 and 8.6 negative acceptance (a request after stop is refused with the stop error); 6.3 Completion "dropped"
- GAP-P-801: spec cancellation.md:41-44 (the receiver stops processing, which needs the router's inbound cancel mark); doc server.hpp:82 (no reserved notification methods, unlike `registerRequestHandler`)
- GAP-P-802: no-hang (the outbound future never completes while the sink gate is held); plan 6.5 (cancel before wait)
- GAP-N-801: inv 5; plan 6.5 step 1
- GAP-N-802: inv 5; doc subscription_registry.hpp:76 (completion exactly once)
- GAP-P-803: inv 4 (destruction path); doc subscription_registry.hpp:76
- GAP-N-803: spec transports.md:124-129 (request-related messages come before the response, the stream ends after it); doc subscription_registry.hpp:46-49
- GAP-N-804: doc server.hpp:174-175 and subscription_registry.hpp:74 (the ack must come before any notification; close writes `notifications/cancelled` first)
- GAP-P-804: no-hang (a sink that hands its write to a thread calling `close` deadlocks if the wait is unbounded; here it is cut at 2 s); M4, inv 6; the message order comes from doc subscription_registry.hpp:46-49
- GAP-P-805: no-hang (same pattern with `activate`); M4, inv 6
- GAP-N-805: doc repair of the sentence fragment at subscription_registry.hpp:42-44; G-44 (S)
- GAP-P-806: safety (validation against a destroyed function-local static); plan 8.11 AUX ("the cache outlives every thread")
- GAP-P-001: no-hang; inv 5
- GAP-P-002: no-hang (pipe cycle across the two processes); plan 6.8 STD (the reader never runs a handler)
- GAP-P-003: spec lifecycle.md:236 (closing the child's input stream is the stdio shutdown signal)
- GAP-P-004: no-hang (`waitForExit` must keep its own 1 s timeout)
- GAP-P-005: no-hang; inv 5
- GAP-P-006: safety (SIGPIPE ends the host process); doc stdio_subprocess.hpp:33 (`writeLine` throws on a broken pipe)
- GAP-P-007: safety (`std::terminate`); `~StdioSubprocess` shuts the child down (stdio.cpp:513-518), so replacing it by move-assignment must too
- GAP-N-001: safety (`std::terminate` on restart)
- GAP-N-002: spec transports.md:32, 37-39 (only whole newline-delimited messages); plan 6.8 ("output is serialised by the strand")
- GAP-N-003: safety (after `attach()` returns, the router keeps a sender bound to the caller's stream, stdio.cpp:767-775)
- GAP-P-009: no-hang (the request has no timeout); inv 4
- GAP-N-004: doc correction: the claim at stdio_subprocess.hpp:24 is false today (`isRunning` writes `exitCode` unlocked and joins the stderr thread); G-67 (S)
- GAP-N-005: doc correction: the claim at stdio_transport.hpp:29-33 is false today (G-63, G-64); G-67 (S); see section 4
- GAP-P-012: safety (the stdio loop uses the destroyed runner); plan 6.5 (runners are handles, the destructor is `stop()`); STD acceptance in 8.11
- GAP-P-013: doc simple_server.hpp:30-31 ("safe for dual-transport runners"); safety (data race, lane L6)
- GAP-P-014: inv 4; spec basic/index.md:73, 93 (a response carries the request's id)

Class P check on the three active cases (GAP-N-705, GAP-P-708, GAP-P-008): none asserts behaviour that another Appendix A row records as a defect.

**What I could not judge**
1. **N-005, and more weakly N-004.** Once STD fixes G-63 and G-64 (or adds locking to `StdioSubprocess`), the "thread-safe" statements may become true. The fixed-string removal would then demand deleting a true sentence. N-005's behaviour check (a notification is written while `attach()` waits) stays true after the fix and proves nothing about thread safety. G-67 says the docs are stale but not whether the code or the doc should change.
2. **P-712 and N-712.** Plan 6.5 step 1 ("no new … callback starts") and inv 4 (completion on the stop path) disagree for `sendRequestAsync` callbacks. Both cases follow inv 4; N-712 also accepts a throw, which agrees with both. The plan does not say which rule wins.
3. **P-006.** The case requires `Client::sendNotification` to keep throwing synchronously on a stdio write failure once 6.7's `asyncSend` exists. No doc promises a synchronous throw on an I/O failure.
4. **P-805.** The header does not define what the delegate thread's `activate()` returns while the drain is still running; the case requires `true`.
5. **N-708.** The 2026-07-28 MRTR text is not vendored. If it defines a deadline for the whole round, N-708 is grounded.
6. **Proving "fails before the fix".** GAP-P-806 passes on Linux/glibc (Appendix D.3). For N-002, a slow machine can make the prefix case pass by mistake: the unsynchronised sender misses the 1 s overlap window. That is the opposite of class T.
7. **Windows.** The subprocess cases skip there, so I did not judge them on Windows. Everything above comes from reading the code; I built and ran nothing.

---

## Report: SweepAuthAndMatrix

**Registry scenarios checked: 23** (13 in `gap_auth_jwks.json`, 10 in `gap_auth_flow.json`, all prefix). **Flagged: 8.** For the matrix I checked the 102 `pass` cells, the three effects as implemented in `matrix.hpp` and the three object files, and the `reason`/`observed` pairs of 90 prefix cells. Matrix findings: 2 flagged items covering 52 cells, plus 4 cells whose reason does not explain what was observed.

## 2. Flagged

### Registry scenarios

| id | class | assertion | what it demands | why it is not grounded | suggested action |
|---|---|---|---|---|---|
| GAP-N-902 | U | `gap_auth_jwks_test.cpp:1109` (and the behaviour check at `:1105`) | The sentence "with an HTTP server this is the token verification executor when one is configured" must be gone from `jwks_cache.hpp:21-23`. | The sentence is true. Plan D.4 itself calls it "incomplete rather than false". A correct fix that completes the sentence keeps this case red. The check at `:1105` also requires today's behaviour (the retrieval runs on the thread that calls `handleRequest`), which section 8.11 ("retrievals run on the runtime") would change. | Drop the source-text check, or require the missing clause instead. Keep the behaviour half as a characterisation. |
| GAP-N-903 | U | `gap_auth_jwks_test.cpp:1140-1141`; the checks at `:1133-1134` pin the defect | The headers `access_token_verifier.hpp:33-35` and `oauth_server_authorization_options.hpp:20-24` must stop promising that a request needing a key retrieval holds no I/O worker. | Plan 6.8 (`:281`) and invariant 1 make that promise the target, and P-904's fix would make it true. Meanwhile `:1133-1134` require the second pass to fetch on the I/O worker. So the case can only pass if the defect stays and the doc is weakened. Once active it would gate against the G-47 fix. | Rewrite as "the header promise holds, or the header no longer makes it", or drop it in favour of P-904. |
| GAP-P-907 | U | `gap_auth_jwks_test.cpp:900-901` | While the stalled fetcher call is still running, a second retrieval starts and the lookup gets `kFound`. | This contradicts `jwks_cache.hpp:24` ("Only one retrieval is in flight at a time") and `:32-35` (a retrieval still running after `fetchTimeout` keeps the cached set; unknown keys are refused). Today's answer (`kUnavailable` within `fetchTimeout`) is exactly what the docs say. Section 8.11's "a retrieval gets its own deadline" can be met with single-flight kept, which P-905 and P-906 would accept and this case would reject. | Cite a contract change (owner decision in AUX or Appendix C), or reword to a bounded refusal. |
| GAP-P-909 | U | `gap_auth_jwks_test.cpp:1062` | With one single-thread executor serving both the token-verification and refresh roles, the request is admitted (200). | Today the request is refused after `fetchTimeout` (1 s). That is the documented result: `jwks_cache_options.hpp:51-56` (the lookup waits at most `fetchTimeout`) and `access_token_verifier.hpp:33-34` (`verifyToken` waits on the calling thread). Nothing hangs. No doc says the two executors may share a thread, and no rule in section 6 or 7 requires it. | Cite a contract (document whether the executors may share a thread), or drop the case and keep P-910's no-hang check. |
| GAP-P-954 | U | `gap_auth_flow_test.cpp:828` | The whole `transport->stop()` returns within 4 s while the same transport's `send()` is still inside the user's `acquireToken` (held for 30 s). | Plan 6.5 (`:233`): "A user callback that is running is waited for." The stop guarantee also allows no running callback outside `stop()`. The 6.8 bound covers the session DELETE, not a hook running on another thread of the same transport. | Run the leading acquisition outside this transport (a second transport sharing the provider, or a direct `accessToken()` call) so that only the DELETE waits. The 6.8 bound then grounds it. |
| GAP-P-955 | U | `gap_auth_flow_test.cpp:869` | The same as P-954, with the user's custom `discoveryHttpFetcher` running on the sender's thread. | Same reason: plan 6.5 `:233`. | Same as P-954. |
| GAP-P-957 | U | `gap_auth_flow_test.cpp:985` | `fetchDiscoveryResource` returns at `requestTimeout` while the caller's own resolver hook is still running on the calling thread. | `discovery_security_policy.hpp:24-27` defines the deadline "from the first connection to the last body byte", and the DNS preflight comes before the first connection. Returning early means abandoning running user code, against the pattern of 6.5 `:233`. The parts the doc does ground (kNetworkFailure, no request sent after the deadline) already pass today. Only the section 8.11 proposal asks for this. A fix that bounds only system DNS, which is G-54's actual text, would still fail the case. | Reword to the doc-grounded effect, or cite a contract change: the deadline covers DNS, and the resolver may outlive the call so it must own its state. |
| GAP-N-953 | U | `gap_auth_flow_test.cpp:1097-1098` | Two concurrent `resolveClientRegistration` calls for one issuer send exactly one registration request. | No doc, spec text, safety or no-hang rule requires single-flight; both calls return today. Only section 8.11 `:482` (an implementer's proposal, approved when AUX starts) asks for it. Other valid fixes, such as reloading from the store after saving or compare-and-set, would fail `calls == 1`. | Reword to the visible effect (both callers use the client the store holds), or cite a contract. |

### Teardown matrix

| id | class | where | what it demands | why | suggested action |
|---|---|---|---|---|---|
| 50 cells `client-http-{stateless,legacy}/{request-in-flight, request-in-flight-with-timeout, live-sse-open}/{request-handler, notification-handler, response-callback, subscription-callback or task-work-function, two-origins-at-once}/{stop,drop}` (for example `cells_client.json:222`) | U | `matrix_client.cpp:16-17`, `:1696-1703` (`connectHttp` with a user `RequestExecutor`, `serializeExecutorCalls` left at true) | The origin's exchange reaches the peer while the state's exchange is held in the user executor. | The plan keeps serialisation exactly for this setup: 6.8 `:261`, decision D9 ("Applies to a user `RequestExecutor` only"), and HCL negative acceptance `:449` ("calls do not overlap"). These cells stay red after HCL. The reason "G-03" names a defect the plan removes only on the built-in HTTP path. | Set `serializeExecutorCalls = false` for the matrix's HTTP clients, or drive them through `HttpClientRuntime` against a socket peer. Then re-run and reclassify. Also fix the comment "as a real silent server does". |
| `server-stdio/legacy-handler-future-pending/external-thread/stop`, `…/task-work-function/stop` (`cells_server.json:184`, `:198`) | P (masked) | `matrix_server.cpp:1220-1228`; `src/server/stdio_runner.cpp:300`, `:371` | All three effects pass. | They pass only because the read loop is parked in `.get()` at `stdio_runner.cpp:371` (C1, G-04), so it checks `stopRequested` before its next `getline` and never reads the late `cm/late`. All 12 sibling external-thread and task-work-function stop cells, where the loop sits in `getline`, fail (c) under G-28 (for example `cells_server.json:4`). If the park is removed before `stop()` can interrupt the read, these gating cells turn red. | Demote to prefix with the reason "masked by G-04; exposed to G-28", or record that STD lands the read interruption no later than the `:371` change. |

**Reason does not explain the observed failure** (not U, P or T; checked as asked). These cells give reason G-82 (a heap-use-after-free) but have no `sanitizer` marker. What the plain build observes is the CM-08 deferred-drop signature: (a) not ready at the drop, or late `peer executor DELETE` and error reports. That is the same failure `client-http-legacy/idle/response-callback/drop` (`:409`) attributes to CM-08.
- `client-http-stateless/legacy-handler-future-pending/subscription-callback/drop` (`cells_client.json:393`)
- `client-http-legacy/legacy-handler-future-pending/request-handler/drop` (`:583`)
- `client-http-legacy/legacy-handler-future-pending/notification-handler/drop` (`:585`)
- `client-http-legacy/legacy-handler-future-pending/task-work-function/drop` (`:595`)

Fix: give the reason as CM-08 (with G-82 as the exposure), or add `"sanitizer": "address"` with an ASan observation.

**Matrix, other results**
- **Pass cells (102):** no other pass cell asserts behaviour that a gap row or a prefix reason records as a defect.
- **Effect (a):** `wait_for(0)` when the stop returns, and the peer's exchange as "answered or dropped". Matches plan 9.2 and 6.5 step 2.
- **Effect (b):** the 2 s bound for every stop, a throwing `stop()` counted as a failure (CM-07). Matches.
- **Effect (c):** the counted callbacks include error reporters, the peer's `RequestExecutor` and the token verification executor; "after release" is included; G-78/G-81 justify judging each return separately. Matches 6.2/6.5.
- The only effect-side ungrounded demand is the configuration issue above.
- **Sampled cells** (reason checked against observed; all match except the 4 above):
  - **router:** all 11 prefix cells.
  - **server-stdio:**
    - `idle/external-thread/stop`
    - `idle/two-origins-at-once/drop`
    - `request-in-flight/task-work-function/drop`
    - `request-in-flight-with-timeout/progress-callback/drop`
    - `subscription-open/request-handler/drop`
    - `task-running/external-thread/drop`
    - `task-awaiting-input/external-thread/stop`
    - `task-awaiting-input/two-origins-at-once/drop`
    - `legacy-handler-future-pending/progress-callback/drop`
    - the 12 external-thread and task-work-function stop cells
  - **runner-stateful:**
    - `idle/request-handler/drop`
    - `idle/task-work-function/stop`
    - `request-in-flight/{request-handler/drop, task-work-function/stop}`
    - `request-in-flight-with-timeout/task-work-function/stop`
    - `deferred-token-verification-pending/{request-handler/drop, task-work-function/stop}`
    - `task-running/{request-handler/drop, task-work-function/stop}`
    - `task-awaiting-input/task-work-function/stop`
    - `legacy-handler-future-pending/task-work-function/stop`
  - **runner-stateless:**
    - `idle/request-handler/drop`
    - `idle/two-origins-at-once/stop`
    - `subscription-open/token-provider-or-verifier/drop`
    - `deferred-token-verification-pending/{notification-handler/stop, two-origins-at-once/drop}`
    - `task-running/token-provider-or-verifier/stop`
    - `task-awaiting-input/external-thread/drop`
    - `legacy-handler-future-pending/two-origins-at-once/stop`
  - **client-stdio:**
    - `idle/request-handler/drop`
    - `request-in-flight/notification-handler/drop`
    - `request-in-flight-with-timeout/two-origins-at-once/drop`
    - `subscription-open/two-origins-at-once/drop`
    - `task-running/notification-handler/drop`
    - `legacy-handler-future-pending/{request-handler/drop, external-thread/stop, external-thread/drop}`
    - `discover-probe-pending/{external-thread, notification-handler}/drop`
  - **client-http-stateless:**
    - `idle/token-provider-or-verifier/drop`
    - `idle/notification-handler/drop`
    - `request-in-flight/subscription-callback/drop`
    - `request-in-flight-with-timeout/notification-handler/drop`
    - `{request-in-flight, request-in-flight-with-timeout}/external-thread/drop`
    - `subscription-open/{request-handler/stop, two-origins-at-once/stop}`
    - `discover-probe-pending/{external-thread, notification-handler}/drop`
    - all 7 `legacy-handler-future-pending` cells
  - **client-http-legacy:**
    - `idle/response-callback/drop`
    - `request-in-flight/{request-handler/drop, two-origins-at-once/stop}`
    - `{request-in-flight, request-in-flight-with-timeout}/external-thread/drop`
    - `request-in-flight-with-timeout/token-provider-or-verifier/stop`
    - `live-sse-open/notification-handler/drop`
    - `get-listen-backoff/{request-handler/stop, two-origins-at-once/stop}`
    - `task-running/task-work-function/stop`
    - all 8 `legacy-handler-future-pending` cells

## 3. Grounding of the prefix scenarios not flagged

- **GAP-P-901:** plan 6.8 (`:281`, the synchronous `handleRequest` never runs under a lock), invariant 6; no-hang while the fetch gate is held.
- **GAP-P-902:** plan 6.8 `:281`, invariant 6; `fetchCount == 1` per `jwks_cache.hpp:24`.
- **GAP-P-903:** invariant 2 (the verifier and fetcher run under the transport lock), plan 6.8 `:281`.
- **GAP-P-904:** invariant 1, plan 6.8; doc `oauth_server_authorization_options.hpp:20-24`.
- **GAP-P-905:** doc `jwks_cache_options.hpp:44-48`, `jwks_cache.hpp:24-25` (contradicted by `:74-75`; see section 4).
- **GAP-P-906:** doc `jwks_cache_options.hpp:51-56`, `jwks_cache.hpp:24-25`.
- **GAP-P-908:** safety (mutual join: `std::terminate` or deadlock) and no-hang; no doc forbids a completion from owning the verifier.
- **GAP-P-910:** no-hang (permanent self-wait). The `kFound` check at `:1091` over-specifies: a fix that refuses at once also ends the hang.
- **GAP-N-901:** safety (a pool destroyed on its own worker joins itself; the SDK's task does the last release).
- **GAP-N-951:** safety (ThreadSanitizer race or use-after-free on destruction); plan 6.5 (a destructor is `stop()`).
- **GAP-P-951:** plan 6.1 M6 / 6.5 step 2.
- **GAP-P-952:** safety (use-after-free on restart, per D.4) and M6.
- **GAP-N-952:** safety (no `std::future_error`, no crash). One code for one waiter follows from spec `authorization.md:48` (the MCP client is an OAuth 2.1 client, and an authorization code is used once).
- **GAP-P-953:** no-hang (permanent self-wait; no contract forbids re-entry).
- **GAP-P-956:** plan 6.5 `:233` (SDK operations are cancellable) and 6.8 (session DELETE bounded by `sessionTerminationTimeout`); the stuck part is the built-in token executor, which is SDK I/O.

## 4. What I could not judge

- **P-905:** `jwks_cache.hpp` contradicts itself. `:24-25` and `jwks_cache_options.hpp:44-48` say a lookup waits at most `fetchTimeout`; `:74-75` says a custom fetcher must enforce the timeout itself. I counted P-905 as grounded on the first; an owner reading of the second would make it Class U.
- **P-954 and P-955:** they turn on whether the provider's user code, running on another thread of the same transport, counts as a running callback of that transport under 6.5 `:233`. If the owner treats the provider as a separate object, 6.8 grounds them.
- **P-904 (`:794`) and N-903:** both require that the second pass verifies again and fetches. A fix that removes the second verification turns them red without the defect.
- **Router G-33 cells:** they can only pass once `stopRouter` calls RTR's `Router::stop()`. The `stopOutboundRequests()` they call today is documented as outbound-only (`router.hpp:147-150`).
- **G-74 cells:** effect (b) compares whole milliseconds against a 2000 ms bound that equals G-74's internal 2 s wait. Whether the defect is caught therefore depends on sub-millisecond overhead. The cells are marked intermittent, so this is under-detection, not U, P or T.
- **A tension inside the plan:** invariant 4 (exactly one completion) against effect (c), for a stop called from a callback on the callback strand while another callback-style request is pending. No current cell exercises this.
- **Limits of this review:** I ran nothing, so cells marked as sanitizer-only or intermittent were judged from their recorded text. Windows was not considered.
