Verdict: MISMATCH

# Gate M2 (RT + RTR), independent spot-check, round 12: the simplified `Router::Core`

- Reviewer: `M2SpotCheckR12` (independent, zero trust). Date: 2026-12-08.
- Worktree `/Users/ben/Development/ordis/mcp/.worktrees/rt`, branch `rt/work`, `HEAD = 26d519a`; code commit `d205347` (router core `465c559`). `26d519a` changes only the plan, so every result below applies to `d205347`.
- Scratch directory: `/Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r12/` (written `S/` below). Adversarial source `S/adversarial_r12.cpp`, runner `S/run_r12.py`. The runner builds against `build/cm`, `build/cm-asan` and `build/cm-tsan` through `tmp/m2-spotcheck/run_adversarial.py` (`build_binary`) and runs each tag N times on each build. Sanitizer options: `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`, `TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1`.

## Summary

The repository checks, the 8 RT+RTR suites on all three builds and the full gating suite pass. The reproducer table in Appendix F.5 is exact: same counts, same 16 failing tags, and each stated reason holds when I read the test. The core is much simpler than before. The rules hold on most paths: no user code or user-object destruction under `mutex_`, frame before flags, an ordered callback queue without overlap or nesting, and exactly-once completion. I found no use after free, no data race and no deadlock between two router threads.

Some claims are false, and there are executed defects:

| ID | Severity | One line |
|---|---|---|
| R12-1 | documentation or plan mismatch | `stop()` and `~Router()` return while a completion delivered through a `Responder`, or for a refused request, is still running. The core comment and the F.5 model table say that every completion is delivered inside a frame |
| R12-2 | non-blocking defect, plan mismatch | Concurrent calls that enter a frame can keep `stop()` waiting indefinitely: `dispatchRequest()`, mixed calls, `dispatchNotification()`, `sendRequest()` (future), `dispatchResponse()`. The known limit names only `sendRequest(..., callback)` |
| R12-3 | non-blocking product defect | On `Runtime::manual()`, a pending legacy `std::future` blocks `poll()`, `waitForActiveCallbacks()` and `stopOutboundRequests()` inside SDK code (`future.get()`) |
| R12-4 | non-blocking product defect (crash) | On `Runtime::manual()`, `quiesce()` polls re-entrantly. Handlers that call `waitForActiveCallbacks()` nest one level per queued handler and crash with `SIGSEGV` (stack exhaustion) |
| R12-5 | non-blocking product defect (dates from RTR, not 465c559) | After 65,536 newer ids, a legacy outbound id still in flight is accepted again. It displaces the in-flight request, which completes with "Router shutdown before response was received." |
| R12-6 | non-blocking product defect | After `Runtime::shutdown()` the router runs `Completion`s that are bound to a live executor inline on the calling thread, off that executor |
| R12-7 | documentation or plan mismatch | "Work posted to an executor carries weak references only" is false for the DEV-2 blocking post, which keeps `Core` and the `Runtime` alive |
| R12-8 | documentation mismatch | Threading of callbacks after shutdown, of the sender (late `tasks/cancel`), and nested callbacks on a handler thread differ from `router.hpp`, `handler_types.hpp` and `CHANGELOG.md` |
| R12-9 | observation (read-only) | "Leaf lock, posts nothing" is not literally true: `AsyncScope`'s mutex and Asio timer operations run under `mutex_`. No harm found |
| R12-10 | documentation or plan mismatch (minor) | Some F.5 record rows have no file behind them. Two replacement-coverage tests are weaker than described |
| R12-11 | observations | Requests stay pending until `stop()` on a stopped handler context or after shutdown; a manual runtime runs handlers concurrently when a second thread polls; read-only edge cases |

## 1. What I ran

### 1.1 Repository checks and suites (step 2)

All commands were run from the worktree. Logs are in `S/`.

| Command | Result | Log |
|---|---|---|
| `cmake --build build/{cm,cm-asan,cm-tsan} --parallel` | up to date (`ninja: no work to do` / targets built) | `S/build.log` |
| `python3 tools/checks/run_checks.py` | `Total checks: 7  Passed: 7  Failed: 0`, rc 0 | `S/run_checks.log` |
| `ctest --test-dir build/cm -C Release -R '^(mcp_sdk_test_runtime\|…\|mcp_sdk_test_detail_cancel_source)$' --output-on-failure --parallel 4` | `100% tests passed out of 8` | `S/ctest-rt-rtr-cm.log` |
| same on `build/cm-asan` | `100% tests passed out of 8` | `S/ctest-rt-rtr-cm-asan.log` |
| same on `build/cm-tsan` | `100% tests passed out of 8` (TSan exits 66 on any report, so this also means no report) | `S/ctest-rt-rtr-cm-tsan.log` |
| `ctest --test-dir build/cm -C Release -LE cm_prefix --output-on-failure --parallel 4` | `100% tests passed out of 124`, 138.60 s | `S/ctest-full-cm.log` |
| `python3 tools/checks/check_concurrency_policy.py` | `OK: concurrency policy: 272 enforced matches agree with 117 allow-list entries` | console |

### 1.2 Reproducers of rounds 3 to 11 (step 4)

Each runner builds its own binaries against the three build directories. Logs are in `S/repro/`; the runners also rewrote their `diag_*`/`ver_*`/`w2_*` logs in their own directories.

| Runner | Passed (3 builds) | Failing tags |
|---|---|---|
| `tmp/m2-spotcheck-r3/run_r3.py` | 54 / 54 | none |
| `tmp/m2-spotcheck-r3/run_r3_deep.py` | 18 / 18 | none |
| `tmp/m2-spotcheck-r4/run_r4_verify.py` | 9 / 9 | none |
| `tmp/m2-spotcheck-r6/run_r6.py` | 30 / 30 | none |
| `tmp/m2-spotcheck-r7/run_r7.py` | 24 / 33 | `r7-2a`, `r7-2b`, `r7-2c` (TIMEOUT) |
| `tmp/m2-spotcheck-r8/run_r8.py` | 24 / 36 | `r8-0a` (rc 42), `r8-1b`, `r8-1c` (rc 88 watchdog), `r8-4a` (timeout) |
| `tmp/m2-spotcheck-r9/run_r9.py` | 33 / 36 | `r9-7` (timeout) |
| `tmp/m2-spotcheck-r9/run_r9_w2.py` | 6 / 9 | `w3` (timeout) |
| `tmp/m2-spotcheck-r9/run_r9_verify.py` | 9 / 15 | `v1` (rc 88), `v5` (timeout) |
| `tmp/m2-spotcheck-r10/run_r10.py` | 36 / 51 | `r10-2a`, `r10-3a`, `r10-3b` (rc 88), `r10-5a`, `r10-5b` (rc 42) |
| `tmp/m2-spotcheck-r11/run_r11.py` | 39 / 39 | none |

