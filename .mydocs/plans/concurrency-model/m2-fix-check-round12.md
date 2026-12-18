Verdict: OPEN

# Gate M2 (RT + RTR): bounded check of the round-12 fixes (`501228d`)

- Reviewer: `M2FixCheckR12` (independent). Date: 2026-12-08. Worktree `.worktrees/rt`, `HEAD = 84671e8`, code under review `501228d`. Fixes reviewed: `git diff d205347 501228d -- src include tests tools CHANGELOG.md`.
- Scratch directory `S/` = `/Users/ben/Development/ordis/mcp/tmp/m2-fixcheck-r12/`. Runner `S/run_fc.py` (a copy of `tmp/m2-spotcheck-r12/run_r12.py` that writes its logs into `S/`; it compiles one source with `tmp/m2-spotcheck/run_adversarial.py:build_binary` and links it against the existing `build/cm`, `build/cm-asan`, `build/cm-tsan`; no build directory was rebuilt). Sources: `S/adversarial_r12_copy.cpp` (the round-12 source with only `kScratch` changed), `S/fixcheck_r12.cpp` (26 new tags `fc-a*`..`fc-f*`), `S/fixcheck_r12_extra.cpp` (4 tags `fc-c5`..`fc-c7`). Sanitizer options as in the assignment.
- Result: R12-1, R12-4, R12-5, R12-7, R12-8 and R12-10 are closed; R12-2, R12-6, R12-9 and R12-11 are documented where F.6 says; the case R12-3 reported is closed. The timer that replaced the blocking `get()` brings one new blocking defect (ND-1: `Runtime::poll()` never returns once enough legacy futures are pending). The records match the files.

## Findings

