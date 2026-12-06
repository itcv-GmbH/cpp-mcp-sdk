# Gate M0: clause-coverage sweep of the confirmed rows (2026-12-06)

Two read-only reviewer reports, unedited. They were commissioned after round 2 of the spot-check (`m0-spot-check-round2.md`) found a row called "confirmed" although one clause of its text was refuted by the row's own active scenarios. Each reviewer split the Appendix A text of every "confirmed" row into its claims and compared each claim with the bound tests: R = an active scenario shows the clause is false today, N = no scenario exercises it, W = a scenario asserts something weaker or different. They read commit `748933e`; nothing was built or run. What was done about the findings is in the plan, Appendix D.11.

---

## Report: ClauseSweepA

**34 rows checked, 9 overstated by D.4** (G-03, G-05, G-11, G-15, G-25, G-27, G-30, G-37, G-38). I read the registry entries, the test sources and the `evidence-ed1d518` records. Nothing was built or run.

### Rows where D.4 overstates

| Row | Clause | R/N/W | Evidence | Suggested D.4 result and note |
|---|---|---|---|---|
| G-03 | "a GET poll and a reply POST wait behind a long POST" | W | P-204 (`gap_http_client_test.cpp:769-796`, `:981-984`): the second POST is a new `prompts/list` request (`:696`). No scenario has the server send a request to the client during a call. So neither the GET poll that would fetch that request nor the POST carrying the client's reply is exercised. This is interleaving (b) of the audit, `http-client-transport.md:246-248`. | **confirmed in part.** Note: "The held exchange holds back three things, each confirmed: the timeout's cancel (P-202, control P-203 (a)), an unrelated second request (P-204, control P-207 (a)), and a POST behind a held GET (P-205, control P-208 (a)). Not exercised: a GET poll or a reply POST behind a long POST, i.e. the deadlock cycle with a server-to-client request. P-201 does not fail because of the mutex. The stop DELETE: refuted (P-206, P-211)." |
| G-03 | D.4 note: "a held exchange keeps a timed-out future … waiting: confirmed" | W | P-201 (`:948-969`) is the only G-03 prefix case with no `serializeExecutorCalls`-off control. `Client::sendRequest` → `Router::sendRequest` sends the POST on the caller's thread and only then returns the future (`router.cpp:991-996`; `client_dispatch.cpp:557`, `:997`). The test itself says so (`:607`: "today it blocks its caller for the whole exchange"). So P-201 fails because the send is synchronous, not because of `requestExecutorMutex` [INFERENCE, from reading] | (same row) |
| G-05 | "an async modern request holds two" | N | P-101 and P-102 (`gap_router_test.cpp:327-389`) send legacy requests to bare Routers. The second worker, taken by `Server::decorateModernHandlerResponse` (`server.cpp:542-590`), is never reached. | **confirmed in part.** Note: "Shown with eight pending legacy handler futures, twice the four workers: on one Router (P-101) and across two Routers sharing one injected four-worker pool (P-102). The runner's fixed count of four comes from P-601 (G-31). Not exercised: an async modern request holding two workers." |
| G-05 | "four pending handler futures stall every request" | W | Both cases park eight futures (`kPendingHandlers = 2 × kCompletionWorkers`, `gap_router_test.cpp:56-58`). That four are enough is never shown. | (same row) |
| G-11 | "`InboundLoop::start()` is check-then-act": two concurrent `start()` calls both pass the check (audit `router-session-server-tasks.md:272`) | W | P-406 (`gap_server_stdio_test.cpp:1143-1157`) calls `start()` a second time, sequentially, after the body returned and before any join. That shows the check reads `running_` while `thread_` is still joinable (`inbound_loop.cpp:26-33`). It is not the concurrent race. Also, on Linux with GCC 14, N-401 times out after 90 s instead of throwing. | **confirmed in part.** Note: "Three ways to `std::terminate` or a failed second join: a second `start()` after the body ended and before a join (P-406); a body that destroys its own loop (P-407); two concurrent joins (N-401, which hangs on Linux/glibc). Not exercised: two concurrent `start()` calls." |
| G-15 | "Session accessors return a `string_view` … into guarded state" (readers include `server.cpp:473`) | N | N-402 reads through `Client::negotiatedParameters()` (`client_protocol_mode.cpp:736-738` → `session.cpp:648`). N-403 reads through `applyExtensionContext` (`server.cpp:650`, `:771`). Both use the accessor that returns a reference. `negotiatedProtocolVersion()` (`session.cpp:633-641`) and its reader at `server.cpp:473` are never reached. It checks the state and forms the view under the lock, so it may not race during initialize at all [INFERENCE]. | **confirmed in part (ThreadSanitizer).** Note: "Shown for the reference accessor `negotiatedParameters()` (N-402, N-403, under TSan only). The `string_view` accessor `negotiatedProtocolVersion()` and `server.cpp:473` are not exercised." |
| G-25 | "Messages of … single servers go to a queue keyed `""`" | N | N-503 (`gap_http_runner_test.cpp:890-907`) sends from the stateless server, via a modern `tools/call` broadcast. The single server's sender, `enqueueServerMessage(message, std::nullopt)` at `streamable_http_runner.cpp:982`, is not exercised. | **confirmed in part.** Note: "Shown for a message the stateless server sends outside any request (N-503). It rests on section 6.8 only, because single-client mode documents no isolation. The single server's messages are not exercised, and in single-client mode their delivery to a session-less GET is not shown to be a defect." |
| G-27 | "The 409 return … skip[s] the not-opened report" | N | No prefix scenario covers it. P-307 (a) (`gap_http_server_test.cpp:639-655`) only checks that the open stream holding the id stays usable. Nothing checks the report for the 409 branch (`streamable_http_server_post.cpp:597`). | **confirmed in part.** Note: "A throwing stream-opened handler skips the not-opened report (P-308) and leaves the transport's stream record behind (N-302). The 409 return is not exercised; P-307 (a) only guards the open stream. The leak of the runner's registry and pending-activation entries is inferred from the skipped report; no scenario runs the runner." Keep the existing design note. |
| G-27 | "registry and activation entries leak" | W | N-302 (`:676-693`) checks the transport's own stream record (`streamCount()` is 1 today). No scenario runs `StreamableHttpServerRunner`. The row's entries are the runner's `SubscriptionRegistry` entry (`streamable_http_runner.cpp:706`) and its `pendingActivations` entry (`:721`). | (same row) |
| G-30 | "Unbounded tables: … `seenOutboundRequestIds_`" | W | P-105 (`gap_router_test.cpp:556-580`) only shows that under the 2026-07-28 revision an answered outbound id is refused when reused ("Duplicate outbound request id within session."). It measures no growth. Under the legacy revisions the router keeps every id for the session on purpose, because those revisions forbid reusing an id (`router.cpp:609-613` for the inbound table, `:820-830` for the outbound one). | **confirmed in part.** Note: "Shown for the outbound set under 2026-07-28 only: an answered id is refused on reuse (P-105), although that revision forbids only ids still in flight. Under the legacy revisions, keeping every id for the session is what the specification requires. The growth of the other two sets cannot be observed through the public API." |
| G-37 | "every later cancel returns early" | N | P-702 (`gap_client_test.cpp:763-796`) cancels only once. The early return at `client_subscriptions.cpp:525` is never reached by a second cancel. | **confirmed in part.** Note: "A cancel whose send fails skips the router abort and the end report (P-702). The timeout path leaves the router entry behind (N-702). That every later cancel returns early is from reading only; no scenario cancels twice." |
| G-38 | "stalls the stop before tasks are cancelled" | N | P-802 (`gap_server_subscriptions_test.cpp:472-507`) has one pending outbound `ping` and no task. The task cancellation that follows `closeAll` (`server.cpp:374-388`) is not exercised. | **confirmed in part.** Note: "Shown for a pending outbound request (P-802). A task whose cancellation waits behind the blocked write is not exercised." |