This is the same as the F.5 column "Runs passed at `d205347`": 48 failing runs, 16 tags on three builds. Section 5 analyses each tag.

### 1.3 Fresh adversarial tests (step 3)

The source uses only `mcp/jsonrpc/router.hpp`, `mcp/runtime/runtime.hpp`, `mcp/detail/completion.hpp` and what they include, plus Boost.Asio `io_context` for adopted runtimes. A hang watchdog runs `/usr/bin/sample <pid> 1` before it exits. Commands:

```
python3 S/run_r12.py --runs 3                                    # all tags, 3 builds x 3 runs
python3 S/run_r12.py --runs 10 r12-a5-                           # A5 again after fixing a test bug (below)
python3 S/run_r12.py --runs 3 r12-a14 r12-a15 r12-a19 r12-a20 r12-a21 r12-a22
python3 S/run_r12.py --runs 3 r12-a22b
R12_STORM_THREADS=16 python3 S/run_r12.py --runs 3 --builds release,asan storm-dispatchRequest storm-sendRequestFuture storm-dispatchResponse storm-dispatchNotification storm-mixed
R12_STORM_THREADS=8  python3 S/run_r12.py --runs 3 --builds release storm-dispatchRequest storm-mixed storm-dispatchNotification
```

| Group (tags) | What it does | Runs | Result |
|---|---|---|---|
| A1 `r12-a1-storm-*` (9 tags) | `stop()` while 6 threads keep calling one method (or a mix). Cap 5 s, `sample` at 1.5 s | 81 | 78 pass; `dispatchRequest` on TSan 3/3 starved, see R12-2. The known-limit tag is informational |
| A1 with 16 threads (5 tags) | same, `R12_STORM_THREADS=16`, Release and ASan | 30 | 10 pass, see R12-2 |
| A1 with 8 threads (3 tags) | same, Release | 9 | 9 pass (stop ≤ 52.2 ms) |
| A2 `r12-a2-callback-order-storm-across-shutdown` | 4 producers × 250 callback requests with progress, one responder, `Runtime::shutdown()` halfway, then `stop()`: order, overlap, exactly-once, nothing after `stop()` | 9 | 9 pass (`responseCallbacksNotExactlyOnce=0 maxConcurrentCallbacks=1 callbacksAfterStopReturned=0 responseOrderMatchesDispatchOrder=1 progressAfterItsResponse=0`) |
| A3 `r12-a3-chain500-*` (5 tags) | 500-deep chain of callbacks that each send another callback request: live, manual, after `stop()`, after shutdown, with `stop()` and shutdown during the chain | 45 | 45 pass (`count=500 maxConcurrent=1 maxNestingPerThread=1 maxStackSpreadBytes=0`; mixed: `countWhenMixedStopReturned=500`) |
| A4 `r12-a4-drop-*` (13 tags) | drop the last `shared_ptr<Router>` from 13 origins (async handler, inline handler, sender, response callback, progress callback, notification handler, completion in `dispatchResponse`, timeout completion, abort completion, `stop` completion, `stopOutboundRequests` completion, `Responder` on a user thread, legacy blocking consumer) on owned, manual and adopted runtimes; `weak_ptr<Runtime>` must expire | 117 | 117 pass (39 origin/runtime pairs, `runtimeExpired=1` in all) |
| A5 `r12-a5-*` (9 tags) | 11 concurrent origins call `stop`/`stopOutboundRequests`/`waitForActiveCallbacks`/`abortAllInboundRequests`/`~Router` together (handler, notification handler, sender, completion in `dispatchResponse`, response callback, progress callback, timeout completion on the I/O thread, abort completion, plain threads, last reference dropped by main) on owned (1 and 4 handler threads), manual polled and unpolled, adopted live, handler stopped, I/O stopped, adopted after shutdown, owned after shutdown | 270 (rerun) | 270 / 270 pass. The first run had 4 failures caused by my test, see the note below |
| A6 `r12-a6a/b/c` | legacy futures never fulfilled (owned), pending on a manual runtime | 27 | a6a 9 pass; a6b, a6c 18 fail, see R12-3 |
| A7 `r12-a7-throwing-executor-{always,alternate}` | adopted handler and blocking executors that throw on post (always, every second post): inbound, outbound, callback, timeout cancel post, legacy | 18 | 18 pass (`notExactlyOnce=0 timedReady=4/4 callbackMaxConcurrent=1`) |
| A8 `r12-a8-timeout-response-stop-races` | 5 rounds × 600 requests with 1–3 ms timeouts racing responses and `stop()` | 9 | 9 pass (`notExactlyOnce=0 futuresNotReady=0 senderCallsStartedAfterStopReturned=0`) |
| A9 `r12-a9a/b/c` | `stop()`/`~Router` during a completion the router delivers via `Responder`, as a refusal, via `dispatchResponse` (control) | 27 | a9c 9 pass; a9a, a9b 18 fail, see R12-1 |
| A10 `r12-a10a/b/c` | where callbacks and the sender actually run | 27 | 27 pass (they record behaviour), see R12-8 |
| A11 `r12-a11-outbound-duplicate-after-eviction` | reuse an in-flight legacy outbound id after 65,537 newer ids | 9 | 9 fail, see R12-5 |
| A12/A13/A14/A19/A20 | handler context stopped; manual runtime polled from two threads; `abortAllInboundRequests` must not start handlers; `Runtime::shutdown()` from inside a handler or callback, then `stop()`; timed request admitted before shutdown | 45 | 45 pass (they record behaviour), see R12-11 and section 4 |
| A15 `r12-a15-legacy-post-holds-core` | DEV-2 post queued on a blocking context nobody runs | 9 | 9 fail, see R12-7 |
| A21 `r12-a21-completion-executor-bypass-after-shutdown` | `Completion` bound to a live user `io_context` | 9 | 9 fail, see R12-6 |
| A22 `r12-a22`, `r12-a22b` | manual runtime, N handlers each calling `waitForActiveCallbacks()` | 18 | a22 9 fail (crash); a22b Release and ASan 6 pass (1 GiB stack), TSan 3 aborted by TSan itself, see R12-4 |
| P1–P8 `r12-p*` | the twelve tags of F.5 rebuilt with admitted requests (section 5) | 72 | 72 pass |