| ID | Result | Evidence |
|---|---|---|
| R12-1 | closed | `completeWith()` enters `activity_.tryEnter()` before it delivers (`router.cpp:1174-1185`); the `Responder` (1907-1917) and every refusal deliver through it. Rerun of the round-12 tags at `501228d` (`S/run_r12_at_501228d.log`): `r12-a9a` 9/9 `call=stop() returnedAfterMs=303.9 completionFinishedWhenItReturned=1` and `call=~Router … =1`; `r12-a9b` 9/9 `completionFinishedWhenStopReturned=1` for both refusals; control `r12-a9c` 9/9. New `[fc-a1-owned1/owned4/manual/adopted/owned-shutdown]` 45/45: a Responder on a user thread, a refused `dispatchInbound`, a refused `asyncSendRequest`, and a legacy future (the blocking thread, or the timer on the manual runtime), with `stop()` and with `~Router`; every line reads `completionFinishedWhenItReturned=1 count=1`. The new model test passes in ctest on all 3 builds |
| R12-2 | documented as stated | Stated in `router.hpp:112-114`, `router.cpp:353-355` and the F.5 known limit (plan line 1317). The code is unchanged: every call enters a frame. `r12-a1-storm-dispatchRequest` TSan runs 1 and 2: `stopMs=5001.7` / `5001.8 returnedWhileStormRunning=0`, the same 2 of 3 as in F.6. In `S/sample_tsan_a1-dispatchRequest_31672.txt` the stopping thread is in `AsyncScope::join` (`async_scope.cpp:428`) and the six storm threads are in `Router::dispatchRequest` (`router.cpp:2050`). `sendRequestCallback-knownlimit`: ASan and TSan 5224-6154 ms |
| R12-3 | closed (as reported), but see ND-1 | `get()` no longer runs on the polling thread. The manual path arms a `PendingLegacyFuture` timer (`router.cpp:553-557`, `599-628`), and `quiesce()` no longer polls (1238-1254). `r12-a6c` 9/9 `waitForActiveCallbacksBlockedUntilFutureFulfilled=0 stopOutboundRequestsBlockedUntilFutureFulfilled=0`. `r12-a6b` 9/9 `firstPollBlockedFor1sUntilFutureFulfilledByAnotherThread=0`; it fails only on `CHECK(fReady)`, because the test never polls again (the reason F.6 gives). The model test passes. With many pending futures `poll()` still does not return (ND-1) |
| R12-4 | closed | `r12-a22`: all 9 runs report `maxNestedHandlerDepth=1` for n=200, 2000 and 20000. All 18 runs of a22 and a22b report `n=20000 handlersDone=20000 maxNestedHandlerDepth=1`; a22b on TSan no longer aborts. `[fc-b3]` 9/9 `maxNesting=1`; `[fc-b2]` 9/9 `cb1AfterWait=1 ranOnWaiterThread=1`; `[fc-b1]` 9/9 `maxConcurrentCallbacks=1 callbacksAfterStopReturned=0 badRounds=0` |
| R12-5 | closed | `router.cpp:1388-1398` checks for an id in flight in every mode, and 1422 uses `emplace`. `r12-a11` 9/9 `secondSendRefusedImmediately=1 secondMsg='Duplicate outbound request id for an in-flight request.' firstCompleted=0 … responseFor1MatchedSecond=0`. `[fc-e1]` 9/9 `ids=200 badIds=0`: when 8 threads send the same id at once, 7 are refused and 1 is answered |
| R12-6 | documented as stated | `router.hpp:49-53` ("Completions then run on the calling thread too, whatever executor they are bound to") and `router.cpp:1170-1173` say so. `r12-a21` 9/9 still reports `offExecutor=3` (both refusals after shutdown, and the request admitted and then stopped after shutdown, run on the caller thread), which is what the text says. `Completion` is in `mcp::detail` |
| R12-7 | closed | The `Responder` holds the core weakly (`router.cpp:1907-1913`); the DEV-2 post holds `keepAlive = self` (559-564). The core comment (362-366), the DEV-2 row and F.5 model row 5 describe this. `[fc-d2]` 9/9 (owned1, owned4, manual, adopted): `runtimeExpiredWhileResponderKept=1 … completions=1`. `r12-a15` 9/9 `runtimeHeldWhileBlockingPostQueued=1` (the documented exception); `r12-a6a` 9/9 `runtimeHeldWhileFutureTPending=1 runtimeExpiredAfterFulfil=1`; `[fc-d4]` 9/9 `badRounds=0`. The model test passes |
| R12-8 | closed | `router.hpp:49-55`, `handler_types.hpp:72-74` and `CHANGELOG.md:79-81` now describe what `r12-a10a/b/c` (9/9 each) still show: `callbackRanOnDispatchResponseCallerBeforeItReturned=1`, `senderRanOnDispatchResponseCaller=1`, `responseCallbackRanNestedInsideRequestHandler=1`. A wording nit is in the remarks |
| R12-9 | documented as stated | [read-only] `router.cpp:346-349`, plan 6.6 (line 239) and `concurrency_allowlist.json:59` all say "only `AsyncScope`'s own lock and timeout-timer arm/cancel". The DEV-4 row no longer claims a "leaf" lock (`git diff d205347 84671e8`) |
| R12-10 | closed | The F.5 rows now say what the files show (plan 1325-1336: "build output was not saved", "status is not in the saved log", "the record has no count of failed requests"). `evidence-m2-501228d/` holds the build logs and `capture-status.log` with every exit status. `jsonrpc_router_model_test.cpp:1889` reads `CHECK(reports <= 1)`, and the "(e) R9-3" comment (2499) no longer claims a race |
| R12-11 | documented as stated | Changed as stated: `[fc-f1]` 9/9 `senderCallsForAnsweredRequest=0` and `[fc-b2]` `senderCallsAfterPoll=0` (`router.cpp:1024-1025`); `r12-a13` 9/9 `maxConcurrentHandlersOnManualRuntime=1` (2 in round 12). Unchanged as stated: `r12-a12` 9/9 and `r12-a20` 9/9 print the same lines as in round 12; [read-only] `router.cpp:727-734` (no check between admission and the handler call) and 1269-1273 (the `bad_alloc` fallback) are unchanged. The "by design" statement is only in F.6 |