### Rows that are fine
- G-01: fine (3 clauses)
- G-02: fine (2 clauses)
- G-04: fine (2 clauses)
- G-06: fine (4 clauses). The DELETE refutation is limited to the Streamable HTTP JSON path, as D.4 says. The SSE response path and the legacy path (row anchor `streamable_http_server_legacy.cpp:171-254`) are not exercised.
- G-08: fine (3 clauses). The "application error" is in the P-506 record: HTTP 200 with "Session not initialized".
- G-09: fine (2 clauses). The note understates: P-220 also fails in the Linux GCC 14 (libstdc++) lane, so "Other standard libraries were not run" is wrong.
- G-10: fine (5 clauses)
- G-12: fine (2 clauses). What remains of the listen-thread clause ("unbounded while user code runs on it") is decision D8 behaviour and has no test.
- G-13: fine (4 clauses)
- G-14: fine (3 clauses)
- G-16: fine (1 clause)
- G-17: fine (2 clauses). The N-102 record shows `sendRequest` threw (no future returned) and the leaked entry refused the next request.
- G-18: fine (3 clauses). D.3 records that N-103 passes on Linux and under TSan; the D.4 note could say so, as G-75's does.
- G-21: fine (1 clause)
- G-22: fine (3 clauses)
- G-24: fine (2 clauses). That the lock is also held across `Server::start()` is visible in the code (`streamable_http_runner.cpp:633`) and not tested separately; `start()` does no blocking work.
- G-26: fine (5 clauses)
- G-28: fine (2 clauses)
- G-29: fine (2 clauses)
- G-31: fine (5 clauses). D.4's "Five of the seven statements" counts two statements that are not in the row text: `Client::stop()` thread safety (N-606, N-607) and the handler-thread wording (N-608). Of the row's own five statements, three are stale and two are not.
- G-33: fine (3 clauses). "Only `~Router` does" is shown by the passing matrix cell `router/legacy-handler-future-pending/external-thread/drop`, which D.4 does not cite.
- G-35: fine (3 clauses)
- G-36: fine (4 clauses)
- G-39: fine (3 clauses)
- G-40: fine (2 clauses)

