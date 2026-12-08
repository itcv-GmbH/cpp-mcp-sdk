Verdict: OPEN

# Gate M3: independent bounded check of the client half (`1e9a01b..1d887a7`)

Reviewer: M3SpotCheck (independent; did not write the code). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, HEAD `1d887a7`; `src/` and `include/` equal `1d887a7` (only
`tests/concurrency/gap_server_stdio_test.cpp` and its registry file are modified in the worktree, not by me).
Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan); their
`libmcp_sdk.a` were written 03:48:54–03:49:26, after the last source edit of the range (03:48:23).
Scratch directory: `/Users/ben/Development/ordis/mcp/tmp/m3-spotcheck/` (S below). Reproducers: `S/m3_spotcheck.cpp`
(public headers and Catch2 only), runner `S/run_m3.py` (compile flags of `tests/concurrency/client_model_test.cpp`,
link line of `mcp_sdk_test_client_model`; every run has a timeout and is sampled before it is killed; none hung).
Per-run logs: `S/logs/<build>_<tag>_run<N>.log`; summaries: `S/run_all_1.log`, `S/run_uaf.log`, `S/run_a6a7.log`.

## Findings

| ID | Severity | Evidence | File:line | Statement |
|---|---|---|---|---|
| M3-1 | blocking | [reproduced] | `src/client/client_core.cpp:587-613`, `src/jsonrpc/router.cpp:738-747,1871-1895` | `Client::stop()` never closes the router's inbound side, so a peer request admitted before `stop()` whose handler had not started yet starts after `stop()` returned (manual and threaded runtimes); an application that frees what the handler uses after `stop()`, as `client.hpp:409-411` allows, gets a use-after-free. |
| M3-2 | blocking | [reproduced] | `src/client/stdio_client_transport.cpp:77,113-162`; also `src/client/client_core.cpp:441-456`, `src/client/client_dispatch.cpp:1373`, `src/transport/streamable_http_client_transport.cpp:474` | The application's `ErrorReporter` is called on the runtime's I/O thread (stdio parse error and end of output; HTTP inbound/listen/late send failures), contradicting `include/mcp/runtime/runtime_options.hpp:18-19` ("SDK code never runs user callbacks on these threads"); a reporter that calls `Client::stop()` held the only I/O thread for ~2.8 s. |
| M3-3 | blocking | [reproduced] | `src/client/client_protocol_mode.cpp:263-276`; `include/mcp/client/client.hpp:223-225`; `CHANGELOG.md:104-105` | In legacy mode `Client::selectedProtocolVersion()` returns a view into the session's negotiated state, which dies with the session, while the header and CHANGELOG promise a view "valid for the life of the process" (ASan: heap-use-after-free). |
| M3-4 | blocking | [reproduced] | `src/client/client_dispatch.cpp:390-423,520-558`; `src/runtime/runtime.cpp:305-319` | After `Runtime::shutdown()` the post in `Client::Core::defer()` is dropped silently, so a request that waited for the `server/discover` probe stays pending although the probe was answered; only `Client::stop()` completes its future. |
| M3-5 | blocking | [read-only] | `src/transport/http/client.cpp:2148-2165` (with `914-947`, `974-1000`, `1102-1130`, `1206-1262`, `1855-1921`, `1964-1989`) | The legacy HTTP+SSE fallback holds `Impl::legacyMutex` across whole exchanges and runs the application's token provider, `RequestExecutor` and `waitBeforeReconnect` on that thread while the lock is held; the allow-list record for this mutex does not say so. |
| M3-R1 | remark | [reproduced] | `src/client/client_dispatch.cpp:822-851` | `sendRequestAsync()` called after `stop()` returns normally and its error callback runs later on the handler executor, which the sentence "nothing calls into this Client after stop() returns" (`client.hpp:411`) does not allow. |
| M3-R2 | remark | [read-only] | `src/transport/streamable_http_client_transport.cpp:576-586` | On a manual runtime `terminateSession()` calls `runtime_->poll()` from inside `stop()`: other ready handlers run nested on the stack of a handler that called `stop()`, and a `stop()` on a thread other than the driving one polls concurrently with it (the pattern round 12 removed from the router, R12-4). |
| M3-R3 | remark | [read-only] | `include/mcp/transport/transport.hpp` (asyncSend comment), `src/lifecycle/session.cpp` `handleInitializeResponse(response, onInitializedSent)` | The header says the SDK calls `asyncSend()` "on the thread of the caller that sends, or on `Runtime::handlerExecutor()`, never on an I/O thread"; the SDK also calls it on the blocking executor (deferred sends, retries) and on the thread that delivered the `initialize` answer (an I/O thread for the SDK's own transports; a user transport that delivers on `ioExecutor()` gets its blocking `send()` there). |
| M3-R4 | remark | [read-only] | `src/transport/http/client.cpp:603-612`, `src/jsonrpc/router.cpp:1277-1321` | With a `Client`, the live SSE read chain drains a stream at I/O speed into the router's ordered callback queue (an unbounded `std::deque`); a slow notification handler therefore grows memory without the bound that CM-P-105 shows for `HttpClientRuntime` alone. |
| M3-R5 | remark | [read-only] | `src/client/client_dispatch.cpp:1303-1374,1465-1474` | When `asyncSend()` keeps its completion, throws, and completes it later with an authorization failure, `finishOutboundSend()` runs twice and records an `authorizationFailures_` entry for a request that has already ended; nothing takes it. |
| M3-R6 | remark | [read-only] | `src/lifecycle/session.cpp` `publishNegotiatedParameters` | `negotiatedHistory_` keeps every negotiated value for the life of the session: a long-lived client that re-initializes after each HTTP 404 grows it without bound. |

## M3-1: a request handler admitted before `stop()` starts after `stop()` returned

**Code.** `Client::Core::handleMessage()` (`client_dispatch.cpp:1140-1170`) admits a peer request with
`router_.dispatchInbound()`, which registers it and posts `startInbound()` to the handler executor without holding a
frame or lease (`router.cpp:738-747`). `startInbound()` (`router.cpp:1871-1895`) refuses only when the router is
`closed_`. `Client::Core::stop()` (`client_core.cpp:587-613`) stops the transport, aborts outbound requests, joins
`scope_` and calls `router_.waitForActiveCallbacks()`, but never closes the router or calls
`abortAllInboundRequests()`; only `destroy()` (`client_core.cpp:615-626`) calls `router_.stop()`. `quiesce()` waits for
frames, and a posted `startInbound()` that has not run holds none, so `stop()` returns and the handler starts later.
`Server::stop()` does call `abortAllInboundRequests()` (plan Appendix D row G-33), and the plan's invariant 4
(`plan-concurrency-model.md:308`) and rule 6.5 step 2 ("every inbound request is answered or dropped") require it.
The header promise it breaks: `client.hpp:409-411` "... waits for the request handlers ... that run or are due, so
nothing calls into this Client after stop() returns". CM-N-065 does not catch it: it only triggers messages after
`stop()`, which `scope_` refuses.

**Reproducers.** `S/m3_spotcheck.cpp`, tags `[m3-a5-manual]` (manual runtime: `handleMessage(request)`, `stop()`,
then `poll()`), `[m3-a5-threaded]` (one handler thread kept busy 300 ms by other work on the same runtime, as on a
shared runtime; then `handleMessage(request)`, `stop()`), `[m3-a5-uaf]` (manual runtime; the handler uses a heap
object that the application deletes after `stop()` returned).

**Command.** `python3 S/run_m3.py --runs 3 "[m3-a5-manual]" "[m3-a5-threaded]" "[m3-a5-uaf]"`

**Observed.**

| Build | `[m3-a5-manual]` | `[m3-a5-threaded]` | `[m3-a5-uaf]` |
|---|---|---|---|
| Release | 3/3 fail: `handler ran before stop()=0, after stop() returned=1 (poll ran 1 handlers)` | 3/3 fail: `stop() took 0 ms; handler ran=1 before stop()=0 after stop() returned=1` | 3/3 process killed (rc −9 / 137) inside `poll()`, before the OBSERVED line |
| ASan+UBSan | 3/3 fail, same line | 3/3 fail, same line | 3/3 `AddressSanitizer: heap-use-after-free ... READ of size 4` in the handler, called from `Router::Core::startInbound` (`router.cpp:1895`) ← `Runtime::poll()`; freed by the test after `stop()` returned |
| TSan | 3/3 fail, same line | 3/3 fail, same line | 3/3 pass: `poll ran 1 handlers after stop() and delete` (TSan does not detect use-after-free) |

No sanitizer report other than the use-after-free above.

**Consequence.** A request handler of the application starts after `Client::stop()` returned. Reproduced on a manual
and a threaded runtime with a user transport; the path is in the client core, so the stdio and HTTP transports take
it too (code reading). With the shared runtime only a busy handler executor is needed. Applications that free handler state
after `stop()` (the documented contract, and the pattern of `tests/concurrency/destructor_safety_test.cpp`) read
freed memory. The request is also neither answered nor dropped by `stop()` (invariant 4).

## M3-2: the error reporter runs on the runtime's I/O thread

**Code.** The stdio client delivers on `deliverStrand`, a strand over `runtime.ioExecutor()`
(`stdio_client_transport.cpp:77`); `deliverLine()` reports a parse error and `deliverEnd()` a read failure to
`callbacks.errorReporter` there (`:113-162`). The comment on `readChild()` (`:164-165`) counts the error reporter as
application code ("It calls nothing of the application, the error reporter included"), and then hands the report
to an I/O thread. The same holds by code reading for the HTTP path: `connectHttpTransport()`'s inbound handler
reports on the I/O thread (`client_core.cpp:441-456`), the transport's listen loop reports on it
(`streamable_http_client_transport.cpp:474`), and `onOutboundSendCompleted()` reports a late notification/response
send failure on the thread that completes the HTTP send (`client_dispatch.cpp:1373`). Public statements:
`runtime_options.hpp:18-19` "SDK code never runs user callbacks on these threads"; plan rule M4. (`error_reporter.hpp:77`
says "may be invoked from any thread"; the two public headers disagree and the code follows the second.)

**Reproducers.** `[m3-a2-reporter-io]`: runtime with one thread per executor, stdio child
`/bin/sh -c 'echo not-json; exec sleep 2'`, reporter records its thread. `[m3-a6-reporter-stop-io]`: child
`trap '' TERM; echo not-json; exec sleep 30`, the reporter calls `client->stop()`; the test posts a task to
`ioExecutor()` 200 ms later and measures its delay.

**Command.** `python3 S/run_m3.py --runs 3 "[m3-a2-reporter-io]" "[m3-a6-reporter-stop-io]"`

**Observed.**

| Build | `[m3-a2-reporter-io]` | `[m3-a6-reporter-stop-io]` |
|---|---|---|
| Release | 3/3: `error reporter component=SubprocessStdioClientTransport::parseMessage called on the I/O thread` | 3/3: `reporter on I/O thread=1; stop() inside it returned=1 after 3025 ms; work posted to the I/O executor meanwhile waited 2830 ms` (3015/2819, 3026/2833) |
| ASan+UBSan | 3/3, same line | 3/3: 3023/2828, 3019/2823, 3027/2827 ms |
| TSan | 3/3, same line | 2/3: 3008/2813, 3008/2813 ms; run 3: `stop() ... after 0 ms; ... waited 0 ms` (not analysed further) |

**Consequence.** Application code runs on an I/O thread. A reporter that blocks, or that calls `stop()` (one of the
teardown origins the plan requires), stalls every exchange, timer and delivery of every client and server on that
runtime for as long as it runs: here the subprocess shutdown sequence (1.5 s + 1.5 s + kill).

## M3-3: `selectedProtocolVersion()` returns a view that dies with the session

**Code.** `client_protocol_mode.cpp:263-276`: in stateless mode the view refers to the SDK's static version text;
otherwise it returns `session_->negotiatedProtocolVersion()`, a view into `NegotiatedParameters::protocolVersion_`
(`session.cpp:425-427`) stored in the session's `negotiatedHistory_`, destroyed with the session. Statements:
`client.hpp:223-225` "The view stays valid for the life of the process."; `CHANGELOG.md:104-105`
"`Client::selectedProtocolVersion()` returns a view that stays valid for the life of the process."

**Reproducer.** `[m3-a7-selected-version-view]`: legacy client, peer answers `initialize` inside `send()`; take the
view, drop the client (the session dies with it), read the view.

**Command.** `python3 S/run_m3.py --runs 3 "[m3-a7-selected-version-view]"`

**Observed.** ASan+UBSan 3/3: `heap-use-after-free ... READ of size 10`, freed in `Session::~Session()` ←
`Client::Core::~Core()`, allocated in `Session::publishNegotiatedParameters` (`session.cpp:483`). Release 3/3: the view
reads back as `''`. TSan 3/3: reads `'2025-11-25'` from freed memory (not detected).

**Consequence.** Code that relies on the documented lifetime reads freed memory after the client is gone. Either the
legacy branch returns the static text too (as the stateless branch does) or the two statements say "while the
session lives".

## M3-4: work deferred after `Runtime::shutdown()` waits for `stop()`

**Code.** `defer()` (`client_dispatch.cpp:390-423`) queues the work in `deferred_` and posts `runDeferred()` to the
blocking executor; only a post that throws makes it run at once ("Not posted: the work runs here rather than wait for
stop()"). After `Runtime::shutdown()` a post does not throw: `OwnedExecutor::execute()` returns without queueing
(`runtime.cpp:305-319`). The work then stays in `deferred_` until `stop()` runs it with `kStopped`. Path reproduced:
a request issued while the probe runs is a probe waiter; when the probe ends, `startOrDeferRequest()` defers its
send (`:520-558`). Also affected by code reading: `askAgainLater()`, the discover and modern-version retries
(`SendOn::kBlockingExecutor`), the listen timeout.

**Reproducer.** `[m3-a1-defer-after-shutdown]`: stateless client over a user transport that holds `asyncSend()`
completions; `start()` on a second thread sends the probe; the test issues `sendRequest("test/x")`, calls
`runtime->shutdown()`, completes the probe's send and delivers the `server/discover` answer with `handleMessage()`.

**Command.** `python3 S/run_m3.py --runs 3 "[m3-a1-defer-after-shutdown]"`

**Observed.** Release, ASan+UBSan and TSan 3/3 each:
`probe resolved stateless=1; request future ready within 3 s after the probe answer=0; ready after stop()=1 (Failed to send outbound request.)`.

**Consequence.** A caller blocked in `sendRequest(...).get()` (or waiting for a `sendRequestAsync` callback) never
returns unless another thread calls `stop()`, although the router would refuse the same request at once
(`isRuntimeGone()`). Note for the owner: R12-11 accepted for the router that "a timeout admitted before
`Runtime::shutdown()` completes at `stop()`"; here the answer did arrive and the client's own fallback intends to run
the work in place, so I count it as a hang.

## M3-5: application hooks run under `legacyMutex` (legacy HTTP+SSE fallback)

**Code.** `SendOperation::sendLegacy()` (`client.cpp:2148-2165`) takes `impl->legacyMutex` and, while holding it,
calls `beginLegacyFallback()` and `Impl::sendLegacy()` → `waitForLegacyResponse()`. Each exchange there goes
through `executeBlocking()` → `runBlocking()` (`:914-947`), whose `CallerDriver` runs the handed-over user steps on
the waiting thread, i.e. the thread that holds the lock: the token provider (`authorizeAndExecute`,
`reauthorizeAndExecute`, `:1855-1921`), a `RequestExecutor` of the application (`callBlockingExecutor`, `:1964-1989`,
which with `serializeExecutorCalls` also takes `requestExecutorMutex`), and `waitBeforeReconnect`
(`waitForReconnect`, `:974-1000`). The
lock is held across network exchanges and retry delays. For runtime-driven sends the strand of `userOneAtATime`
already serializes legacy sends, so the lock's extra effect is to park a blocking-executor thread, or the caller of
the synchronous `StreamableHttpClient` API, on an SDK lock while application code of another send runs.

**Not reproduced** (a legacy HTTP+SSE peer was out of the time budget); code reading only.

**Consequence.** Plan rule M4 ("never under an SDK lock") does not hold on the legacy path. Waiting for another
legacy send from a hook deadlocks with the strand alone; what the lock adds is that a synchronous caller, or a
blocking-executor thread of a strand item, waits on an SDK lock while a hook of another send runs, so a hook that
needs a blocking-executor thread (one of `blockingThreads`) can deadlock with those parked threads. The allow-list
record (`client.cpp` mutex: "held on the thread that sends it") does not mention the hooks.

## Record checks

### (1) `tools/checks/concurrency_allowlist.json`

`python3 tools/checks/check_concurrency_policy.py` exits 0; `--list` output saved as `S/policy-list.txt`.

| Entry | Code shows | Verdict |
|---|---|---|
| `client_core.cpp` this_capture 1 | `:690`, immediate predicate | matches |
| `client_core.hpp` mutex 1 | `mutex_` (`:419`); timers are armed/cancelled under it, nothing else | matches |
| `client_dispatch.cpp` this_capture 1 | `:310`, MRTR id source used inside `runModernRound` | matches |
| `client_internal.hpp` mutex 1 | `SendAuthContextCapture` | matches |
| `client_operations.cpp` this_capture 2 | `:184`, `:221` | matches |
| `client_protocol_mode.cpp` future_wait 2 | `:562` `discover()`, `:808` `awaitProtocolMode()`; both on the caller's thread; `awaitProtocolMode()` is also reached from `start()`, `sendNotification()`, `listen()`, `dispatchSubscriptionListen()` | matches; the record could name those callers |
| `client_subscriptions.cpp` future_wait 2 | `:690`, `:696` in `listen()`, caller's thread | matches |
| `stdio_client_transport.cpp` mutex 2 | `writeMutex` (`:98`), `mutex_` (`:548`); neither held for a write or a call out | matches |
| `src/runtime/reader_thread.hpp` thread 1 | `thread_` of `ReaderThread`, created and joined by the transport's `Run`, not by the `Runtime` | content matches; see remark W4 |
| `transport/http/client.cpp` mutex 3 | listen/live-stream mutex; `requestExecutorMutex` (held while the application's executor runs); `legacyMutex` (held across exchanges and application hooks) | does not say that hooks run under `legacyMutex` (M3-5) |
| `http_client_runtime.cpp` mutex 1 | `:301` | not verified beyond the declaration |
| `waiting_caller.hpp` mutex 1, condition_variable 1 | `wait()` runs handed-over work outside the lock (`:64-71`) | matches |
| `stdio.cpp` mutex 1 | `StderrTail::mutex_`; `drain()` holds it across up to 16 non-blocking `read()` calls | matches ("leaf") |
| `stdio.cpp` thread 2, this_capture 1 | Windows stderr reader of `StdioSubprocess` | cites DEV-1, which is about the stdio server's uninterruptible stdin read (pre-registered, not invoked); wrong reference |
| `streamable_http_client_transport.cpp` mutex 1 | `mutex_` (`:607`) guards `run_`/`lastRun_` | matches |
| `src/lifecycle/` | no entry; `session.cpp:568` matches `promise` (compatibility placeholder) | nothing to record |

Blocking waits the `future_wait` pattern misses in these files, and on which thread:

- `client_core.cpp:604` `stopWork_.join()`, `:611` `scope_.join()`, `:612` `router_.waitForActiveCallbacks()` —
  the thread that calls `stop()`/`~Client`, which may be a handler, the blocking executor or (M3-2) an I/O thread.
- `stdio_client_transport.cpp:446` `WaitingCaller::wait()` in `send()` — caller's thread; `:299`
  `waitWritable()` (poll) — blocking executor (write strand); `:533` `writes.join()`, `:535`
  `subprocess.shutdown()` (up to 1.5 s + 1.5 s + 0.5 s of exit polling and sleeps), `:538` reader `join()`, `:541`
  `deliveries.join()` — the thread that stops the transport (the `stop()` caller; an I/O thread in M3-2).
- `streamable_http_client_transport.cpp:174` `deliveries.join()`, `:175` `waitForHookCalls()`, `:574`
  `pending.join(sessionTerminationTimeout)`, `:579-583` `poll()` loop with `sleep_for(1 ms)` on a manual runtime —
  `stop()` caller; `:216` `client_.send()` (`WaitingCaller`) — caller of `send()`.
- `transport/http/client.cpp:923` `runBlocking()` → `WaitingCaller::wait()` — caller of the synchronous API, and a
  blocking-executor thread inside the legacy fallback (under `legacyMutex`); `:511` `cancellation->waitFor(delay)`
  and the default `readLive` loop `live->read(kLiveStreamReadWait)` — `CallerDriver`, caller's thread; `:995`
  `cancellation->waitFor()`, `:998` `sleep_for()` in `waitForReconnect()` — caller's thread or blocking executor
  (legacy path under `legacyMutex`); `:2999` `hookCalls.join()` — `stop()` caller; acquisitions of
  `requestExecutorMutex`/`legacyMutex` — blocking executor or caller.
- `stdio.cpp:748` `waitReadable(..., -1)` — reader thread; `:685`, `:688`, `:627` exit polling and `sleep_for` in
  `waitForExit()`, `:1013` `process.wait()` — caller of `waitForExit()`/`shutdown()`; `:735` `waitWritable()` in
  `writeLine()` — caller of the public `StdioSubprocess::writeLine()`; `:557` Windows `stderrReader.join()`.
- `reader_thread.cpp:45` `thread_.join()` — the thread that stops the transport.
- `client_operations.cpp:594` `sleep_for(interval)` in `waitForTask()` — caller's thread (tasks; out of scope).

### (2) New tests: do five of them assert what their titles say?

- **CM-P-064** "a request issued during the discover probe is sent once, after it": asserts no `tools/list` on the
  wire while the probe is open (`sentDuringProbe == 0`) and the exact method order `server/discover, tools/list`.
  Sending early or twice fails the CHECKs. Asserts its title.
- **CM-N-065** "stop from each callback kind throws nothing and no callback starts afterwards": `late == 0` only
  covers messages delivered *after* `stop()`, which `scope_` refuses. A request admitted before `stop()` and
  started after it (M3-1) passes this test. The title says more than the test checks.
- **CM-P-104** "stop returns within the session termination timeout when the peer never answers the DELETE":
  `requireReturnsWithin(kTermination + kBound)` fails an unbounded `stop()`, and `took >= kTermination` fails a
  `stop()` that does not give the server its time; the second section fails a `stop()` that waits after the answer.
  Asserts its title.
- **CM-N-233** "the reader thread never runs a handler": with one handler thread, it checks that the notification
  handler, the request handler and the response callback ran on that thread; a handler run on the reader or an I/O
  thread fails. It does not cover the error reporter (M3-2). Asserts its title for handlers.
- **CM-P-061** "1000 outstanding sendRequestAsync requests use no thread per request": it checks that all 1000 are
  on the wire when the loop returns, ordered callbacks, and one error callback each after `stop()`, on a runtime of
  three threads. A design that started a thread per request after sending inline would pass; no thread count is
  taken (CM-P-069 and CM-N-073 count threads, but for idle clients). Partially asserts its title.
- (Also read) **CM-P-105** "a live SSE stream with a slow consumer stays within the buffer limit" exercises
  `HttpClientRuntime` with a consumer that reads nothing; it says nothing about a `Client`, whose read chain
  drains into the router's queue (M3-R4).

### (3) `CHANGELOG.md`, Unreleased: client, HTTP client, stdio entries

- "`Client::selectedProtocolVersion()` returns a view that stays valid for the life of the process" (`:104-105`):
  false in legacy mode (M3-3).
- "`Client::stop()` ... each call returns when the client has stopped" and the `client.hpp` stop contract: a
  request admitted before `stop()` still runs after it (M3-1).
- "Stdio client transport: the thread that reads the child's output hands every message to the runtime's I/O
  executor and runs nothing else" (`:188-189`): true for the reader thread; the I/O executor it hands to then runs
  the application's error reporter (M3-2).
- "A `Client` owns no thread": a client connected with `connectStdio()` owns, through its transport, the reader
  thread; the stdio entry states that thread, so this is wording (W4).
- "`serializeExecutorCalls` concerns a `RequestExecutor` of the application only": matches; the mutex D9 meant to
  replace is still taken around the executor call (W5).
- The HTTP `stop()` bound, listen-loop restart, 404 handling, `asyncSend()` default, `sendRequestAsync` stop
  callback and stdio SIGPIPE / inherited-pipe / stderr-tail entries: consistent with the code I read; not reproduced.

## Remarks on wording

- W1 (`client.hpp:409-420`): "nothing calls into this Client after stop() returns" also excludes the error callback
  of a `sendRequestAsync()` issued after `stop()` (M3-R1, `[m3-a4-async-after-stop]`, 3/3 on each build:
  `sendRequestAsync after stop threw=none; callback ran after stop() returned=1`). Either refuse the call or say
  that calls made after `stop()` are answered with an error on the handler executor.
- W2 (`transport.hpp`, `asyncSend`): see M3-R3; "never on an I/O thread" is only true for transports that do not
  deliver on the runtime's I/O executor.
- W3 (`runtime_options.hpp:18-19` vs `error_reporter.hpp:77`): the two headers contradict each other (M3-2).
- W4 (plan 6.8, M1; CHANGELOG "A Client owns no thread"): the stdio reader thread is created by
  `runtime::detail::ReaderThread`, owned and joined by the transport, not provided by the `Runtime`
  (`spawnReader(body, interrupt)` of 6.8). On POSIX the descriptors are non-blocking and `poll()`-driven, so the
  record's "no asynchronous read exists on every platform" is a Windows reason.
- W5 (D9): "an ordered queue on the blocking executor instead of a mutex held by callers" — the queue exists
  (`RuntimeDriver::userOneAtATime`), and `requestExecutorMutex` is still held around the application's executor.
- W6: the allow-list cites DEV-1 for the Windows stderr reader of `StdioSubprocess`; DEV-1 describes the stdio
  server's stdin read.

## What I did not look at

- `src/transport/http/http_client_runtime.cpp` (asyncExecute, cancellation per phase, the live read) beyond its
  allow-list entry; HTTP exchange cancellation in each phase, `closeRequestStream` races, the 401 retry and
  `serializeExecutorCalls` were read in `client.cpp` only in the parts quoted above and not reproduced; no
  HTTP reproducer was written (no HTTP origin of `stop()`: token provider, `waitBeforeReconnect`, `RequestExecutor`).
- `src/client/client_inbound_handlers.cpp` (roots, sampling, elicitation, tasks answers), `client_operations.cpp`,
  MRTR rounds, `listenTasks()`; the teardown matrix and its 262 cells.
- `Runtime::adopt()`; Windows code paths of `stdio.cpp`; `posix_io.cpp` internals; partial writes and a child that
  closes only one pipe (read, not reproduced); `StdioSubprocess` move under concurrent use.
- The router beyond `sendRequestInline`, `queueCallback`/`queueNotification` and the inbound paths M3-1 needed.
- Linux/GCC lanes (`build/linux-ci`, `build/cm-authoff`) were not run.