## New blocking defects

### ND-1 (hang): on a manual runtime, `Runtime::poll()` never returns while enough legacy futures are pending

- **Code:** `pollLegacyFuture()` re-arms the 1 ms `steady_timer` of each pending future from inside that timer's handler (`router.cpp:611-627`). `Runtime::poll()` calls `io_context::poll()` (`runtime.cpp:920`), which also runs timers that expire while it is running. Once one pass over the pending timers takes 1 ms or more, the passes never end. `poll()` returns only after the futures are fulfilled or the router is closed. The defect comes from `3b97def`, the fix for R12-3.
- **Reproducer:** `S/fixcheck_r12_extra.cpp`, tag `[fc-c7-manual-poll-returns-with-n-pending]`. It dispatches n legacy requests whose futures stay pending, and a poller thread calls `poll()` twice. If the calls have not returned after 3 s, the main thread samples the process. It then fulfils every future.
- **Command:** `python3 S/run_fc.py --src S/fixcheck_r12_extra.cpp --prefix fcx --tagpattern fc- --runs 3 --timeout 300` (log `S/run_fc_extra_3x3.log`).
- **Observed, 3 of 3 runs on each build:**
  - Release: `poll()` returns for n ≤ 5000. For n=20000: `bothPollsReturnedWithin3s=0 phaseAt3s=0`, and the call returns 12.4-13.5 ms after the futures are fulfilled.
  - ASan+UBSan: `poll()` returns for n ≤ 1000 and is stuck for n=5000 and 20000.
  - TSan: `poll()` returns for n ≤ 100 and is stuck for n=1000, 5000 and 20000. The calls return 25-490 ms after fulfilment.
- **Thread sample:** `S/sample_release_c7-n20000_68354.txt` (15 more in `S/sample_*_c7-*.txt`). The poller thread is in `Runtime::poll() → io_context::poll() → scheduler::poll → wait_handler<Router::Core::pollLegacyFuture…> → pollLegacyFuture → deadline_timer_service::async_wait` in 693 of 693 samples. It holds no lock: it spins in SDK code.
- **Second reproducer:** `S/fixcheck_r12.cpp`, tag `[fc-c2-manual-many-pending]` (2000 pending futures, then 500). The watchdog fires after 120 s on TSan in 3 of 3 runs. In `S/sample_tsan_fc-c2_47333.txt` the main thread is in `Runtime::poll()` (`runtime.cpp:920`), in `pollLegacyFuture` timer handlers, in 810 of 810 samples. Release and ASan pass (largest `poll()` 0.7 ms and 19.4 ms).
- **Consequence:** while the futures are pending, `poll()` never hands control back to the thread that drives the manual runtime. If fulfilling them needs that thread (for example, it reads the transport between polls), the hang is permanent.

## Records