**Test bug I found in my own A5 (honest record).** In the first full run, four A5 runs failed (`a5-adopted-io-stopped` ASan run 3: heap-use-after-free in `Router::abortInFlightRequest` at `router.cpp:2066`; `a5-adopted-shutdown` TSan runs 2 and 3; `a5-owned-shutdown` Release run 3). The ASan and TSan stacks show my origin threads calling `raw->...` after `main` had destroyed the `Router` (`Router::asyncSendRequest` released the last `Core` reference, then the same thread called `raw->abortInFlightRequest`). Calling a destroyed `Router` is a defect of the test, not of the router. I fixed the test: each origin thread now captures `keep = router`. After the fix A5 passed 270 of 270 runs (`S/run_r12_a5_rerun.log`). The four diagnostic logs stay in `S/` (`diag_*_r12-a5-*`) as the record.

## 2. Findings

### R12-1: `stop()` and `~Router()` do not wait for a completion delivered through a `Responder` or for a refused request

- **Severity:** documentation or plan mismatch (a claim in the contract sources is false). Consequence: a consumer whose `Completion` handler is running on a worker thread can see `stop()` and `~Router()` return before that handler has finished.
- **Claims:** `src/jsonrpc/router.cpp:349-350` ("A thread holds a frame in it while it runs user code or delivers a completion"); plan Appendix F.5, model table row 2 (plan line 1298); the replacement-coverage test name "a completion that another thread delivers is waited for by stop" (`tests/jsonrpc_router_model_test.cpp:2707`).
- **Code:** `makeInboundResponder()` delivers with no frame (`router.cpp:1844-1855`). `dispatchInbound()` has no `tryEnter()` anywhere, so its refusals (`router.cpp:702-711`) and its post-failure path (`rejectInbound`, 728) deliver outside a frame. The refusals in `asyncSendRequest()` (`router.cpp:882-890`) and the DEV-2 consumer (`546-565`) do the same.
- **Reproducer:** `S/adversarial_r12.cpp` tags `[r12-a9a-stop-vs-responder-delivered-completion]` and `[r12-a9b-stop-vs-refusal-completion]`; control `[r12-a9c-control-dispatchResponse-completion]`.
- **Command:** `python3 S/run_r12.py --runs 3 r12-a9`
- **Observed, identical on Release, ASan+UBSan and TSan (3 of 3 each):**
  - a9a: `call=stop() returnedAfterMs=0.0 completionFinishedWhenItReturned=0` and `call=~Router returnedAfterMs=0.0 completionFinishedWhenItReturned=0`. The completion sleeps 300 ms on the user thread that called `Responder::respond()`.
  - a9b: `refusal=asyncSendRequest(after stopOutboundRequests) stopReturnedAfterMs=0.0 completionFinishedWhenStopReturned=0` and `refusal=dispatchInbound(unknown method) … completionFinishedWhenStopReturned=0`.
  - control a9c: `stopReturnedAfterMs=298.8 … 303.8 completionFinishedWhenStopReturned=1`. Only the `dispatchResponse()` path is waited for.

### R12-2: concurrent calls that enter a frame can keep `stop()` waiting indefinitely; the known limit names one method only

- **Severity:** non-blocking defect and plan mismatch.
- **Code:** `quiesce()` loops on `activity_.join(1 ms)` (`router.cpp:1167-1193`). A joiner without frames returns only when `activeCount == 0` (`src/detail/async_scope.cpp:426-429`). Every refused `dispatchRequest()`, `dispatchNotification()`, `sendNotification()`, `sendRequest()` (future), `dispatchResponse()`, `emitProgress()` and `abort*()` still enters a frame before it reads the flags (`router.cpp:664`, 738, 919, 816, 944, 1068, 1030/1048). Frames that start after `stop()` began therefore count, and under a steady stream of them the count is rarely 0 when the waiter holds the scope mutex.
- **Plan:** F.5 "Known limit" (plan line 1315) names only `sendRequest(..., callback)`.
- **Reproducer:** `[r12-a1-storm-<method>]`. Six (or `R12_STORM_THREADS`) threads call the method in a loop; another thread calls `stop()`; the storm stops at 5 s.
- **Commands and observed `stopMs` / `returnedWhileStormRunning`:**
  - `python3 S/run_r12.py --runs 3 storm` (6 threads):
    - `dispatchRequest`, TSan: `stopMs=5001.1 returnedWhileStormRunning=0`, `5001.1 / 0`, `4761.8 / 1`
    - `dispatchRequest`, Release: 4.4, 11.7, 25.2 ms; ASan+UBSan: 239.8, 109.4, 39.6 ms
    - `sendRequest(callback)` (the known limit), all builds: 5119.2–6006.0 ms, `returnedWhileStormRunning=0` in 9 of 9
    - every other method ≤ 207.9 ms
  - `R12_STORM_THREADS=16 … --builds release,asan` (the machine has 16 logical CPUs):
    - `dispatchRequest`, Release `5001.2/0`, `5002.4/0`, `5002.4/0`; ASan `5000.4/0`, `5002.4/0`, `5002.4/0`
    - mixed, Release `5001.3/0`, `5000.7/0`, `5001.4/0`; ASan `5002.5/0`, `5003.5/0`, `5002.7/0`
    - `dispatchNotification`, Release 530.3, 2377.8, 4515.5 ms; ASan `6648.1/0`, `5001.7/0`, 3434.3 ms
    - `sendRequest(future)`, ASan `5001.6/0`, 1384.6, `5001.0/0`
    - `dispatchResponse`, Release 342.3, 331.8, 4976.5 ms
  - `R12_STORM_THREADS=8 … --builds release`: all ≤ 52.2 ms.