### What I could not judge
- **P-201:** its attribution to synchronous sending rather than the mutex comes from reading the code only. No run of P-201 with `serializeExecutorCalls` off exists.
- **G-15:** the TSan records keep only the last 20 lines, so the racing read and write stacks are missing. I took the reader paths from the code.
- **G-05:** nothing shows whether four pending futures alone stall a request; I did not run it.
- **Matrix cells:** for rows G-01 to G-40 I checked only the router drop cell, for G-33. I did not search the other matrix cells for coverage of the N clauses above.
- **G-30:** the judgement that legacy-revision retention is intended rests on the comment at `router.cpp:609-613` and the MCP rule that a request id must not be reused within a session. I did not reopen the specification text.

---

## Report: ClauseSweepB

**Rows checked: 33** (every row from G-42 to G-82 that D.4 calls "confirmed", "confirmed (…)" or "confirmed in part"; I counted the "in part" rows too). **Rows where D.4 overstates: 11** (G-44, G-46, G-48, G-52, G-53, G-56, G-64, G-67, G-69, G-77, G-82).

Codes: R = an active scenario shows the clause is false today; N = no scenario exercises the clause; W = a scenario exists but asserts something weaker or different.

| Row | Clause | R/N/W | Evidence | Suggested D.4 result and note |
|---|---|---|---|---|
| G-44 | "the SubscriptionRegistry class comment … ends in a fragment" | W | N-805 only checks that `. explicitly opted in to` is gone (`gap_server_subscriptions_test.cpp:769`). The fragment is in the middle of the comment (`include/mcp/server/subscription_registry.hpp:43`). Two complete paragraphs follow it (`:45-52`), as N-805's own failure output shows. | confirmed. Note: "The registry comment lost the start of a sentence in its middle (`subscription_registry.hpp:43`); it does not end in a fragment." |
| G-46 | "a callback in flight uses destroyed members" | W | N-951 (s) destroys the receiver only after the callback has answered: it waits for `answered`, then calls `reset()` (`gap_auth_flow_test.cpp:543-548`). It shows that nothing orders the destruction after the callback (TSan data race on the stored code strings). No case destroys the receiver while a callback is still running. The ASan lane did not run N-951. | confirmed (ThreadSanitizer). Note: "Data races between the destructor and a callback that has already answered; passes without a sanitizer. That a callback still in flight uses destroyed members follows from the same missing ordering but is not exercised." |
| G-48 | "A JWKS retrieval has no deadline of its own" | W | `fetchTimeout` is documented to bound one retrieval: the built-in fetcher enforces it and a custom fetcher receives it (`jwks_cache_options.hpp:44-47`). `jwks_cache.hpp:74-75` makes honouring `DiscoveryHttpRequest::timeout` the custom fetcher's duty. P-905 and P-907 overrun only because their test fetchers ignore that timeout (`tests/auth_oauth_client_jwt_test_support.hpp:502`; `FirstFetchStalls`, `gap_auth_jwks_test.cpp:394-397`). P-906 overruns with a refresh executor that keeps the task unrun (`:453-470`, `:843-870`). What holds: the cache never bounds a retrieval itself. | confirmed in part (P-906; P-905 only with a fetcher that breaks its documented duty). Note: "A lookup waits past `fetchTimeout` while the refresh executor keeps the retrieval unrun (P-906), against `jwks_cache_options.hpp:54-55`. With a custom fetcher that ignores `DiscoveryHttpRequest::timeout` (P-905) the wait is unbounded, but `jwks_cache.hpp:74-75` makes that timeout the fetcher's duty; the built-in fetcher enforces `fetchTimeout` on the GET. That waiters accumulate, cannot be cancelled and keep an HTTP completion alive is from reading only. P-907 open (Q10)." |
| G-48 | "waiters accumulate, cannot be cancelled" | N | Each case has a single waiter and none tries to cancel it. `resolveAsync` returns no handle, so "cannot be cancelled" is a fact from the code. | (in the note above) |
| G-48 | "keep their HTTP completions alive" | W | P-905 checks the release only after `answeredByDeadline`, which fails first (`gap_auth_jwks_test.cpp:833-838`). The released object is a test callback holding a `ReleaseSignal`, not an HTTP completion. | (in the note above) |
| G-52 | "waiters include … the router's cancel send" | N | The cases cover a nested `accessToken()` (P-953), the stop DELETE waiting on the token single flight (P-954) and the stop DELETE waiting on the discovery single flight (P-955). No case has a `notifications/cancelled` send waiting on the provider (`gap_auth_flow_test.cpp:697-878`). | confirmed. Add to the note: "That the router's cancel send also waits is from reading (`client.cpp:722-745`); no case exercises it." |
| G-53 | "the built-in … discovery fetcher use[s] a private HTTP client with no cancel hook, so a transport stop waits for it" | N | P-956 installs a custom `discoveryHttpFetcher` that answers at once (`gap_auth_flow_test.cpp:897`); only the built-in token executor hangs. P-955's held discovery is a user fetcher inside G-52's single flight. | confirmed. Note: "Shown for the built-in token executor (P-956); the built-in discovery fetcher is not exercised. The session DELETE is first sent without a token." |
| G-56 | "that no failure path leaves the cache waiting" (`jwt_jwks_cache.cpp:147-149`) | W | P-906 keeps the task without running or dropping it. The comment covers run, drop and refusal, and P-906's own `drop()` does end the retrieval and answer the lookup (`gap_auth_jwks_test.cpp:864-867`). So the case contradicts the "waits … at most `fetchTimeout`" sentences (`jwks_cache.hpp:24-25`, `jwks_cache_options.hpp:54-55`). The source comment is only incomplete, and it is not in a header. | confirmed. Note: "The sentence in `jwks_cache.hpp:20-23` is incomplete rather than false. The `jwt_jwks_cache.cpp:147-149` comment leaves out an executor that keeps the task; what P-906 contradicts is the 'at most `fetchTimeout`' promise of `jwks_cache.hpp:24-25` and `jwks_cache_options.hpp:54-55`." |
| G-64 | "stays installed … after `run()` … returned" | N | N-003 covers `attach()` only (`gap_stdio_transport_test.cpp:883-903`). `run()` installs a sender that writes to `std::cout`, not to a caller's stream (`src/transport/stdio.cpp:767`). | confirmed. Note: "The stale sender still writes (`attach()`). `run()` is not exercised; its sender writes to `std::cout`, so 'refers to the caller's stream' applies to `attach()` only. The case with a destroyed stream was not run." |
| G-67 | "`StdioSubprocess` query methods … documented as thread-safe" (stale) | W | N-004 only shows that `isRunning()` records the exit code that `exitCode()` returns (`gap_stdio_transport_test.cpp:988-1007`); there is no concurrent call. From the code: `isRunning()` writes `exitCode` and joins the stderr thread without a lock (`src/transport/stdio.cpp:666-686`, `:499-503`), and `exitCode()` reads without a lock (`:688-696`). `capturedStderr()` takes `stderrMutex` (`:698-707`) and `valid()` only tests the pointer, so those two are thread-safe as documented. | confirmed. Note: "Stale for `isRunning()`/`exitCode()` (unlocked write and join beside an unlocked read) and for `attach()` beside the router's sender (N-005, G-63). `capturedStderr()` and `valid()` are thread-safe. `routeIncomingLine()` and `spawnSubprocess()` were not examined. Add `simple_server.hpp:30-31` …" |
| G-67 | "`StdioTransport` static methods … documented as thread-safe" (stale) | W | N-005's behavioural part shows only `attach()` racing a router send on the attached stream (`:1010-1039`). `routeIncomingLine()` and `spawnSubprocess()` are not exercised, and N-005 does not check the `spawnSubprocess() - Thread-safe` line. | (in the note above) |
| G-69 | "drops its callback **silently** … when the response future holds an exception" | R | P-713's own failure output (L1 macOS): `reported errors: Client::sendRequestAsync::getResponse: forbidden`. The code reports the exception to the error reporter before dropping the callback (`src/client/client_dispatch.cpp:628`). | confirmed in part. Note: "The callback is lost when the response fails: confirmed, but not silently, because the failure goes to the session's error reporter (P-713 output). What happens to a pending callback on `stop()` is undecided (Q12); the task-cannot-be-posted clause was not reached." |
| G-77 | "a `run()` that is still reading **on another thread**" | W | 18 of the 38 cells drop the runner from request-handler, notification-handler or progress-callback, which run on the stdio read thread itself (`teardown_matrix/matrix_server.cpp:25-29`). There `~StdioServerRunner` runs inside `run()`, and the loop uses the destroyed runner after the callback returns. Only the 7 external-thread and 7 task-work-function cells fit the row's wording; the 6 two-origins-at-once cells fit only when the external release comes last. Every cell's reason repeats "another thread" and also says CM-08 ("a drop on one of the object's own threads"); CM-08 does not fit the 7 external-thread cells, yet D.3 counts all 38 under CM-08. | confirmed (matrix). Note: "38 cells: 14 drop the runner on another thread (external-thread, task-work-function), 6 two-origins-at-once, 18 drop it inside a callback on the read thread (a CM-08 drop on the object's own thread). 4 show it only under ASan." |
| G-82 | D.4 note: "21 cells failed, among them … cells that fail in every plain run" | W | In 13 of the 21 cells the recorded plain failure is a CM-08 or G-80 judgement (callback counter or listen future), e.g. `client-http-stateless/idle/request-handler/drop` and `…/legacy-handler-future-pending/token-provider-or-verifier/drop`. G-82 appears there only as a heap-use-after-free in extra runs named in the reason text (1 of 3 address-build runs in five cells). The cells whose own observed result is a G-82 use-after-free are the 7 address-build crash cells and `client-http-legacy/legacy-handler-future-pending/task-work-function/drop` (plain SIGSEGV). | confirmed (matrix). Note: "Use after free observed in 8 cells: 7 address-build crashes (the carrier thread released by `~Router` or by the reaper and then running in the freed client through the connectHttp lambda's `reportError`; or a thread still in `Client::start()`) and one plain SIGSEGV. 13 more cells fail on CM-08 or G-80 judgements and show G-82 only in some address-build runs. 16 never failed, two of them on stdio, outside the row's HTTP wording." |
| G-82 | "inside a blocking HTTP send … (the inbound lambda captures raw `this`)" | W | The two `client-stdio/discover-probe-pending` cells (never failed) involve no HTTP send. In `client-http-stateless/discover-probe-pending/external-thread/drop` the freed client is read by the thread's own `Client::start()` frame (`resolveProtocolModeBeforeSend`), not through the inbound lambda. | (in the note above) |

