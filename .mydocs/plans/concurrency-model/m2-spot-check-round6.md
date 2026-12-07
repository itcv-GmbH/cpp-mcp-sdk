Verdict: MISMATCH

Independent zero-trust Gate M2 (`RT + RTR`) Round-6 spot-check of `/Users/ben/Development/ordis/mcp/.worktrees/rt` (`branch rt/work`, `HEAD = b04496f8e1056219a1e46a5c187348a9c7359c65`, code commit `4fa625ec6593bb525de3917c508a8341fe43c3a1` / fix commit `dbcd41dbbef5be8ce160e712d401a60c1f1f207b`, stacked on `fix/concurrency-h0` at `3ffb0eb`) and [evidence-m2-4fa625e/](file:///Users/ben/Development/ordis/mcp/.docs/requirements/concurrency-audit-2026-12-06/evidence-m2-4fa625e/) against [plan-concurrency-model.md](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/.mydocs/plans/plan-concurrency-model.md) (Appendix F) and [m2-spot-check-round5.md](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/.mydocs/plans/concurrency-model/m2-spot-check-round5.md), respecting the owner-approved **Option 1** contract.

All deterministic checks (`7/7`), Python tooling unit tests (`264/264`), `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `72/72` Round-3 adversarial runs, `9/9` Round-4 verification runs, `30/30` Round-5 adversarial runs, **R5-1** (`OwnedExecutor::execute()`), and full `evidence-m2-4fa625e/` parity with Appendix F.3 pass cleanly. However, fresh unlisted Round-6 adversarial stress testing targeting `dbcd41dbbe` exposed **2 executed blocking Option-1 product defects** (**R6-1** deterministic 10/10 callback-strand overlap + TSan data race across `shutdown()` + `stop()`; **R6-2** deterministic ASan `stack-use-after-scope` + hung `std::future` from `Completion<Response>` trapped on `protocolStrand_` in pure public `Router` API) plus **1 executed non-blocking defect** (**R6-3** incomplete R5-3 `ErrorReporter` propagation on post-shutdown threaded `Router::sendRequest(callback)`).

---

## 1. Executed Findings (Fresh Round-6 Adversarial Suite)

All reproducers use pure public `Runtime` / `Router` APIs (zero user strands, zero user timers, zero `shared_ptr<Router>` cycles) — none are Option-2 caller preconditions.

### Blocking Defects

1. **R6-1 (`CM-06` / [router.hpp:42](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/include/mcp/jsonrpc/router.hpp#L42) — regression/gap in `dbcd41dbbe`'s inline shutdown drain): Deterministic concurrent execution of `callbackStrand_`-confined callbacks + TSan data race** ([router.cpp:1115-1119](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1115-L1119), [:1392-1403](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1392-L1403), [:1546-1549](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1546-L1549))
   - **Root cause**:
     - **(a)** In `sendRequestCallback()` (`:1115-1119`), once `runtime_->isShutdown()` becomes `true` (which `Runtime::shutdown()` sets before `joinAll()` finishes active handler workers), `deliver()` runs directly on the `Router::stop()` thread without waiting for `responseCallbackPumpScope_` or `scope_`, overlapping any `ResponseCallback` still running on `callbackStrand_`.
     - **(b)** In `Core::stop()` (`:1546-1548`), `drainCallbackStrand()` -> `drainPendingResponseCallbacksInline()` runs **before** `scope_.join()`, and `drainPendingResponseCallbacksInline()` only joins `responseCallbackPumpScope_` (not `scope_`, which tracks `onProgress`). As a result, a queued final `ResponseCallback` for `req1` executes on the `stop()` thread **concurrently with `onProgress` for the same `req1`** still running on `callbackStrand_` (and completes before `onProgress` finishes).
   - **Executed reproducers** ([adversarial_r6.cpp](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/adversarial_r6.cpp)):
     - `[r6-1b1-cb-overlap-shutdown]` (`:286-367`): **FAIL** — Release **`overlapRounds=10/10`** (`rc=42`), ASan+UBSan **`overlapRounds=10/10`** (`rc=42`), TSan **`WARNING: ThreadSanitizer: data race` (`rc=66`)** ([diag_tsan_r6-1b1-cb-overlap-shutdown.log](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/diag_tsan_r6-1b1-cb-overlap-shutdown.log), `router.cpp:1117` racing handler worker `router.cpp:1380`).
     - `[r6-1b2-progress-cb-overlap]` (`:373-462`): **FAIL** — Release **`overlapRounds=10/10`** (`rc=42`), ASan+UBSan **`overlapRounds=10/10`** (`rc=42`), TSan **`WARNING: ThreadSanitizer: data race` (`rc=66`)** ([diag_tsan_r6-1b2-progress-cb-overlap.log](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/diag_tsan_r6-1b2-progress-cb-overlap.log), `router.cpp:1546 -> 1398 -> 1380` racing `onProgress` on handler worker).

2. **R6-2 (`CM-06` / Invariant 2 & Invariant 3 — `protocolStrand_` trap parallel to R5-2's `callbackStrand_` trap): Deterministic ASan `stack-use-after-scope` during `Router::~Router()` and hung `std::future` after `Router::stop()`** ([router.cpp:776-795](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L776-L795), [:1136-1161](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1136-L1161), [:364-372](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L364-L372))
   - **Root cause**: `Core::asyncSendRequestWithLease()` on `Runtime::manual()` (`:1136-1161`) and `Core::dispatchInbound()` on both threaded and manual runtimes (`:776-795`) still post lambdas owning `Completion<Response>` directly onto `protocolStrand_` without checking `runtime_->isShutdown()` and without a drainable queue. Under Option 1, `protocolStrand_` retains unexecuted ops until `Router::~Router()` -> `Core::~Core()` -> `protocolStrand_.~strand()` -> `strand_impl::~strand_impl()`. Thus `Router::stop()` returns without delivering the callback or fulfilling the `std::future`, and `Router::~Router()` later invokes the callback via `Completion::SharedState::deliverFromDestructor()` after caller stack frames have exited.
   - **Executed reproducers** ([adversarial_r6.cpp](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/adversarial_r6.cpp), [verify_r6_strand_traps.cpp](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/verify_r6_strand_traps.cpp)):
     - `[r6-6-manual-protocol-strand-trap]` Sec A (`Runtime::manual()`: `rt->shutdown()` -> `sendRequest(cb)` -> `stop()` -> leave scope -> `router.reset()`): Release & TSan **`cbAtStop=0, cbAfterDestroy=1, lateFires=1`** (`rc=42`); ASan+UBSan **`ERROR: AddressSanitizer: stack-use-after-scope` (`rc=1`)** at `Router::~Router() -> Core::~Core() -> strand_impl::~strand_impl() -> deliverFromDestructor()` ([diag_asan_ubsan_r6-6-manual-protocol-strand-trap.log](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/diag_asan_ubsan_r6-6-manual-protocol-strand-trap.log)).
     - `[r6-6b-only]` (`Runtime::manual()`: pre-poll `sendRequest(cb)` -> `rt->shutdown()` -> `stop()` -> leave scope -> `router.reset()`): Release & TSan **`cbAtStop=0, cbAfterDestroy=1, lateFires=1`** (`rc=42`); ASan+UBSan **`ERROR: AddressSanitizer: stack-use-after-scope` (`rc=1`)** ([diag_asan_r6-6b-only.log](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/diag_asan_r6-6b-only.log)).
     - `[r6-6-manual-protocol-strand-trap]` Sec C (`Runtime::manual()`: pre-poll `auto fut = sendRequest(req)` -> `rt->shutdown()` -> `stop()`): Release & TSan **`readyAtStop=0, readyAfterDestroy=1`** (`fut.get()` after `stop()` hangs until `~Router()`).
     - `[r6-6d-dispatch-inbound]` (threaded `Runtime::create()`: `rt->shutdown()` -> `dispatchInbound(comp)` -> `stop()` -> leave scope -> `router.reset()`): Release & TSan **`compAtStop=0, compAfterDestroy=1, lateFires=1`** (`rc=42`); ASan+UBSan **`ERROR: AddressSanitizer: stack-use-after-scope` (`rc=1`)** ([diag_asan_r6-6d-dispatch-inbound.log](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/diag_asan_r6-6d-dispatch-inbound.log)).

### Non-Blocking Defect

3. **R6-3 (Incomplete `R5-3` fix in `dbcd41dbbe`): Post-shutdown throwing `ResponseCallback` still silently drops `ErrorReporter` notifications on threaded runtimes** ([router.cpp:1033](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1033), [:1080](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1080), [:1895-1898](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1895-L1898))
   - **Root cause**: `deliverPostStopCallback()` (`:1033`) and `sendRequestCallback()` (`:1080`) call `snapshotErrorReporter()` with no fallback. When `runtime_->isShutdown()` is already `true` on a threaded runtime, `invokeOnProtocolStrandSync` returns an empty `ErrorReporter {}`, even though `Core::errorReporter_` is initialized once in `Core::Core` (`:356`) and only moved out in `Core::destroy()` (`:1623`, `:1636`).
   - **Executed reproducer** `[r6-3b-error-reporter-post-shutdown]` ([diag_release_r6-3b-error-reporter-post-shutdown.log](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/diag_release_r6-3b-error-reporter-post-shutdown.log)):
     - Case 1 (threaded: `stop()` -> `shutdown()` -> `sendRequest(throwingCb)`): **`cbRuns=1, reports=0`** across Release, ASan+UBSan, and TSan.
     - Case 2 (threaded: `shutdown()` -> `sendRequest(throwingCb)` -> `stop()`): **`cbRuns=1, reports=0`** across Release, ASan+UBSan, and TSan (and `cbRuns=0, reports=0` on manual due to **R6-2**).

---

## 2. Commits Audited & Round-5 Fix Verification

Inspected `git show dbcd41dbbe`, `git show 4fa625ec65` (cleanly untracks `tmp/m2-spotcheck-r5/`), and `git show b04496f8e1` (Appendix F update) in full:

| Round-5 Item | Audited Code & Tests | Verification Result | Status |
|---|---|---|---|
| **R5-1** `OwnedExecutor::execute()` fence scoping | [runtime.cpp:297-339](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/runtime/runtime.cpp#L297-L339), [runtime_test.cpp:798-845](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/tests/runtime_test.cpp#L798-L845), [completion.hpp:238](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/include/mcp/detail/completion.hpp#L238) (`wrapped` constructed before inner `{ fence }` block; `fence` always unwinds before `~wrapped`/`~dropped`) | `r5-1a` (`-1/200`), `r5-1c` (`-1/200`), `r5-1b` (`0/25` leaks), `r6-4a` (`-1/60` deadlocks, `0/60` leaks, `0` undropped across all 3 executors + nested re-entrant post during drop + `rt.reset()`), `r6-4b` (`0/30` leaks, self-destroying executor + manual `dispatch` shutdown): **PASS × 3** | **FIXED** |
| **R5-2** `pendingResponseCallbacks_` lock-free queue + `responseCallbackPumpScope_` | [router.cpp:364-372](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L364-L372), [:1028-1123](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1028-L1123), [:1350-1505](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1350-L1505), [:2619-2625](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L2619-L2625), [jsonrpc_router_model_test.cpp:844](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/tests/jsonrpc_router_model_test.cpp#L844), [:1482-1598](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/tests/jsonrpc_router_model_test.cpp#L1482-L1598) | `r5-2b`, `r5-2c`, `r5-3c`, `r6-1a` (8-thread MPMC + 64-item live FIFO, `0` missed/dupes/leaks), `r6-2` (re-entrant `stop`/`wait`/last-owner `Router`+`Runtime` drop + 100-deep post-stop chain), `r6-3a`, `r6-3c` (`0/800` stranded), `r6-5` (adopted stopped `io_context`), `r6-7`: **PASS × 3**; `r6-1b1`, `r6-1b2`, `r6-6*`: **FAIL × 3** | **PARTIAL** (introduces/leaves **R6-1** & **R6-2**) |
| **R5-3** `snapshotErrorReporter(fallback)` | [router.cpp:1080](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1080), [:1112](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1112), [:1895-1898](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/src/jsonrpc/router.cpp#L1895-L1898) | `r5-2b-reporter`: **PASS × 3**; `r6-3b`: **FAIL × 3** | **PARTIAL** (**R6-3**) |
| Round-5 report saved verbatim | [m2-spot-check-round5.md](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/.mydocs/plans/concurrency-model/m2-spot-check-round5.md) (`91` lines, committed in `dbcd41dbbe`, unedited) | Verified complete and unedited | **MATCH** |

---

## 3. Executed Checks, Test Suites & Adversarial Matrix

| Suite / Runner | Command / Scope | Result |
|---|---|---|
| Deterministic checks | `python3 tools/checks/run_checks.py` in `.worktrees/rt` | **PASS** — `7/7` (`public_header_one_type`, `namespace_layout`, `include_policy`, `version_consistency`, `git_index_hygiene`, `extension_scenarios`, `concurrency_policy`) |
| Python tooling unit tests | 8 test scripts under `.worktrees/rt/tools/` | **PASS** — `41 + 70 + 4 + 18 + 53 + 10 + 32 + 36 = 264/264` |
| 8 RT+RTR suites × 3 builds | `ctest` on `build/cm` (`1.22 s`), `build/cm-asan` (`2.22 s`), `build/cm-tsan` (`8.50 s`, `TSAN_OPTIONS=abort_on_error=0:halt_on_error=1`) | **PASS** — `24/24` (`0` ASan/UBSan/TSan warnings) |
| Existing Round-3 runners | [run_r3.py](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r3/run_r3.py) (`18 × 3`) + [run_r3_deep.py](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r3/run_r3_deep.py) (`6 × 3`) | **PASS** — `72/72` (`54/54` + `18/18`) |
| Existing Round-4 verification | [run_r4_verify.py](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r4/run_r4_verify.py) (`v1`, `v2`, `v3` × 3) | **PASS** — `9/9` (`0/10` + `0/120` leaked, `0` undropped) |
| Existing Round-5 adversarial | [adversarial_r5.cpp](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r5/adversarial_r5.cpp) (all 10 tags × 3; note `run_r5.py:12` still points to untracked `.worktrees/rt/tmp/m2-spotcheck-r5`) | **PASS** — `30/30` (`0` ASan/UBSan/TSan warnings) |
| Fresh Round-6 passing tags | `[r6-1a-mpmc-fifo]`, `[r6-2-reentrant-pump]`, `[r6-3a-post-stop-races]`, `[r6-3c-stranded-callback]`, `[r6-4a-owned-exec-drop]`, `[r6-4b-owned-exec-edge]`, `[r6-5-adopt-stopped-drain]`, `[r6-7-concurrent-inline-pump]` × 3 | **PASS** — `24/24` (`0` ASan/UBSan/TSan warnings, `0` leaks) |
| Fresh Round-6 failing tags | `[r6-1b1-cb-overlap-shutdown]`, `[r6-1b2-progress-cb-overlap]`, `[r6-3b-error-reporter-post-shutdown]`, `[r6-6-manual-protocol-strand-trap]`, `[r6-6b-only]`, `[r6-6d-dispatch-inbound]` × 3 | **FAIL** — `18/18` runs fail, proving **R6-1**, **R6-2**, and **R6-3** |

---

## 4. `evidence-m2-4fa625e/` Parity with Appendix F.3

Verified all 13 files on disk in [evidence-m2-4fa625e/](file:///Users/ben/Development/ordis/mcp/.docs/requirements/concurrency-audit-2026-12-06/evidence-m2-4fa625e/) against [plan-concurrency-model.md:1243-1259](file:///Users/ben/Development/ordis/mcp/.worktrees/rt/.mydocs/plans/plan-concurrency-model.md#L1243-L1259) (`commit == 4fa625ec6593bb525de3917c508a8341fe43c3a1`, `dirty == false`):

| Evidence File | Verified Disk Contents | Appendix F.3 Claim | Parity |
|---|---|---|---|
| `full-suite-macos-junit.xml` | `124` tests, `0` fail/err/skip, `146 s` | `124 of 124 pass (146 s)` | **MATCH** |
| `full-suite-asan-macos-junit.xml` | `124` tests, `0` fail/err/skip, `115 s` | `124 of 124 pass (115 s)` | **MATCH** |
| `full-suite-tsan-macos-junit.xml` + `.log` | `124` tests, `0` fail/err/skip, `88 s` (log `88.29 s`), `0` TSan warnings | `124 of 124 pass (88 s, 0 TSan warnings)` | **MATCH** |
| `full-suite-authoff-macos-junit.xml` | `102` tests, `0` fail/err/skip, `130 s`, includes `mcp_sdk_test_auth_oauth_client_disabled` | `102 of 102 pass (130 s)` | **MATCH** |
| `full-suite-linux-gcc14-junit.xml` | `124` tests, `0` fail/err/skip, `116 s` | `124 of 124 pass (116 s)` | **MATCH** |
| `pre-rtr-falsification.log` | All 9 activated `GAP` router scenarios fail (`7`) or `SIGSEGV` (`2`) | All 9 fail or crash before RTR | **MATCH** |
| `L1-cm-isolated-macos-4fa625ec...json` | `commit=4fa625ec...`, `dirty=false`, `186` run (`79` active pass, `101` prefix fail, `6` prefix crash), `ris.verify()` = `0` mismatches | `186 run: all 79 active pass; all 107 prefix fail (101) or crash (6); --verify exits 0` | **MATCH** |
| `L6-cm-isolated-tsan-macos-4fa625ec...json` | `commit=4fa625ec...`, `dirty=false`, `4` prefix fail (`exit_code=66`), `ris.verify()` = `0` mismatches | `4 prefix run: all 4 fail (abort_on_error=0, exit code 66)` | **MATCH** |
| `L1-cm-isolated-linux-gcc14-4fa625ec...json` | `commit=4fa625ec...`, `dirty=false`, `186` run (`79` active pass, `100` prefix fail, `5` prefix crash, `2` prefix pass: `GAP-P-314`, `GAP-P-806`) | `186 run: all 79 active pass; 105 prefix fail (100) or crash (5); 2 prefix pass (GAP-P-806, GAP-P-314)` | **MATCH** |
| `soak-tsan-rt-rtr-200x.log` | `8` suites × `200` = `1600` passed, `0` failed, `0` TSan warnings, `1656.18 s` | `8 of 8 suites × 200 = 1600 of 1600 pass (1656.2 s, 0 TSan warnings)` | **MATCH** |
| `bench-macos-4fa625ec...json` + `bench-macos.txt` | `commit=4fa625ec...`, `background_errors=0`, 8 runs (`0` failed): HTTP `ping @ 64` `5628.2 req/s` (`p50 11.272 ms`), HTTP `tools/call @ 64` `5453.3 req/s` (`p50 11.544 ms`), stdio `ping @ 64` `35670.7 req/s` (`p50 1.756 ms`), stdio `tools/call @ 64` `25986.0 req/s` (`p50 2.387 ms`), `thread_budget` worker delta `26` | Exact match on all throughput, `p50`, error, and thread-budget figures | **MATCH** |

---

## 5. Workspace Hygiene

- `git -C /Users/ben/Development/ordis/mcp/.worktrees/rt status --short` is completely empty (clean) at `HEAD = b04496f8e1056219a1e46a5c187348a9c7359c65`.
- All compiled binaries and `.o` files have been removed from [tmp/m2-spotcheck-r6/](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r6/), [tmp/m2-spotcheck-r5/](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r5/), [tmp/m2-spotcheck-r4/](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r4/), and [tmp/m2-spotcheck-r3/](file:///Users/ben/Development/ordis/mcp/tmp/m2-spotcheck-r3/); only reproducer sources/scripts and diagnostic `.log` files remain in `tmp/m2-spotcheck-r6/`.