- **Where the threads are blocked:** `S/sample_tsan_a1-dispatchRequest_7948.txt` and `S/sample_release_a1-dispatchRequest_45474.txt`. The stopping thread is in `Router::stop → Router::Core::quiesce() (router.cpp:1188) → AsyncScope::join(ms) (async_scope.cpp:428) → __psynch_cvwait`; the storm threads are in `Router::dispatchRequest (router.cpp:1986)`. `stop()` returns once the storm ends, so this is starvation in SDK code, not a deadlock and not the test waiting for itself.
- **Not verified:** F.5's sentence "The strand version had the same limit". I did not build `ad57218`.

### R12-3: on `Runtime::manual()`, a pending legacy future blocks the polling thread inside the SDK

- **Severity:** non-blocking product defect. It becomes a permanent deadlock when the future is fulfilled by work that itself needs the manual runtime. There is also a documentation gap.
- **Code:** `adaptLegacyHandler()` posts `consumeLegacyFutureIntoResponder()` to `blockingExecutor()` (`router.cpp:520-537`). On a manual runtime that executor is the same `io_context` (`src/runtime/runtime.cpp:350-353`). The consumer calls `handlerFuture.get()` (`router.cpp:550`), and `quiesce()` polls the manual runtime (`router.cpp:1171-1176`).
- **Docs:** `include/mcp/runtime/runtime.hpp:22-24` forbids blocking calls on the driving thread, yet here the SDK itself blocks it. DEV-2 says "holds one blocking-executor thread"; on a manual runtime that thread is the caller of `poll()` or of the router method. `router.hpp:51-53` does not say that these methods can block on a user future. `stop()` itself does not block, because it closes the router first and the consumer checks `isClosed()` (`router.cpp:528-534`).
- **Reproducer:** `[r12-a6b-legacy-pending-manual-blocks-poll]` and `[r12-a6c-legacy-pending-manual-wait-blocks]`. Another thread fulfils the promise after 1 s.
- **Command:** `python3 S/run_r12.py --runs 3 r12-a6`
- **Observed on all three builds, 3 of 3 each:**
  - a6b: `firstPollBlockedFor1sUntilFutureFulfilledByAnotherThread=1 futureReadyAfter=1`
  - a6c: `waitForActiveCallbacksBlockedUntilFutureFulfilled=1 stopOutboundRequestsBlockedUntilFutureFulfilled=1`
  - Samples: `S/sample_release_a6c-wait-blocked_24911.txt` shows `Router::waitForActiveCallbacks() → Router::Core::quiesce() → Runtime::poll() → … → Router::Core::consumeLegacyFutureIntoResponder(...)` blocked; `S/sample_release_a6b-poll-blocked_24310.txt` shows `Runtime::poll() → … consumeLegacyFutureIntoResponder`.

### R12-4: on `Runtime::manual()`, `quiesce()` nests `poll()` once per queued handler and overflows the stack

- **Severity:** non-blocking product defect (crash) under documented use: `router.hpp:36-38` allows every method "from a handler or callback of the same router".
- **Code:** `quiesce()` calls `runtime_->poll()` (`router.cpp:1171-1176`) also when it is itself called from a handler that runs inside `poll()`. A queued handler that calls `waitForActiveCallbacks()` (or `stopOutboundRequests()`) then runs the next queued handler one level deeper.
- **Reproducer:** `[r12-a22-manual-nested-poll-recursion]` (N = 200, 2000, 20000 on the main thread) and `[r12-a22b-manual-nested-poll-large-stack]` (N = 20000 on a pthread with a 1 GiB stack).
- **Commands:** `python3 S/run_r12.py --runs 3 r12-a22` and `python3 S/run_r12.py --runs 3 r12-a22b`
- **Observed:**
  - Release 3/3: `n=200 … maxNestedHandlerDepth=200`, `n=2000 … maxNestedHandlerDepth=2000`, then at `n=20000` Catch2 reports `SIGSEGV - Segmentation violation signal` (runner rc −4)
  - ASan+UBSan 3/3: depth 200, then `SIGSEGV` at `n=2000`
  - TSan 3/3: depth 200 and 2000, `SIGSEGV` at `n=20000`
  - a22b on Release and ASan (6 of 6): `n=20000 handlersDone=20000 maxNestedHandlerDepth=20000 (1 GiB stack)`. The crash is therefore stack exhaustion. a22b on TSan aborted inside TSan (`mutex lock failed: Invalid argument`, rc −9/134); I do not interpret that run.

### R12-5: a legacy outbound id still in flight is accepted again after the seen-id set evicted it

- **Severity:** non-blocking product defect. `git show ad57218:src/jsonrpc/router.cpp` has the same logic (lines 2327-2361: seen-set check, then `inFlightRequests_[id] = state`), so it comes from the RTR bounded sets (G-30) and was not introduced by `465c559`.
- **Code:** `admitOutbound()` checks `inFlightRequests_` only for stateless contexts. For legacy sessions it checks only `seenOutboundRequestIds_` (`router.cpp:1328-1340`), which is bounded at 65,536 entries (`router.cpp:56`). `std::exchange(slot, state)` (`router.cpp:1364-1365`) then displaces the request in flight. That request's `OutboundState` is destroyed at the end of `admitOutbound()`, and its completion reports "dropped", which `makePromiseCompletion()` turns into the shutdown message (`router.cpp:625`). [read-only] The displaced request's progress-token entry is not removed if its token differs.
- **Reproducer:** `[r12-a11-outbound-duplicate-after-eviction]` (send id 1 and leave it in flight; send and answer ids 2..65538; send id 1 again).
- **Command:** `python3 S/run_r12.py --runs 3 r12-a11`
- **Observed on all three builds, 3 of 3 each:** `secondSendRefusedImmediately=0 secondMsg='<pending>' firstCompleted=1 firstMsg='Router shutdown before response was received.' responseFor1MatchedSecond=1`

### R12-6: after `Runtime::shutdown()`, executor-bound `Completion`s run off their executor

