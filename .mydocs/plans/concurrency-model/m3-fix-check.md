Verdict: OPEN

# Gate M3: bounded check of the fixes for the M3 check (`4c21640`)

Reviewer: M3FixCheck (independent; wrote neither the code nor the first report). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, HEAD `1bff34c` (only `.mydocs/` differs from `4c21640`), working tree
clean. Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan); their
`libmcp_sdk.a` were written 05:52:26 / 05:53:27 / 05:53:48, after the newest file under `src/` and `include/`
(05:50:57).
Scratch directory `F` = `/Users/ben/Development/ordis/mcp/tmp/m3-fixcheck/`:

- `F/run_m3.py`: the first report's runner with `DIR` changed (and `M3_SRC`/`M3_BIN` to pick the source and binary
  name). Every run has a timeout; a stalled reproducer samples itself (`sample`) before it goes on.
- `F/m3_spotcheck.cpp`: the first report's reproducers, unchanged. `F/m3_fixcheck.cpp`: new reproducers (public
  headers and Catch2 only).
- `F/mutate.py`: step 3 (fix taken out of a private copy of the source, relinked with the existing test objects).
  `F/old_client.py`: links `F/m3_fixcheck.cpp` with `src/transport/http/client.cpp` of `1d887a7` (before/after control).
- Logs: `F/rerun_first_report.log`, `F/run_fixcheck_all.log`, `F/mutate_results.log`, per run `F/logs/*`,
  `F/mutants/*`.

## Findings of the first report