| F.6 record row | Result |
|---|---|
| macOS builds | matches. `build-macos-cm.log` is `ninja: no work to do.`; the asan, tsan and authoff logs hold only `Built target` lines, so the build at capture time compiled nothing. `capture-status.log` shows `exit=0 warning-or-error-lines=0` for all four |
| macOS Release full suite | matches: `100% tests passed out of 124`, 131.28 s |
| macOS ASan+UBSan full suite | matches: 124/124, 82.28 s |
| macOS TSan full suite | matches: 124/124, 72.07 s, 0 `WARNING: ThreadSanitizer` |
| macOS auth-off lane | matches: 103/103, 113.70 s |
| `run_checks.py` and the Python unit tests | matches. `checks.log` shows 7/7. `python-unit-tests.log` adds up to 41+70+4+0+10+32+36+53+18 = 264. Both exit 0 in `capture-status.log` |
| Pre-RTR falsification | matches: byte-identical to the `evidence-m2-d205347` copy (equal sha256) |
| macOS L1 isolated scenarios | matches. The JSON records commit `501228d` and `dirty: false`: 186 run, 79 pass, 101 fail, 6 crash. No scenario differs from the `d205347` JSON. `--verify exit=0` is on the last line of `isolated-macos.log` and in `capture-status.log` |
| macOS L6 TSan isolated scenarios | matches: 4 fail, no differences from `d205347`, `--verify exit=0` |
| L8 200× TSan soak | matches: 1600 `Passed` lines (200 per suite), `100% tests passed out of 8`, 1189.16 s, 0 TSan warnings |
| Linux incremental build | matches. `build-linux-gcc14.log` has 2 lines (it rebuilds `runtime_test.cpp.o` and links `mcp_sdk_test_runtime`). `capture-status.log` shows `exit=0 error-lines=0 warning-lines-not-deprecated=0`; the log holds no warning line at all |
| Linux full gating suite | matches: 124/124, 110.03 s |
| Linux, the two corrected tests 50× each | matches: 100 `Passed` lines, 50 for `coverage_server` and 50 for `runtime` |
| Linux L1 isolated scenarios | matches: 80 pass, 100 fail, 6 crash; `GAP-P-806: prefix scenario passed`; `--verify exit=1`; no scenario differs from `d205347` |
| L9 benchmark | matches. The JSON records commit `501228d`, 8 runs and `background_errors: 0`. req/s and p50 equal the table (102269/0.618, 57413/1.113, 5923/10.609, 5526/11.255). The first-run file shows `Can't assign requested address` on HTTP tools/call at 64 and `bench exit=1`. `capture-status.log` has `bench exit=1` and `bench (second run, alone) exit=0` |
| Reproducer table (`reproducers-3b97def/`) | matches. `run_r12.log` reads `SUMMARY: 574/603 passed`, with exactly a15 (9), a21 (9), a6b (9) and a1-storm-dispatchRequest (TSan, 2) failing. r3, r3_deep, r4, r6 and r11 all pass. r7 to r10 read 24/33, 24/36, 33/36, 6/9, 9/15 and 36/51, with the same 16 tags. My rerun at `501228d` gives the same: 574/603, the same four tags, the same runs |
| `linux-flaky-runs/` | matches. At 48f507a, `coverage_server_test.cpp:1483 REQUIRE(waitFor(… finished()))` is false, followed by `***Timeout 600.10 sec`. At 6209ba8, `runtime_test.cpp:791 CHECK(dropped == kCount)` reads `0 == 2000` and `1943 == 2000`. The 48f507a isolated run has GAP-P-312 crash and GAP-P-314 pass |

**Both test-race explanations are sound, and both fixes remove the race they describe** [read-only]:
- `BlockUntilReleased`: the handler checks its predicate under `mutex_`. When `release()` stored the flag without the mutex, a notify could land between that check and the wait. Setting the flag under the mutex closes the gap.
- The runtime tests: the `OwnedExecutor` wrapper drops work once `shutDown` is set (`runtime.cpp:305-318`). `isShutdown()` reads the same flag (901-904), and shutdown sets it before it stops the contexts (126). A blocker released after `isShutdown()` turns true therefore cannot run the queued completions, and each one is counted as dropped. The third test counts every completion once, because a refused `execute` drops the completion inline.
- All three suites pass on all three builds here (step 4).

## Remarks