- **Severity:** non-blocking product defect. It breaks the `Completion` contract (`include/mcp/detail/completion.hpp:34`: "Delivering a value or error schedules the handler onto the bound executor"). A consumer that binds its completion to its own strand gets the handler run concurrently with that strand.
- **Code:** `completeWith()` calls `tryCompleteInline()` whenever the router's own handler executor is unavailable, whatever the completion's executor (`router.cpp:1105-1116`). `tryCompleteInline()` clears the bound executor (`completion.hpp:96-105`).
- **Reproducer:** `[r12-a21-completion-executor-bypass-after-shutdown]`. The completions are bound to a separate, running user `io_context`.
- **Command:** `python3 S/run_r12.py --runs 3 r12-a21`
- **Observed on all three builds, 3 of 3 each:** `completions=5 offExecutor=3 :: live-refused-asyncSendRequest=onBoundExecutor; live-refused-dispatchInbound=onBoundExecutor; refused-after-shutdown-asyncSendRequest=OFF-executor(caller thread); refused-after-shutdown-dispatchInbound=OFF-executor(caller thread); admitted-then-stopped-after-shutdown=OFF-executor(caller thread)`

### R12-7: the DEV-2 blocking post keeps `Core` and the `Runtime` alive

- **Severity:** documentation or plan mismatch.
- **Claims:** `router.cpp:357-358` ("Work posted to an executor owns no user object: it carries weak references … so work that never runs holds nothing back"); F.5 model table row 5 (plan line 1301).
- **Code:** the closure posted at `router.cpp:525-537` captures `resp`, a `Responder` whose delivery captures `self = shared_from_this()` (`router.cpp:1848`). It also captures the user's `std::future` and a copy of the user's `ErrorReporter`.
- **Reproducer:** `[r12-a15-legacy-post-holds-core]`. The adopted blocking `io_context` is live but run by no thread. After `stop()`, `~Router()` and the test dropping its `Runtime` reference, the test checks `weak_ptr<Runtime>`; it then destroys the blocking `io_context`.
- **Command:** `python3 S/run_r12.py --runs 3 r12-a15`
- **Observed on all three builds, 3 of 3 each:** `completionCount=1 runtimeHeldWhileBlockingPostQueued=1 runtimeExpiredOnceQueueDestroyed=1`
- **Related, as expected for DEV-2:** `[r12-a6a-legacy-never-fulfilled-owned]` 9 of 9: `stopMs=0.0…0.1 dtorMs=0.0 c1=1 … runtimeHeldWhileFutureTPending=1 runtimeExpiredAfterFulfil=1 c1AfterFulfil=1`. `stop()` returns immediately and both requests complete exactly once with "Router shutdown before request handler completed.".

### R12-8: threading documentation differs from the code

- **Severity:** documentation mismatch.
- **(a) Callbacks after shutdown.** `router.hpp:48-50` and `CHANGELOG.md` `[Unreleased]` "Changed" (lines 78-80) say that callbacks still queued after shutdown run on the thread that calls `stop()`, `stopOutboundRequests()`, `waitForActiveCallbacks()` or the destructor. In the code every enqueue drains the whole queue inline once the handler executor is unavailable (`router.cpp:1215-1219`). Callbacks therefore also run inside `dispatchResponse()`, `dispatchNotification()`, `sendRequest(..., callback)`, `abort*()` and on the I/O thread.
  - Reproducer: `[r12-a10a-postshutdown-callback-thread]`, 9 of 9: `matched=1 callbackRanOnDispatchResponseCallerBeforeItReturned=1`.
- **(b) Sender thread.** `include/mcp/jsonrpc/handler_types.hpp:70-72` lists the threads the sender runs on. `dispatchResponse()` also calls the sender inline, for the late `tasks/cancel` (`router.cpp:965-976`).
  - Reproducer: `[r12-a10b-late-task-cancel-sender-thread]`, 9 of 9: `timeoutMsg='Request timed out.' lateResponseMatched=0 tasksCancelSent=1 senderRanOnDispatchResponseCaller=1`.
- **(c) Nested callbacks.** On a live runtime, `waitForActiveCallbacks()` or `stop()` called on a handler thread drains the queue inline (`router.cpp:1184-1187`). A response callback can therefore run nested inside the request handler that called it. This is not documented.
  - Reproducer: `[r12-a10c-callback-nested-in-handler]`, 9 of 9: `responseCallbackRanNestedInsideRequestHandler=1`.
- **Command:** `python3 S/run_r12.py --runs 3 r12-a10`

### R12-9: "leaf lock, no post under `mutex_`" is not literally true

- **Severity:** observation (read-only reasoning; nothing executed fails because of it).
- **Code:**
  - `enqueueCallback()` acquires `AsyncScope`'s internal mutex (`activity_.tryAcquire()`) while it holds `mutex_` (`router.cpp:1200-1206`).
  - `armTimeoutLocked()` constructs a `steady_timer` and calls `async_wait` under `mutex_` (`router.cpp:1348-1359`, 1388-1407).
  - `cancelTimerLocked()` calls `cancel()` and `reset()` under `mutex_` (`router.cpp:1409-1423`, reached from 1531, 1549, 1557). That makes Asio queue the aborted wait handler on the scheduler. For an adopted I/O executor of a user-defined type, that executor's `query`/`prefer` run under `mutex_`.
- None of these calls back into the router, and no run showed a deadlock or race. The comment, plan 6.6, DEV-4 and the allow-list justification (`tools/checks/concurrency_allowlist.json`, router.cpp `mutex`) all say "no post".

### R12-10: precision of the records and of the replacement coverage

- **Severity:** documentation or plan mismatch (minor).
- **Records rows with no file behind them:**
  - "0 warnings, 0 errors in all four" and Linux "full build … 0 errors": `evidence-m2-d205347/` contains no build log (it holds 18 files: L1/L6 JSONs, bench JSON/txt, `checks.log`, five `ctest-*.log`, three `isolated-*.log`, `pre-rtr-falsification.log`, `python-unit-tests.log`, `soak-tsan-rt-rtr-200x.log`).
  - "`--verify` exits 0" (L1, L6) appears neither in `isolated-*.log` nor in the JSONs.
  - "0 failed requests" (L9): the JSON has only `"background_errors": 0`, and `bench-macos.txt` has no failure column.
- **Model test:**
  - Section "R7-1/R7-3", second block, asserts `CHECK(reports.load(std::memory_order_acquire) >= 0)` (`tests/jsonrpc_router_model_test.cpp:1888`), which is always true.
  - "(e) R9-3" (`:2498-2560`) starts `stop()` only after all 16 refused dispatches have completed, so contrary to its comment nothing races.