Not counted above, because these notes say too little rather than too much:
- **G-49:** the note says "elsewhere a deadlock is expected, not run". In fact the Linux GCC 14 L1 run did run P-908, which was abandoned after 3 s with "the retrieval thread joins the next one, which joins it", i.e. a deadlock.
- **G-75:** P-110 also crashes with SIGSEGV in the plain macOS L1 run, not only under ASan. The registry ASan lane ran only P-302, so "under ASan" comes from the 4 matrix cells.

Rows with no overstatement:
- G-42: fine (3 clauses)
- G-47: fine (4 clauses)
- G-49: fine (2 clauses)
- G-50: fine (2 clauses)
- G-51: fine (3 clauses)
- G-55: fine (3 clauses)
- G-58: fine (3 clauses)
- G-59: fine (3 clauses)
- G-60: fine (2 clauses)
- G-61: fine (1 clause)
- G-62: fine (2 clauses)
- G-63: fine (1 clause)
- G-65: fine (2 clauses)
- G-70: fine (2 clauses)
- G-71: fine (1 clause)
- G-72: fine (3 clauses)
- G-73: fine (2 clauses)
- G-74: fine (2 clauses)
- G-75: fine (2 clauses)
- G-76: fine (2 clauses)
- G-79: fine (1 clause)
- G-80: fine (2 clauses)