| ID | Result | Evidence |
|---|---|---|
| M3-1 | closed | `client_core.cpp:676-682`. `[m3-a5-manual]` 3/3 per build: `handler ran before stop()=0, after stop() returned=0 (poll ran 1 handlers)`; `[m3-a5-threaded]` 3/3 per build: `handler ran=0 before stop()=0 after stop() returned=0`; `[m3-a5-uaf]` 3/3 per build pass, no ASan report (the posted `startInbound()` finds the entry removed). Reasoning: `scope_` is closed in `beginStop()`, so after `scope_.join()` no `handleMessage()` can admit a request; `sweepInbound()` marks every entry `removed` under the router mutex, so a `startInbound()` that runs later returns at once, and one that already took the entry holds a frame the second `waitForActiveCallbacks()` waits for. The inbound completion is unbound and checks `hasStopped()`, so the sweep sends nothing. Both new tests fail with the fix taken out (step 3). The public `Client::handleRequest()` is not covered by the fix: N4. |
| M3-2 | closed | `client_core.cpp:231-290`, `streamable_http_client_transport.cpp:310-331`. `[m3-a2-reporter-io]` 3/3 per build: `called on the handler thread`. `[m3-a6-reporter-stop-io]` 3/3 per build: `reporter on I/O thread=0 ... work posted to the I/O executor meanwhile waited 0 ms` (the `stop()` inside the reporter still takes 3004-3034 ms, now on the handler thread). New: `[fx-reporter-drop]` (the reporter drops the last `shared_ptr<Client>`) 3/3 pass per build, no sanitizer report. Exceptions to the new statement: N5. |
| M3-3 | documented as stated | `client.hpp:226-228`, `CHANGELOG.md:102-106`. `[m3-a7-selected-version-view]` still reads freed memory (ASan 3/3 `heap-use-after-free`), which the new text allows: the view is read after the session died. While the session lives the view is valid because `negotiatedHistory_` keeps every negotiated value (so M3-R6's growth is now what this statement relies on). |
| M3-4 | open (narrowed) | `client_dispatch.cpp:425-429`. `[m3-a1-defer-after-shutdown]` 3/3 per build pass (`ready within 3 s after the probe answer=1`). Work deferred *before* `Runtime::shutdown()` whose run is still queued on the blocking executor is dropped by the shutdown and again waits for `stop()`: N3, 3/3 per build. |
| M3-5 | closed as stated; replacement defective | `client.cpp:490-611`, `:2049-2064`, `:2266-2279`. No SDK mutex is held while the executor, the token provider or `waitBeforeReconnect` runs (`requestExecutorMutex`, `legacyMutex` and the `userOneAtATime` strand are gone; allow-list `client.cpp` mutex 3 -> 2 matches). The queue that replaces them parks a blocking-executor thread on a turn held by work that needs a blocking-executor thread: N1 (blocking). |
| M3-R1 | documented as stated | `client.hpp:418-419`. `[m3-a4-async-after-stop]` 3/3 per build: `threw=none; callback ran after stop() returned=1`, as the header now says. |
| M3-R2 | closed | `streamable_http_client_transport.cpp:600-605`: on a manual runtime `terminateSession()` returns before the DELETE; nothing polls. The extended test fails with the old poll loop restored (step 3). |
| M3-R3 | documented, incomplete | `transport.hpp:77-80` now names the blocking executor and `notifications/initialized`; two more call sites remain unnamed: N7. |
| M3-R4 | open (not addressed) | No change to the live SSE read chain or the router's callback queue in `4c21640`. Remark, as before. |
| M3-R5 | closed for the reported order | `client_dispatch.cpp:1360-1363`, `:1477-1486`. A completion that arrives after the `kThrew` CAS is ignored. A window remains: N6 (read-only). |
| M3-R6 | open (not addressed) | `negotiatedHistory_` unchanged; see M3-3. Remark, as before. |

## New findings

| ID | Severity | Evidence | File:line | Statement |
|---|---|---|---|---|
| N1 | blocking | [reproduced] | `src/transport/http/client.cpp:490-611` (`OneAtATime`), `:2049-2064` (`executeOnce`), `:2266-2279` (`SendOperation::sendLegacy`), `:1221-1250` (`beginLegacyFallback`), `:1035-1054` (`runBlocking`) | The legacy HTTP+SSE fallback with a `RequestExecutor` (default `serializeExecutorCalls`) stalls until `stop()` when another executor call was queued behind the `initialize` POST and no second blocking thread is free: the legacy piece waits on its blocking thread for an `executorCalls` turn held by a piece that waits for a blocking thread. Introduced by `4c21640` (the same reproducer passes with `client.cpp` of `1d887a7`). |
| N2 | remark | [reproduced] | `client.cpp:519-527`, `:563-605` | `OneAtATime` ends a turn from `~Turn()` and starts the next piece from there; when a piece's post is dropped (after `Runtime::shutdown()`) the next `startNext()` runs inside the previous one, so the recursion is as deep as the queue. ASan: stack overflow on a runtime worker with 1000 queued requests (3/3); Release and TSan 3/3 survive at that depth. |
| N3 | open part of M3-4 | [reproduced] | `src/client/client_dispatch.cpp:390-430`, `src/runtime/runtime.cpp:305-313` | A deferred run that was posted before `Runtime::shutdown()` and not run yet is dropped by the shutdown (the wrapper returns when `shutDown` is set); the request that waited for the probe stays pending until `stop()`. |
| N4 | remark (statement) | [reproduced] | `include/mcp/client/client.hpp:418`; `src/client/client_dispatch.cpp:930-933`; `src/jsonrpc/router.cpp:667-695` | "A call made on a stopped client fails" does not hold for `Client::handleRequest()`: after `stop()` it runs the application's handler (threaded runtime: on the calling thread; manual runtime: at the next `poll()`) and answers success. `Client::stop()` never closes the router. |
| N5 | remark | [read-only] | `src/client/client_core.cpp:253-258`; `src/jsonrpc/router.cpp:1297-1301` | The error reporter is not always called on the handler executor: while `create()` builds the core it is called synchronously, and after `Runtime::shutdown()` `enqueueCallback()` runs the queue inline on the reporting thread (with every other queued callback), which can be an SDK thread such as the stdio reader (`ReaderThread` reports through `threadBoundary`). |
| N6 | remark | [read-only] | `src/client/client_dispatch.cpp:1360-1371`, `:1477-1486` | The `kThrew` check in `onOutboundSendCompleted()` is check-then-act: a completion that reads `kSending` just before `dispatchOutboundMessage()` stores `kThrew` still runs `finishOutboundSend()`, so the double finish of M3-R5 (an orphaned `authorizationFailures_` entry; for a notification a report and a throw for one send) remains possible in that window. No send ends untold. |
| N7 | remark (statement) | [read-only] | `include/mcp/transport/transport.hpp:77-80`; `src/jsonrpc/router.cpp:1013-1023`; `src/client/client_dispatch.cpp:1321-1335` | `asyncSend()` is also called for a late `tasks/cancel` on the thread that hands over the response (`Router::dispatchResponse`) and for the follow-up `notifications/cancelled` of a cancelled listen on the thread that completes the listen request's send; the header names only `notifications/initialized`. |

## N1: the legacy fallback stalls on a turn held by work that needs the blocked thread

**Code.** With `serializeExecutorCalls` every call of the application's `RequestExecutor` is a piece of
`Impl::executorCalls`, and every legacy send a piece of `Impl::legacySends` (`OneAtATime`, `client.cpp:490-611`). A
piece holds its queue's turn from the moment `startNext()` hands it to its runner (`:594`), not from the moment it
runs: for a runtime-driven operation the runner is `RuntimeDriver::user()` (`:693`), a post to the blocking executor,
so the turn is held while the piece waits in the executor's queue. The legacy piece itself is blocking code: it runs
on a blocking-executor thread and waits there (`runBlocking()` → `WaitingCaller::wait()`, `:1035-1054`) for each of
its exchanges (`beginLegacyFallback()` → `executeBlocking(GET)`, `:1234`), and each exchange is a piece of
`executorCalls` again (`executeOnce()`, `:2055-2058`). Sequence with one blocking thread B:
1. `initialize` POST (piece P1 of `executorCalls`) runs on B; a `ping` sent meanwhile queues P2 behind it.
2. P1's 404 is delivered inline (`deliver()` → `RuntimeDriver::resume()` runs the step at once, `:1956-1959`, `:694`):
   `onPostResponse()` → `sendLegacy(true)` → `legacySends.run()` posts the legacy piece L1 to the blocking executor.
3. P1 returns; its turn ends and `startNext()` posts P2, which now holds the `executorCalls` turn, behind L1.
4. B runs L1; its GET is queued behind P2; B waits in `WaitingCaller::wait()` for it. P2 needs B. Nothing moves until
   `stop()` cancels the operations.
Before `4c21640` P1, P2 and L1 were items of one strand and L1's own exchanges ran on B under
`requestExecutorMutex`, so the strand ran P2 before L1 and nothing waited on a queue. The plan's rule for HCL
("never block a blocking-executor thread on work that needs the blocking executor") is broken by the nesting of the
two queues.

**Reproducer.** `F/m3_fixcheck.cpp` `[fx-legacy-deadlock]`: `Runtime` with 1 I/O, 1 handler, 1 blocking thread;
`Client::connectHttp(StreamableHttpClientOptions{enableLegacyHttpSseFallback=true, enableGetListen=false}, executor)`
where the executor is a legacy HTTP+SSE server (POST `/mcp` → 404, GET → `event: endpoint` `/rpc`, POST `/rpc` →
JSON answer; the `initialize` POST to `/mcp` parks until released). `initialize()`, then `sendRequest("ping")` while
the POST is parked, release, wait 10 s. Controls: `[fx-legacy-two-threads]` (2 blocking threads, same steps) and
`[fx-legacy-alone]` (1 blocking thread, no `ping`).

**Command.** `MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 M3_SRC=m3_fixcheck.cpp M3_BIN=fx python3 F/run_m3.py --runs 3 --timeout 120 "[fx-legacy-deadlock]" "[fx-legacy-two-threads]" "[fx-legacy-alone]"`;
before/after: `python3 F/old_client.py "[fx-legacy-deadlock]" 3`.

**Observed.**

| Build | `[fx-legacy-deadlock]` | `[fx-legacy-two-threads]` | `[fx-legacy-alone]` |
|---|---|---|---|
| Release | 3/3: `initialize within 10 s after the 404: pending; ping: pending; executor saw: [POST /mcp initialize]`; then `stop() returned after 0 ms; initialize then: error(Client stopped before response was received.)` | 3/3 `success; ping: error(Failed to send outbound request.)`, executor saw `POST /mcp initialize, POST /mcp ping, GET /events, POST /rpc initialize, POST /rpc <notification>` | 3/3 `success` |
| ASan+UBSan | 3/3, same line; no sanitizer report | 3/3 `success` | 3/3 `success` |
| TSan | 3/3, same line; no TSan report | 3/3 `success`, no TSan report | 3/3 `success` |
| Release, `client.cpp` of `1d887a7` | 3/3 `success; ping: error(Failed to send outbound request.)` (`F/mutants/before__fx-legacy-deadlock_run*.log`) | | |

Every stalled run's sample (`F/logs/sample_fx-legacy-deadlock_*.txt`, 10 files) shows the only blocking thread in
`OneAtATime::startNext()::lambda` → `SendOperation::sendLegacy` lambda → `Impl::beginLegacyFallback` →
`Impl::runBlocking<ServerResponse, executeBlocking…>` → `WaitingCaller::wait()` → `condition_variable::wait`.

**Consequence.** `Client::initialize()` against a legacy server never completes, and the runtime's blocking thread is
held, which stalls every other hook, deferred send and legacy `std::future` handler on that runtime, until someone
calls `stop()`. Conditions: a user `RequestExecutor` (`serializeExecutorCalls` is the default), a legacy HTTP+SSE
peer, a second executor call issued while the `initialize` POST is in the executor (a `ping` is allowed then), and no
other free blocking thread when that call's piece is posted (one blocking thread, or the others busy). With more free
blocking threads the same nesting still makes the legacy send wait for unrelated blocking work. Directions: let a
piece take its turn when it starts running rather than when it is posted, or run a legacy send's own exchanges
without a second `executorCalls` turn (the legacy queue already serializes them).

## N2: `OneAtATime` recursion as deep as the queue after `Runtime::shutdown()`

**Code.** `startNext()` (`client.cpp:563-605`) keeps a local `shared_ptr<Turn>` while it calls the runner; when the
runner drops the piece (a post to a runtime that is shut down is dropped inside `OwnedExecutor::execute()`,
`runtime.cpp:314-319`), the local is the last owner, and its release at the end of `startNext()` runs `~Turn()` →
`end()` → `startNext()` for the next piece, on the same stack. Each level also destroys the dropped operation, whose
`Completion` reports to the client on that stack.

**Reproducer.** `[fx-queue-shutdown]`: modern peer in a `RequestExecutor`, 1/1/1 runtime; a request parks in the
executor, 1000 `sendRequestAsync()` queue behind it (the router's in-flight limit of 1024 caps requests), the runtime
is shut down on another thread, then the parked call is released.

**Command.** `MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 M3_SRC=m3_fixcheck.cpp M3_BIN=fx python3 F/run_m3.py --runs 3 --timeout 120 "[fx-queue-shutdown]"`.

**Observed.** ASan+UBSan 3/3: `AddressSanitizer: stack-overflow ... T3` (a runtime pool worker), printed stack
alternating `OneAtATime::startNext()` / `OneAtATime::Turn::~Turn()` (111 levels shown before truncation) above
`RuntimeDriver::user` → `OwnedExecutor::execute` → `~SendOperation` → `Client::Core::onOutboundSendCompleted`.
Release 3/3 and TSan 3/3 pass (`callbacks=1001 of 1001`; with `FX_QUEUED=100000` Release still passes, about 1023 of
them are queued and the rest refused by the in-flight limit). Not a crash in Release at the reachable depth on this
machine; a remark because the depth is bounded only by the in-flight limit and the frame size, and the sanitizer lanes
gate.

## N3: work deferred just before `Runtime::shutdown()` still waits for `stop()` (open part of M3-4)

**Code.** `defer()` runs the work in place only when `isShutdown()` is already true after the post
(`client_dispatch.cpp:425-429`). A post that was queued before the shutdown is drained by `drainOnShutdown()`, whose
wrapper returns without running it once `shutDown` is set (`runtime.cpp:305-313`).

**Reproducer.** `[fx-defer-shutdown-race]`: as `[m3-a1-defer-after-shutdown]`, but the one blocking thread is busy
with other work when the probe is answered (so `runDeferred()` is queued), then `runtime->shutdown()` on another
thread, then the busy work ends.

**Observed.** Release, ASan+UBSan, TSan 3/3 each: `request within 3 s after shutdown: pending; after stop(): error(Failed to send outbound request.)`.

**Consequence.** Same as M3-4: a caller in `sendRequest(...).get()` waits until another thread calls `stop()`,
although the probe was answered before the shutdown. The owner may count it under R12-11 ("admitted before
`Runtime::shutdown()` completes at `stop()`"); the first report did not, because the answer had arrived.

## N4: `Client::handleRequest()` on a stopped client

`[fx-handlerequest-after-stop]` (threaded) 3/3 per build: `threw=none; handler calls after stop() returned=1; answer=success`.
`[fx-handlerequest-after-stop-manual]` 3/3 per build: `handler calls when handleRequest returned=0, after polling (1 handlers)=1; answer=success`.
`Core::handleRequest()` goes straight to `Router::dispatchRequest()`, which admits while the router is not closed;
`Client::stop()` never closes it (only `destroy()` does). A `handleRequest()` that races `stop()` on a manual runtime is
admitted after the sweep the same way and runs at a later `poll()`. Either refuse the call once `stop()` has begun
(check `scope_` as `handleMessage()` does) or narrow the sentence.

## Step 3: do the new regression tests fail with their fix taken out?

`RUNS=3 python3 F/mutate.py` (Release; mutant object placed before the archives; the unmutated relink as control).

| Test | Fix taken out | Mutant | Control |
|---|---|---|---|
| client: what the peer sent before stop() reaches no handler once stop() has returned | the abort and second wait in `stop()` | 3/3 fail `client_model_test.cpp:2076 CHECK(calls->load() == atReturn)` | 3/3 pass |
| client: on a manual runtime nothing the peer sent before stop() runs when the runtime is polled afterwards | same | 3/3 fail `:2115 CHECK(calls == atReturn)` | 3/3 pass |
| stdio client: the error reporter runs on the handler executor and may stop the client | `errorReporter_(reports_->reporter)` (raw reporter) | 3/3 fail `stdio_model_test.cpp:223 CHECK(reportedOn.get() == handlerThread)` | 3/3 pass |
| http client: the error reporter of the transport runs on the handler executor | `reportLater()` reports at once | 3/3 fail `http_client_model_test.cpp:762` | 3/3 pass |
| client: a request that waited for the discover probe ends when the runtime was shut down meanwhile | the `isShutdown()` branch of `defer()` | 3/3 fail `client_model_test.cpp:2163` (after 10 s) | 3/3 pass |
| http client: the initialize handshake completes on a manual runtime that its caller polls (extended, M3-R2) | old condition and poll loop restored | 3/3 fail `:633 CHECK_FALSE(ran->load())`, `:639` | 3/3 pass |

All five (and the extension) fail without their fix. None covers N1, N3 or N4; M3-5 has no regression test.

## Step 4: statements against the code

- `client.hpp` `stop()` (`:413-427`): matches for what the peer sent (M3-1 reproducers, mutants) and for callbacks
  queued behind a stopping callback (stated exception). "A call made on a stopped client fails" is false for
  `handleRequest()` (N4); `handleMessage()`/`handleNotification()` return normally and drop the message.
- `client.hpp` callback threading rules, error reporter (`:119-121`): matches on the paths reproduced (stdio parse
  error, HTTP listen failure, reporter calling `stop()` or dropping the last handle); exceptions in N5.
- `client.hpp` `selectedProtocolVersion()` (`:226-228`): matches (M3-3 row).
- `transport.hpp` `asyncSend()` (`:73-80`): incomplete (N7).
- `streamable_http_client_options.hpp` `sessionTerminationTimeout` (`:37-41`): matches (`terminateSession()` `:600`,
  M3-R2 mutant). `http_client_options.hpp:72` refers to it.
- `CHANGELOG.md` Unreleased: `:23-25` matches; `:102-106` matches; `:149-150` matches for requests of the peer;
  `:151-155` matches with N5's exceptions; `:156-158` literally true (no lock), but see N1; `:163-164` matches
  (`ReaderThread` created in `stdio_client_transport.cpp:505`, joined by `ReaderThread::stop()`).
- `tools/checks/concurrency_allowlist.json`: `python3 tools/checks/check_concurrency_policy.py` exits 0
  (`186 enforced matches agree with 88 allow-list entries`, `F/policy-check.txt`, `F/policy-list.txt`).
  `client.cpp` mutex 2: `:608` `OneAtATime::mutex_` (nothing called under it) and `:820` `Impl::mutex`: matches.
  `reader_thread.hpp` thread 1: matches (POSIX `poll()` read; it reports only through the client's queued reporter).
  `stdio.cpp` thread 2 / this_capture 1 (Windows stderr reader, `keep`, no DEV-1): wording matches `stdio.cpp:513-534`;
  Windows code not built or run.

## Remarks

- The `stop()` order is sound on every origin I traced (request/notification handler, response callback, queued
  reporter, two concurrent `stop()`, `~Client` in a handler or the reporter, manual runtime): the thread that calls
  `stop()` from a frame is exempt from its own joins, and the sweep only marks entries and completes unbound
  completions that send nothing after `hasStopped()`.
- `OneAtATime` turn hand-off: no two pieces run at once (one `Turn` exists at a time; `end()` is once-only), and a
  turn is not lost except when `make_shared<Turn>` throws (stated in the code). A dropped piece ends its operation
  through the `Completion` destructor, so no operation is left untold. `legacyState` is touched only inside legacy
  pieces (`client.cpp:1224-1409`); TSan saw no race in the legacy reproducers.
- `defer()` after shutdown cannot run work twice or out of order: each `runDeferred()` pops one item at the front under
  `mutex_`, and every `defer()` adds exactly one run (posted or in place).

## What I did not look at

- `http_client_runtime.cpp`; exchange cancellation per phase; the token provider, the 401 retry and
  `waitBeforeReconnect` as pieces of `OneAtATime`; caller-driven (`StreamableHttpClient` synchronous API) pieces
  mixed with runtime-driven ones beyond reading (no reproducer); a token provider or `RequestExecutor` that calls
  `stop()` with the new queues.
- Whether N1 also arises without the legacy fallback (any other nesting of a blocking wait inside a piece); I found
  none by reading, but did not search exhaustively.
- Server, HTTP server, runners, auth, tasks, `GAP-N-403`; the teardown matrix; full test suites (only the named
  cases were run, through relinked binaries).
- Windows paths; Linux/GCC lanes (`build/linux-ci`, `build/cm-authoff`).