### R12-11: observations (no contract broken as written)

- **Stopped handler context.** On an adopted runtime whose handler `io_context` is stopped while I/O runs, `dispatchInbound()` and `asyncSendRequest()` are admitted, because `isRuntimeGone()` checks only I/O (`router.cpp:1101`), and they wait until `stop()`. `[r12-a12-adopted-handler-stopped-pending]` 9 of 9: `after500ms: inboundCompleted=0 outboundCompleted=0 senderCalls=0; afterStop: inbound=1 outbound=1`.
- **Timeout after shutdown.** A request with a timeout that was admitted before `Runtime::shutdown()` completes at `stop()`, not at its timeout. `[r12-a20-timeout-after-shutdown]` 9 of 9: `timeout=50ms deliveredWithin400msAfterShutdown=0 afterStop=1 message='a20-stop'`.
- **Manual runtime polled by two threads.** On `Runtime::manual()`, `waitForActiveCallbacks()` called from a second thread polls concurrently with the driving thread, so two handlers run at once. `[r12-a13-manual-concurrent-handlers]` 9 of 9: `maxConcurrentHandlersOnManualRuntime=2`.
- [read-only] On threaded runtimes, `dispatchRequest()` does not check again between `admitInbound()` and the handler call (`router.cpp:665-671`). An `abortAllInboundRequests()` in that window fails the request, and its handler still runs, which contradicts `router.hpp:118-119` for that window. Not executed: the window cannot be controlled from public API.
- [read-only] The `bad_alloc` fallback in `enqueueCallback()` runs the callback out of order and possibly concurrently with an active run (`router.cpp:1208-1213`).
- [read-only] `dispatchResponse()` does not cancel `cancelSource`. A request that is answered before its posted send runs is still handed to the sender (`router.cpp:959-962` versus 1428).

## 3. Code review of `Router::Core` (step 1), condensed

- **1a, nothing under `mutex_`.** I checked every `scoped_lock` in `router.cpp`.
  - Every local that can hold the last reference to a user object is declared before the lock, so it is destroyed after unlocking: the sender, handler and notification-handler swaps (469-474, 567-600), `stopped`/`aborted`/`swept`/`answered`/`plan`/`start`, the `displaced` state in `admitOutbound`, and `lease` in `runCallbacks`.
  - Map erasures under the lock (`popIfInFlightLocked`, `unlinkInboundLocked`, `removeInboundLocked`) drop references the caller still holds.
  - `RequestContext` evicted from `pendingTaskCancellationByRequestId_` under the lock holds plain data only (`request_context.hpp`).
  - `Completion` moves under the lock target empty members.
  - In the queue, the moved-from front is popped under the lock. The queued lambdas hold `std::function`s and responses that exceed the small buffer, so the move steals the pointer [read-only, libc++].
  - No user code, no completion delivery and no user-object destruction under the lock found. Exceptions: R12-9.
- **1b, `quiesce()` is the only wait.** It returns too early for completions that hold no frame (R12-1) and can wait without bound under storms (R12-2), on a manual runtime with a pending legacy future (R12-3), and can crash by recursion (R12-4). I found no permanent hang among owned (1 and 4 handler threads), manual polled and unpolled, adopted live, handler-stopped, I/O-stopped and shut-down runtimes, called from every origin of 1b, singly (A4, 117 runs) and together (A5, 270 runs; P3, P4). Not verified: an adopted handler executor that is not Asio-scheduler based and stops running without reporting stopped. `quiesce()` would then wait on the callback lease forever [read-only].
- **1c, frame before flags.** Verified at each start of user code: `startInbound` 1795-1806, `dispatchRequest` 664-665, `dispatchNotification` 738-745, `sendNotification` 919-926, `sendRequestFuture` 816-817, posted `sendAdmitted` 902 with `cancelSource` cancelled before `stop()` waits, `sendTimeoutCancellation` 1501-1508, `emitProgress` 1068-1075, `dispatchResponse` 944/956, `handleTimeout` 1456. Queued progress and notification callbacks check `isClosed()` when they run (773, 786). Exceptions: R12-1 and the DEV-2 consumer.
- **1d, exactly-once.** Every executed path counted each completion exactly once: A2 1000 requests × 9 runs, A7, A8 3000 × 9, P8 4920 × 9, A4, A5, A14. R12-5 delivers exactly once but with a wrong result, for a request that was neither refused nor stopped.
- **1e, lifetimes.** `weak_ptr<Runtime>` expired in all 39 A4 combinations, in all 270 A5 runs and in A19. DEV-2 holds the core while its future is pending or its post is queued (R12-7, A6a).
- **1f, callback queue.** Order, no overlap, no nesting of callbacks, and post-stop/post-shutdown chains are verified (A2, A3, P4). R12-8(c) is nesting inside a handler, not inside a callback.
- **1g, timers.** Timeout vs response vs `stop()` races are clean (A8). The timeout completion can drop the last reference (A4). After shutdown, timers never fire (A20).

## 4. Appendix F.5, claim by claim