- [fc-c5, 9/9] **Regression (not one of the blocking kinds).** On a manual runtime, a legacy handler that returns a `std::launch::deferred` future is never answered while the router runs: `completedWithin500msOfPolling=0 handlersRunByPoll=465`. It fails at `stop()` with "Router shutdown before request handler completed.". On an owned runtime it answers `ok`. [read-only] At `d205347`, `get()` ran the deferred function inside `poll()`.
- [fc-c1, 9/9] **Leak.** On a manual runtime, if the router stops or is destroyed while a `PendingLegacyFuture` timer is armed and the runtime is not polled again, the pending state is never freed. This holds in variants 1-3 (stop and shutdown, stop and drop, shutdown with the router open): `runtimeObjectExpired=1 pendingStateReleased=0`. [read-only] The cycle is `State → io_context → timer op → OwnedExecutor → State`. When the runtime is polled again (variants 4-5), the state is freed.
- [fc-c6/c6b, 9/9 each] When the timer lets a `std::async` future go after `stop()`, that `poll()` blocks until the task ends: `pollAfterStopMs` is 394-399 for a 400 ms task and 2494-2500 for a 2500 ms task. The sample `S/sample_release_c6b-poll-in-future-dtor.txt` shows `Runtime::poll → ~PendingLegacyFuture → ~__async_assoc_state → wait`. This is bounded by the user's task.
- F.6 says nothing about the isolated run at 6209ba8 (`linux-flaky-runs/6209ba8`), where GAP-P-312 also crashed instead of failing.
- `router.hpp:54-55`: "a handler that calls stop()… runs the queued callbacks itself" holds only on a handler thread or a manual runtime. A `dispatchRequest()` handler on a user thread of a threaded runtime waits for the handler thread instead.
- `router.hpp:130-132` ("handlers… that have not started yet do not run") does not say that `dispatchRequest()` counts its handler as started at admission. Only F.6 says so.
- `CHECK(reports <= 1)` (`jsonrpc_router_model_test.cpp:1889`) still accepts 0.
- Not verified: the Linux container runs (I checked their logs only), the 48f507a HTTP figures (6299 and 6197 req/s; no file holds them), and that the reproducer logs come from "the tree that became 3b97def".
- My own test defect: the first development run of `fc-c2` failed because the default `maxConcurrentInFlightRequests` refused 976 of the 2000 requests. The test now raises the limit.

## What I ran

- `git log`, `git status --short` and `git diff d205347 501228d -- src include tests tools CHANGELOG.md`, plus the diff of the plan's 6.6, DEV-2 and DEV-4 rows. I read `router.cpp`, `responder.cpp`, `runtime.cpp`, `async_scope.hpp`, `completion.hpp`, the new tests, `BlockUntilReleased` and the three runtime tests.
- Step 4, without building: `ctest --test-dir build/{cm,cm-asan,cm-tsan} -C Release -R '^(…8 suites…)$' --output-on-failure --parallel 4` gives `100% tests passed out of 8` on all three builds (`S/ctest-rt-rtr.log`). `--list-tests --verbosity quiet` lists all 5 new model tests in each build.
- Round-12 tags: `python3 S/run_fc.py --src S/adversarial_r12_copy.cpp --prefix r12 --runs 3`, 67 tags × 3 builds × 3 runs = 603 runs, 574 pass (`S/run_r12_at_501228d.log`).
- New tests: `python3 S/run_fc.py --src S/fixcheck_r12.cpp --prefix fc --tagpattern fc- --runs 3 --timeout 240`, 26 tags × 9 = 234 runs, 231 pass; the 3 failures are fc-c2 on TSan (ND-1) (`S/run_fc_3x3.log`). One development run on Release (prefix `fcdev`, 26 runs) found the test defect noted above.
- Extra tests: `python3 S/run_fc.py --src S/fixcheck_r12_extra.cpp --prefix fcx --tagpattern fc- --runs 3 --timeout 300`, 4 tags × 9 = 36 runs, 18 pass; the failures are fc-c5 (9, remark) and fc-c7 (9, ND-1) (`S/run_fc_extra_3x3.log`). One Release probe of fc-c7 (prefix `fcx7`).
- Evidence: Python parsing of every `ctest-*.log`, `isolated-*.log`, the L1/L6 JSONs (per scenario, against `evidence-m2-d205347`), the soak log, the bench JSON and text, `capture-status.log`, the build logs, `reproducers-3b97def/*.log` and `linux-flaky-runs/*`.
- The runner deleted every compiled binary and object file. Sources, the runner, logs and samples remain in `S/`.

?? .mydocs/plans/concurrency-model/m2-fix-check-round12.md
