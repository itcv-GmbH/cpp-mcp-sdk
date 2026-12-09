Verdict: OPEN

# Gate M3: bounded check of the fixes for the M3 fix check (`56f5903`)

Reviewer: M3TurnCheck (independent; wrote neither the code nor the two earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `56f5903`; working tree clean apart from the
untracked `m3-fix-check.md`. Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan),
`build/cm-tsan` (TSan); their `libmcp_sdk.a` were written 07:15:15 / 07:15:27 / 07:15:41, after the newest file under
`src/` and `include/` (`client_dispatch.cpp`, 07:14:46).

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-turncheck/` (nothing else written):

- `S/run_m3.py`: the runner of `tmp/m3-fixcheck-after` with `DIR` changed. Every run has a timeout; a stalled
  reproducer samples itself (`sample`) before it goes on, and keeps what it stalled on alive so the teardown cannot hang.
- `S/m3_turncheck.cpp`: new reproducers (public headers and Catch2 only), binary `tc_*`.
  `S/m3_fixcheck.cpp`: the second report's reproducers, unchanged except the sample path, binary `fx_*`.
- `S/mutate.py`: step 5 and before/after controls. A product source is copied into `S/mutants`, a fix is taken out
  (text edit, or the whole file of an older commit), the copy is compiled with the exact compile command of the
  chosen build and placed before the archives, either in a relink of the existing test objects (with an unmutated
  relink as control) or in a link of `tc_<build>.o`.
- Logs: `S/run_final.log`, `S/run_all.log`, `S/run_waiters.log`, `S/rerun_fixcheck.log`, `S/mutate_*.log`, per run
  `S/logs/*`, `S/mutants/*`; stack samples of every stalled run in `S/logs/sample_*.txt`.

## Findings of the second report

| ID | Result | Evidence |
|---|---|---|
| N1 | closed for the reported sequence; replacement defective (T1) | `client.cpp:485-652` (`TurnTaking`), `:1747-1768` (`callInTurn`), `:2134-2359` (legacy chain). `[fx-legacy-deadlock]` re-run on these builds 3/3 per build: `initialize within 10 s after the 404: success`; controls `[fx-legacy-two-threads]`, `[fx-legacy-alone]` 3/3 per build (`S/rerun_fixcheck.log`). The new N1 test fails with `client.cpp` of `1bff34c` (step 5). A turn is taken by work that has its thread, so the nesting of N1 is gone, and no legacy send holds a thread while it waits. But a waiter that was called back holds a `Wake` that travels with its post to the blocking executor, and while it is held no other waiter is called back, also not one that needs no thread of the runtime: T1 (blocking). |
| N2 | closed | `client.cpp:584-643`. `[tc-waiters-shutdown]` (1000 calls that became waiters, then `Runtime::shutdown()`) 3/3 per build: `callbacks after stop()=1001 of 1001`. With the single-pumper gate taken out it crashes: Release 3/3 `rc=-10` (SIGBUS), ASan 3/3 `AddressSanitizer: stack-overflow ... T3/T4` in `TurnTaking::pump` <- `Token::~Token` <- `callInTurn` lambda <- `OwnedExecutor::execute` (`S/mutate_tc_*.log`). The commit's own N2 test does not reach this code (step 5). |
| N3 | closed | `client_dispatch.cpp:407-467`, `:469-491`; `runtime.cpp:46-66`, `:147-200`, `:296-338`. `[fx-defer-shutdown-race]` 3/3 per build: `request within 3 s after shutdown: error(Router stopped before response was received.)`. Each `defer()` adds one item and one `runDeferred()` (handler or `~Post`, never both: `ran` is set before the run, the local `post` keeps the object until `defer()` has posted); `runDeferred()` pops the front under `mutex_`, so nothing runs twice and the pop order is the push order. `~Post` runs either at the end of `defer()` (post dropped at once) or inside `ManagedIoContext::drainOnShutdown()` on the thread that calls `Runtime::shutdown()`: no runtime lock is held there (`stopMutex` released, `executeFence` closed), but `running_in_this_thread()` of the blocking context is true while it runs. After `stop()` has closed `scope_`, `runDeferred()` returns at `tryAcquire()`, and one that got its lease first is joined by `stop()`, so no deferred work runs after `stop()` returned. |
| N4 | closed | `client_dispatch.cpp:967-979`. `[fx-handlerequest-after-stop]`, `[fx-handlerequest-after-stop-manual]` 3/3 per build: `answer=error(Client is stopped.)`, 0 handler calls. `[tc-handlerequest-race]` (4 threads call `handleRequest()` while `stop()` runs, 20 rounds) 3/3 per build: `handler entered after stop() returned=0; success answers to calls made after stop() returned=0` (2.6 to 2.9 M calls per Release run, 0.2 M per TSan run). `[tc-handlerequest-stop-inside]` (the handler calls `stop()` on the thread inside `handleRequest()`) 3/3 per build: returns at once, `stop() returned inside the handler=1`; `stop()` does not wait for its own frame (`AsyncScope::join()` exempts the joining thread). The handler's own success answer is then replaced by `error(Client stopped before the request handler completed.)` (the sweep answers the entry); consistent with `client.hpp:417-418`. |
| N5 | closed | `stdio_client_transport.cpp:112-134`, `:517`, `:531`; `client_core.cpp:244-290`. [read-only] The reader thread and the subprocess post `reportError(reporter, ...)` to the handler executor; `reporter` is the client's `errorReporter_`, which queues `Core::report()`, which reports only inside `scope_.tryEnter()`: once `stop()` has begun the report is dropped, also when the post runs after `stop()` returned; a runtime that was shut down drops the post. Not reproduced (needs a child process). |
| N6 | closed | `client_dispatch.cpp:1395-1451`, `:1503-1578`. [read-only] Every interleaving of the completion's first CAS (`kSending` -> `kCompleting`/`kDroppedFirst`) with `dispatchOutboundMessage()`'s CAS (`kSending` -> `kReturned`/`kThrew`) and the second CAS of each (`kCompleting` -> `kCompletedFirst` against `kCompleting` -> mine) ends the send exactly once and tells someone: completion first and returns (`failure` read after the failed CAS, seq_cst), `kReturned` first (completion reports), `kThrew` first (completion ignored), `kCompleting` then `kReturned` (completion reports from the fall-through), `kCompleting` then `kThrew` (dispatch throws, completion drops its authorization record), drop first (dispatch throws). Remark R5. |
| N7 | documented, one entry wrong | `transport.hpp:77-83`. The late `tasks/cancel` (router) and `notifications/initialized` (`session.cpp:886-922`) do go through `asyncSend()` on the named threads. The follow-up `notifications/cancelled` of a listen does not: see R4. |
| M3-R6 | documented as stated | `session.hpp:229-232`. A value is published only by `handleInitializeRequest()` (requires `kCreated`, `session.cpp:727`) and `acceptInitializeResponse()` (requires `kInitializing`, entered only from `kCreated`, `:542-553`; its failures go back to `kCreated` without publishing). After success no path sets `kCreated`, so the history holds two values at most. |

## T1 (blocking): a caller-driven waiter waits behind a runtime-driven `Wake` that needs the blocking executor

**Code.** `TurnTaking::pump()` (`client.cpp:600-617`) calls a waiter back only while no other `Wake` is held
(`!waking_`, `:605`). `Operation::callInTurn()` (`:1752-1768`) is called back with the `Wake` and hands it, inside
the work it gives `driver->user()`, to where the call will run; the `Wake` goes only when that work runs and takes the
turn (`:1760`) or when the work is destroyed. For a runtime-driven operation `driver->user()` is a post to the blocking
executor (`RuntimeDriver::user`, `:734`). For a caller-driven operation (the synchronous API: `StreamableHttpClient::send()`
via `runBlocking()` `:1074-1095`, reached by `Client::sendNotification()` -> `Session::sendNotification()` ->
`Transport::send()`, `client_dispatch.cpp:903-916`, `session.cpp:625-631`, `streamable_http_client_transport.cpp:209-236`)
the call runs on the calling thread and needs no thread of the runtime, but when it finds the turn taken it waits in
the same queue. So when a runtime-driven waiter is ahead of it, the caller-driven call waits until the blocking
executor has run that waiter's post. If every blocking-executor thread waits for the caller-driven call, nothing moves,
ever. The SDK itself parks a blocking thread on application work: a request handler of the `std::future` kind whose
future is not ready is awaited on the blocking executor (`router.cpp:537-559`).

Sequence of `[tc-future-handler-wake]` (runtime 1 I/O, 1 handler, 1 blocking thread B; `connectHttp(options, executor)`
with `serializeExecutorCalls` at its default):
1. Application thread T0: `client->sendNotification("notifications/test/hold")`; its executor call takes the turn on T0
   and parks.
2. `sendRequestAsync("ping")`: its call runs on B, finds the turn taken, waits (W_R); B is free again.
3. The peer's request `test/act` (`handleMessage()`) reaches a `RequestHandler` that returns a future which application
   thread T1 fulfils after `client->sendNotification("notifications/test/progress")`. The router parks B on that future.
4. T1's call finds the turn taken and waits behind W_R.
5. T0's executor call returns; the turn is given up on T0, W_R is called back, its call is posted to B with the `Wake`.
   B is parked on T1's future, T1 waits for the `Wake`, the `Wake` waits for B.

**Reproducer.** `S/m3_turncheck.cpp` `[tc-future-handler-wake]`; controls `[tc-future-handler-alone]` (no held turn).
Same pattern with application work posted to `runtime->blockingExecutor()` instead of a handler future:
`[tc-sync-wake]`; controls `[tc-sync-wake-two-threads]` (2 blocking threads), `[tc-sync-wake-alone]` (no second call).

**Command.** `cd S && MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 M3_SRC=m3_turncheck.cpp M3_BIN=tc python3 run_m3.py --runs 3 --timeout 120 "[tc-future-handler-wake]" "[tc-future-handler-alone]" "[tc-sync-wake]" "[tc-manual-sync-wake]"`
(`S/run_final.log`; controls also in `S/run_all.log`); before/after: `BUILD_KEY=release RUNS=3 python3 mutate.py tc-client-1d887a7 tc-client-1bff34c` (`S/mutate_tc_release.log`).

**Observed.**

| Build | `[tc-future-handler-wake]` | `[tc-sync-wake]` | controls |
|---|---|---|---|
| Release | 3/3: `within 10 s after it ended: the handler's notification pending, ping pending; executor saw: [POST initialize, POST notifications/initialized, POST notifications/test/hold]`, then `stop() returned after 0 ms; 3 s later the handler's notification: still pending, ping error(Client stopped before response was received.)` | 3/3: `second call pending, ping pending`, after `stop()`: `second call still pending` | `-alone`, `-two-threads` 3/3 each: `returned`, `ping success` |
| ASan+UBSan | 3/3, same lines, no sanitizer report | 3/3, same | 3/3 each pass |
| TSan | 3/3, same lines, no TSan report | 3/3, same | 3/3 each pass |
| Release, `client.cpp` of `1d887a7` (mutex) | 3/3 pass: `the handler's notification returned, ping success` | 3/3 pass: `second call returned, ping success` | |
| Release, `client.cpp` of `1bff34c` (`OneAtATime`) | 3/3 stall, same lines | 3/3 stall | |

Every stalled run's sample (`S/logs/sample_tc-future-handler-wake_*.txt`, `sample_tc-sync-wake_*.txt`) shows the one
blocking thread in `Router::Core::consumeLegacyFutureIntoResponder` -> `future::get` (or in the application's
`Client::sendNotification`), and the application thread in `Client::sendNotification` -> ... ->
`WaitingCaller<StreamableHttpSendResult>::wait()` -> `condition_variable::wait`; the ping's POST never reaches the executor.

**Consequence.** An application call (`Client::sendNotification()`, or the synchronous `StreamableHttpClient` API)
never returns, the peer's request is never answered, every later executor call of the client stalls behind it, and
the blocking thread stays parked after `Client::stop()` has returned, so destroying the runtime waits for it forever.
Conditions: a `RequestExecutor` with `serializeExecutorCalls`; a synchronous call holds the turn on an application
thread; a runtime-driven call waits; a second synchronous call waits behind it; every blocking-executor thread waits
for that second call (a `std::future` request handler fulfilled by it, or application work on the blocking executor).
Introduced with `OneAtATime` in `4c21640` (the turn itself was held by the post) and not closed by `56f5903` (the
`Wake` is). The manual-runtime form `[tc-manual-sync-wake]` (3/3 per build stall; one poll from another thread
releases it: `one poll from another thread ran 2 handlers; the poll thread's call then: returned`) is not counted:
`runtime.hpp:22-24` forbids blocking calls on the driving thread. Direction: a waiter that needs no thread of the
runtime must not wait for one that does, e.g. give the `Wake` up when the woken call is handed to the blocking
executor and let that call ask again with `tryTake()`/`wait(again)` when it runs.

## Step 5: do the new regression tests fail with their fix taken out?

`BUILD_KEY=<build> RUNS=3 python3 S/mutate.py <mutant>`; control = the same relink without the mutant object.

| Test | Fix taken out (mutant) | Release | ASan+UBSan | Control |
|---|---|---|---|---|
| http client: the legacy HTTP+SSE fallback completes while another executor call waits behind the initialize POST | `client.cpp` of `1bff34c` (`client-1bff34c`) | 3/3 fail `http_client_model_test.cpp:1242 REQUIRE(isReadyWithin(initialized, kMustHappen))` | 3/3 fail, same line | 3/3 pass per build |
| http client: executor calls that wait for their turn end when the runtime is shut down | `client.cpp` of `1bff34c` | 3/3 **pass** | 3/3 fail `AddressSanitizer: stack-overflow ... T3` | 3/3 pass |
| same test | `TurnTaking::pump()` nests again (`if (false && pumping_)`, `pump-nests`) | 3/3 **pass** | 3/3 **pass** | 3/3 pass |
| client: a request whose send was due behind other blocking work ends when the runtime is shut down | `~Post` does not run the work (`post-runs-not`) | 3/3 fail `client_model_test.cpp:2246` (pending after 10 s) | not run | 3/3 pass |
| client: a request handed to handleRequest() on a stopped client is answered with an error and reaches no handler | `handleRequest()` admits after `stop()` (`handlerequest-admits`) | 3/3 fail `:2295` (`ErrorResponse`) and `:2302` (`calls == 0`), both runtimes | not run | 3/3 pass |
| Coverage client: sampling task workers report rejections and failures (rewritten section) | same (`handlerequest-admits-coverage`) | 3/3 fail `coverage_client_test.cpp:750` | not run | 3/3 pass |

The N1, N3 and N4 tests fail without their fix. The N2 test does not test the fix: with one blocking thread the 1000
queued calls never get their first attempt, so none of them becomes a `TurnTaking` waiter; they sit in the blocking
executor's queue and are dropped by the drain (`[fx-queue-shutdown]` shows `executor calls so far=3`). It catches only
the recursion of the old `OneAtATime`, and only under ASan. `[tc-waiters-shutdown]` (two blocking threads, so the
queued calls become waiters) catches the `pump-nests` mutant in Release and ASan (N2 row).

## Step 6: statements against the code

- `client.hpp:114-115` (`handleRequest()` on a manual runtime when polled): matches (`router.cpp:676-680`).
- `client.hpp:120-125` (two exceptions of the reporter rule): matches (`client_core.cpp:251-258`; stdio reports after
  a shutdown are dropped, `stdio_client_transport.cpp:122-133`). [read-only]
- `client.hpp:417-424` (`handleRequest()` after `stop()`): matches (N4 row).
- `transport.hpp:77-83`: wrong for the listen follow-up (R4); otherwise matches.
- `session.hpp:229-232`: matches (M3-R6 row).
- `CHANGELOG.md:149-151`, `:152-158`, `:163-164`: match (N4, N5, N3 rows; a request deferred before the shutdown ends
  with the router's refusal, `router.cpp:864-867`). `:159-162`: "A call that waits for its turn holds no thread"
  holds for runtime-driven calls only; a caller-driven call waits on its own thread and, through T1, can wait for a
  thread of the blocking executor. "A send of the legacy fallback no longer holds a thread of the blocking executor
  while it waits for its exchanges" matches.

## Remarks

- R1 (step 5) The N2 regression test guards the old design, not the fix (table above). [reproduced]
- R2 The legacy turn is given up before the completion is delivered (`succeed()`/`fail()`, `client.cpp:2046-2048`,
  `:2061-2063`), and the next legacy send's first step runs inline there (`RuntimeDriver::resume`, `:735`;
  `sendLegacy`, `:2153`). With a `RequestExecutor` that only posts the next exchange; with an `AsyncRequestExecutor`
  that completes inline, the next send can be delivered before the previous one. The blocking code finished a send
  before the next began. [read-only]
- R3 A failed exchange of the endpoint GET or of the POST of a legacy send whose lease was closed now ends with
  `kSseStreamTerminatedError` (`failExchange`, `:1802-1817`); the blocking code passed that exchange's own error
  through and converted only the GET polls. Other texts, the retry limit, `Last-Event-ID`, the endpoint event and the
  buffered messages match `1bff34c`. [read-only]
- R4 (N7) The follow-up `notifications/cancelled` of a cancelled listen is sent by `finishOutboundSend()` through
  `sendNotificationWithoutProbe()` -> `Session::sendNotification()` -> `Transport::send()` (`client_dispatch.cpp:1376-1381`,
  `:903-916`, `session.cpp:629`), the synchronous call, on the thread that completed the listen's send; not through
  `asyncSend()` as `transport.hpp:80-82` says. Not reached on HTTP (`closeRequestStream()` returns true there); on stdio
  `send()` may wait for the blocking executor (`stdio_client_transport.cpp:462-464`). Not traced further. [read-only]
- R5 (N6) In the `kCompleting` -> `kThrew` window the completion's `finishOutboundSend()` has run (schema entry erased,
  listen `sendCompleted`, possibly the follow-up cancel), and `dispatchOutboundMessage()` throws
  `classifySendFailure(thrown)` without recording an authorization failure (`client_dispatch.cpp:1554-1565`). Only a
  transport that both completes and throws reaches it. [read-only]
- R6 Order: `tryTake()` ignores `waking_`, so a call that has its thread when the turn frees takes it before the
  waiter that was called back. Not observed as starvation: `[tc-barging]` (300 synchronous notifications in a loop,
  one runtime-driven request) 3/3 per build: `ping answered after iteration 6 of 300`. [reproduced]
- R7 A `RequestExecutor` that calls `Client::stop()` holds the executor turn, so the DELETE of `terminateSession()`
  waits for it: `stop()` takes `sessionTerminationTimeout` and sends no DELETE (`streamable_http_client_transport.cpp:596-627`).
  Bounded; the same in `1bff34c` and, through `requestExecutorMutex` around the executor call
  (`1d887a7:src/transport/http/client.cpp:1970-1975`), in `1d887a7`. [read-only]
- R8 For a runtime-driven call the executor turn also covers the continuation of the exchange: `callInTurn()` holds
  the turn across `(*call)()`, which includes `deliver()` and, through the inline `RuntimeDriver::resume()`, the next
  steps of the operation and the delivery of its completion to the transport and the client
  (`client.cpp:1758-1762`, `:1970`, `:735`). `1d887a7`'s mutex covered the executor call only. A synchronous call of
  the same client made from that continuation would wait for the turn its own thread holds; I found no such call in
  the SDK on HTTP (R4 is not reached there). [read-only]

## What I did not look at

- `http_client_runtime.cpp` and every `AsyncRequestExecutor` path (cancellation hooks, inline completion); the token
  provider's 401 retry and `waitBeforeReconnect` as hooks of a legacy send (read only, not run); a legacy send driven
  by the synchronous API (`CallerDriver`) beyond reading.
- Whether `[tc-sync-wake]`'s pattern arises with only SDK work on the blocking executor other than the `std::future`
  handler await (task work and stdio writes not checked).
- The stdio paths behind R4 and the stdio reporter beyond reading (no child-process reproducer).
- Server, HTTP server, runners, auth, tasks, the teardown matrix, full test suites (only the named cases, through
  relinks), Windows paths, `build/linux-ci`, `build/cm-authoff`. Step 5 mutants for N3/N4 ran on Release only.