| Claim | Verified how | Result |
|---|---|---|
| Model row 1: one mutex; no user code, completion, post or wait under it; user objects released after unlocking | review (section 3), TSan runs | holds for user code, completions and user objects; "post"/"leaf" not literal (R12-9) |
| Model row 2: one `AsyncScope`, waited on in `quiesce()` only; a frame while running user code or delivering a completion | review, A9, A6c | false for `Responder` and refusal deliveries (R12-1); on manual runtimes `quiesce()` also waits on a user future through `poll()` (R12-3) |
| Model row 3: frame first, flags second; `stop()` flags first, wait second | review (section 3, 1c), A8 `senderCallsStartedAfterStopReturned=0` | holds |
| Model row 4: one ordered queue; when the handler executor no longer runs, the waiting thread drains it | A2, A3, A10a | holds; any enqueuing thread drains it too (R12-8a) |
| Model row 5: posted work carries weak references only | review, A15 | false for the DEV-2 post (R12-7) |
| Model row 6: a refused request completes inside the call | A9b, A21 | holds (executor-less completions run inline; bound ones are posted while the runtime runs, and run off-executor after shutdown, R12-6) |
| Two threads stopping from inside a handler or callback do not wait for each other | A5 (270 runs), P3, A19 | holds |
| `router.cpp` 3263 → 2107 lines | `git show ad57218:src/jsonrpc/router.cpp \| wc -l` → 3263; HEAD `wc -l` → 2107 | holds |
| Behaviour change 1: refused `dispatchInbound`/`asyncSendRequest` complete before return | A9b | holds |
| Behaviour change 2: `abortAllInboundRequests()` no longer starts the handlers it failed | `[r12-a14-abort-inbound-handlers-not-started]` 9/9: `aborted=8 completions=8 withAbortReason=8 handlerRuns=0` (manual and adopted) | holds |
| Behaviour change 3: `stopOutboundRequests()` waits like `waitForActiveCallbacks()` | review (`router.cpp:1022-1026`), A6c | holds |
| Behaviour change 4: manual runtime admits at call time; sender and handler run in `poll()` | review; A4 manual response-callback origin answers before any poll; A5 manual unpolled | holds |
| Behaviour change 5: setters take effect after shutdown | review only (`router.cpp:469-474`, 567-579 do not consult the runtime) | holds [not executed] |
| Known limit (`sendRequest(..., callback)` keeps `stop()` waiting) | A1 known-limit tag 9/9: 5119–6006 ms, never while the storm ran | holds but incomplete (R12-2); "strand version had the same limit" not verified |
| Allow-list: 272 matches / 117 entries; one new entry `router.cpp mutex: 1` | `check_concurrency_policy.py` output; JSON has 117 entries, `router.cpp` entries `future_wait: 2` and `mutex: 1`; `ad57218` JSON has 116 entries and only `future_wait: 2` for router.cpp | holds |
| `runtime_io_access.hpp` declares three functions | file read (`isIoStopped`, `runningInHandlerThread`, `isHandlerStopped`) | holds |
| Records: Release 124/124 (152 s), ASan 124/124 (114 s), TSan 124/124 (94 s), auth-off 103/103 (139 s) | `ctest-macos-{release,asan,tsan,authoff}.log`: 124/124 151.56 s, 124/124 113.67 s, 124/124 93.91 s, 103/103 139.49 s | holds |
| Records: `run_checks.py` 7/7, 264 unit tests | `checks.log` 7/7; `python-unit-tests.log` 41+70+4+0+10+32+36+53+18 = 264 (one suite prints "Ran 0 tests", then 18 via its own runner) | holds |
| Records: pre-RTR falsification unchanged | `pre-rtr-falsification.log`: 9 scenarios fail or crash | holds |
| Records: macOS isolated 186 = 79 pass, 101 fail, 6 crash; same per scenario as `dfae204` | `isolated-macos.log` last line; per-scenario diff against `evidence-m2-dfae204/isolated-macos.log` (times stripped): 0 differences | holds; "`--verify` exits 0" not recorded (R12-10) |
| Records: L6 4 fail | `isolated-tsan-macos.log` | holds; `--verify` not recorded |
| Records: soak 1600/1600 (758 s) | `soak-tsan-rt-rtr-200x.log`: `--repeat` 200 × 8, "100% tests passed out of 8", 757.52 s | holds |
| Records: L9 benchmark numbers | `bench-macos.txt`: stdio ping 97470 req/s p50 0.663; stdio tools/call 55726, 1.157; HTTP ping 6508, 9.726; HTTP tools/call 5886, 10.778; `dfae204` file: 32804/1.857, 26764/2.330, 5479/11.472, 5241/11.959 | holds; "0 failed requests" not a recorded field (R12-10) |
| Records: Linux 124/124 (116 s); isolated 80 pass incl. `GAP-P-806`, 100 fail, 6 crash | `ctest-linux-gcc14.log` 124/124 115.54 s; `isolated-linux-gcc14.log` last lines; per-scenario diff against `dfae204`: 0 differences | holds; build "0 errors" has no log |
| Records: build "0 warnings, 0 errors in all four" | no build log in the directory | not backed by a record (R12-10) |
| Two tests outside the router (`8207b1d`, `runtime_limits` flake) | full gating suite passed once here (124/124) | flake not reproduced [not verified] |

## 5. Reproducer table (step 4)

My counts equal F.5 for all eleven runners (section 1.2). I read every failing test.

**Twelve tags, reason "the test thread blocks inside its own executor-less completion that now runs inside `dispatchInbound()`".** In each test, `dispatchInbound()` refuses the request (unregistered method, or a handler executor that throws on post, which leads to `rejectInbound`). The `Completion` has no executor and blocks on a promise or flag that the same test thread sets only after `dispatchInbound()` returns. The reason holds for every tag:

- `r7-2a` (`adversarial_r7.cpp:298-318`, `releaseComp1Fut`), `r7-2b` (392-399, `releaseComp0Fut`), `r7-2c` (488-495, `releaseCb1Fut`)
- `r8-1b` (457-472, `releaseComp1Fut`), `r8-1c` (574-590, `releaseComp1Fut`)
- `r8-4a` sub-case 1 (1205-1213: calls `stop()`, then waits on `releaseFail1Fut`). Sub-cases 2 and 3 are unreachable now; sub-case 2 would also dereference the `router` it has just reset inside the inline completion (1268, 1270), which is a test defect.
- `r9-7` (`adversarial_r9.cpp:1452-1464`, post throws, `releaseCompFut`), `w3` (`verify_r9_w2.cpp:462-475`, spins on `goErase`, which only a callback started after the test thread sets `goStop` can set), `v5` (`verify_r9.cpp:583-596`, `goErase` set by a stopper started after the call)
- `r10-2a` (`adversarial_r10.cpp:653-663`), `r10-3a` (994-1003), `r10-3b` (1070-1079), all waiting on `goBothFut`

None of them hides a router defect. The tests deadlock against themselves.

**Two tags, reason "fault injection scoped to the I/O thread".** `r10-5a` and `r10-5b` throw only when `execute()` runs on the I/O thread (`ScopedThrowingExecutor`, `adversarial_r10.cpp:80-109`). They fail only on `REQUIRE(totalThrows > 0)` (1919, 2036). Observed: `rounds=35 dispatched=1680 completed=1680 injectedThrows=0` and `rounds=25 sent=1000 completed=1000 injectedThrows=0` on all builds. The reason holds.