What I could not judge:
- **Grounding questions for G-50 and G-48:** these are outside clause coverage, but they bear on whether the rows count as defects.
  - **G-50:** N-901 drops every caller reference to the pool, as N-104 does for G-20, which is "open (Q2)". The headers describe the outcome it shows: `jwks_cache_options.hpp:56-59` ("not on one of the executor's threads unless the cache's owner lets go there"), `oauth_server_authorization_options.hpp:33-34` and `access_token_verifier.hpp:40-41`. The case saw no crash, so the defect rests on a section 6 rule only.
  - **G-48 (P-905, P-906):** both ask for an answer by `fetchTimeout`. `resolveAsync`'s own contract ties the wait to the end of the retrieval (`jwks_cache.hpp:74-75`), while the class and option docs say "at most `fetchTimeout`". Which one governs is for the owner to decide.
- **G-71:** P-806's child reports `ServerToolTask: mutex lock failed` without naming the mutex. Its atexit handler runs after every static built after it, so the cache mutex is the likely culprit by code path (`validator.cpp:554-558`) but not observed.
- **G-46:** the stored TSan detail is cut off (only the end of the last report is kept), so I could not check the "seven data-race reports" count or which accesses race.
- **Matrix rows:** I judged them from the recorded `reason`/`observed` texts and the D.3 table. I did not recheck each cell against the `matrix-*.json` files. I ran nothing; I only read files and evidence.