**Two tags that "failed before".**
- `r8-0a`: fails on `REQUIRE(sentCount.load() == 3)` (`adversarial_r8.cpp:236`) because the third `sendRequest()` on the manual runtime is never polled (`sentCount=2`). The sender runs in `poll()` as documented, so this is a script defect.
- `v1` (`verify_r9.cpp:186-189`) spins until `sentCount >= 2`, but its handler `io_context` is run by no thread and the sender runs on the handler executor. Script defect.
- I did not run `ad57218` to confirm that both failed there too.

**Replacement coverage named in F.5 (`tests/jsonrpc_router_model_test.cpp`).**
- What it covers:
  - (a) `stop()` waits for a completion delivered by `dispatchResponse()`.
  - (b) A completion and a response callback that both call `stop()`/`stopOutboundRequests()` do not wait for each other, live and after shutdown. This covers the essence of `r10-2a`, `r10-3a`, `r10-3b`.
  - "R7-1/R7-3": a second `stop()` waits for the first `stop()`'s outbound deliveries. This covers `r7-2a`/`r7-2c` on the outbound side.
- What it does not cover:
  - Deliveries for refused requests and `Responder` deliveries; they are not waited for (R12-1).
  - The inbound sweep and `sendRequest()` futures seen by a second `stop()` (`r7-2a`, `r7-2c`, `r8-4a`).
  - `waitForActiveCallbacks()` from a completion (`r8-1b`).
  - A post-stop callback request from a completion that `stop()` delivers (`r8-1c`).
  - `~Router()` inside a completion that `stop()` delivers, and `~Router()` while another `stop()` delivers (`r8-4a` sub-cases 2 and 3).
  - Handler-executor post failures from any thread racing a concurrent `stop()` storm, for both `dispatchInbound` and `asyncSendRequest` (`r9-7`, `w3`, `v5`, `r10-5a`, `r10-5b`): "(e) R9-3" is sequential (R12-10).
- I rebuilt these with admitted requests as `P1`–`P8` (`[r12-p1-…]` … `[r12-p8-…]`). All 72 runs pass on the three builds:
  - P1 `secondStopReturnedWhileFirstDelivering=0 secondStopReturnedBeforeAllDelivered=0`
  - P2 `stopReturnedBeforeItsDeliveriesFinished=0`
  - P3 `cb1StopDone=1 c2WaitDone=1`, with and without shutdown
  - P4 `c2=1 cb99=1`, four variants
  - P5 `secondStopReturnedBeforeAllDelivered=0`
  - P6 `c1=1 c2=1 routerExpired=1`, manual and owned
  - P7 `dtorReturnedWhileOtherStopDelivering=0`
  - P8 `issued=4920 completed=4920 notExactlyOnce=0 injectedThrows=285…1322`, no TSan report
  
  The defect classes the twelve tags were written for are absent from the new core. The gaps above are coverage gaps in the repository tests, not open defects, except R12-1.

## 6. The design decision

**Is "a refused request completes inside the call that made it" a sound contract for `dispatchInbound()` and `asyncSendRequest()`?** In substance yes. A refusal no longer depends on any executor being alive, it cannot be lost after shutdown, and the strand gates it replaces were the source of most earlier defects. The contract has three costs that are neither handled nor documented:

1. An executor-less `Completion` re-enters the caller on its own stack. A caller that holds its own lock across `dispatchInbound()`/`asyncSendRequest()`, or that waits for something it does only after the call returns, deadlocks against itself. The twelve old tags are exactly that pattern, and `router.hpp:87-88/94-95` does not warn about it.
2. For an executor-bound `Completion` the meaning depends on the runtime. While it runs, the completion is posted to its executor, which is right. After `Runtime::shutdown()`, it runs inline on the caller's thread, off its executor (R12-6). The router should either post to the completion's own executor, or document that binding is ignored once the router's runtime is gone.
3. Refusal deliveries sit outside the activity scope, so `stop()` does not wait for them. That is defensible for the caller's own stack, but the core comment and F.5 say otherwise (R12-1).

**Where `router.hpp` (and related headers) say something other than the code does:**
- Callbacks after shutdown also run on threads that call `dispatchResponse()` and other methods (R12-8a).
- The sender is called on the `dispatchResponse()` thread for a late `tasks/cancel` (`handler_types.hpp`, R12-8b).
- On a live runtime, `waitForActiveCallbacks()`/`stop()` on a handler thread runs queued callbacks nested in the caller (R12-8c).
- On `Runtime::manual()`, the methods that "poll it themselves" can block on a legacy user future (R12-3), can run handlers concurrently with the driving thread (R12-11), and recurse once per queued handler (R12-4).
- `stop()` "waits for active handlers, senders and callbacks". Completions delivered through a `Responder` are not waited for (R12-1). The header does not promise they are, but the core comment does.

## 7. Workspace hygiene

- **Left in `S/` (`/Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r12/`):**
  - `adversarial_r12.cpp` (source) and `run_r12.py` (runner)
  - logs: `build.log`, `run_checks.log`, `ctest-rt-rtr-cm{,-asan,-tsan}.log`, `ctest-full-cm.log`, `run_r12_full.log`, `run_r12_a5_rerun.log`, `run_r12_batch2.log`, `run_r12_a22b.log`, `run_r12_storm16.log`, `run_r12_storm8.log`
  - `repro/` with the eleven reproducer-runner logs and `summary.txt`
  - one `diag_<build>_<tag>_run<N>.log` per failing run
  - `sample_*.txt` files written by the hang and starvation probes
- **Removed:** every compiled binary and `.o`. The runner deletes them at the end; a scan of `S/` and of the `r3`–`r11` scratch directories for executables or `.o` files newer than this round's start found none. Two temporary copies of `git show` output (`router_ad57218.cpp`, `router_3ffb0eb.cpp`) were deleted.
- **Rewritten outside `S/`:** running the earlier reproducer runners rewrote their own `diag_*`, `ver_*` and `w2_*` logs inside `tmp/m2-spotcheck-r7`, `-r8`, `-r9` and `-r10`. That is how those runners work; no source there was changed.
- **SDK sources, headers, tests, CMake files, plan, changelog and evidence directory:** not edited.
- **`git -C /Users/ben/Development/ordis/mcp/.worktrees/rt status --short`:** see the last line of this report.

`git status --short` after writing this report: `?? .mydocs/plans/concurrency-model/m2-spot-check-round12.md`
