# Teardown matrix

The teardown matrix of `.mydocs/plans/plan-concurrency-model.md`, section 9.2, written
against today's public API and run on real threads. Registry: `tests/extensions/registry/cm_matrix.json`
(package `CM`, rows CM-06, CM-07, CM-08).

## Cells

A cell is `(object, pending state, stop origin, action)`. Its id is `object/state/origin/action`,
for example `router/request-in-flight/progress-callback/drop`.

| Axis | Values |
|---|---|
| object | `client-stdio`, `client-http-stateless`, `client-http-legacy`, `server-stdio`, `runner-stateful`, `runner-stateless`, `router` |
| pending state | `idle`, `request-in-flight` (silent peer), `request-in-flight-with-timeout`, `subscription-open`, `live-sse-open`, `get-listen-backoff`, `discover-probe-pending`, `deferred-token-verification-pending`, `task-running`, `task-awaiting-input`, `legacy-handler-future-pending` |
| stop origin | `external-thread`, `request-handler`, `notification-handler`, `progress-callback`, `response-callback`, `subscription-callback`, `token-provider-or-verifier`, `task-work-function`, `two-origins-at-once` |
| action | `stop` (call the object's stop), `drop` (release the last handle instead) |

7 × 11 × 9 × 2 = 1386 cells. `matrix.hpp` holds the axis constants (`cm_matrix::kStateIdle`, ...).

A pending state is what is pending besides the machinery the origin needs: `idle/request-handler`
has the stopping request in its handler and nothing else; `idle/progress-callback` has the one
outbound request whose progress callback stops.

## The three effects (plan 9.2)

Per cell, `CellProbe` records and `effectFailures()` judges:

- **(a)** every future obtained before the stop is ready, with a value or an exception, at the
  moment the stop returns (`wait_for(0)` on the stopping thread, right after it returned). A future the
  stopping frame itself owns (the response to the request whose handler stops) is checked with a
  bounded wait of `kEventualReadyBound` after that frame returned.
- **(b)** the stop or drop returns within `kStopBound` (2 s) when no user callback is running.
  A stop still running after `kHangLimit` (10 s) is a hang: the cell prints
  `CM-MATRIX-CELL <id> result=timeout ...` and ends the process with `cm_support::failAndAbandon`.
- **(c)** a counter that every user callback increments on entry does not move after the first
  judged stop returned: not while the object is given `kQuiesceWindow` (and, for an armed timeout,
  until `kQuiesceWindow` after it would have fired), and not after everything was released.

Not measured, because it does not exist yet:

- **"the scope count is zero"** (third clause of (c)): there is no scope before package RT. The
  matrix does not fake it.
- **"the runtime is drained"**: there is no runtime either. The quiesce window stands in for it. It
  is a time window, not a quiescence point: a callback that starts after the window is not seen.
- **CM-14 (manual runtime)**: the plan replays each cell N+1 times on `Runtime::manual()`; there is no
  manual runtime today, so every cell runs on real threads only.
- **Thread count before and after (CM-15)**: not recorded by the matrix yet.

When two origins stop at once, effect (a) and the fence of (c) are judged at every return
(`StopJudgement::kEachReturn`): each `stop()` promises the effects when it returns. When two origins
each release one of two handles (`two-origins-at-once` with `drop`), only the last release destroys
the object, so only the last return is judged (`StopJudgement::kLastReturn`).

Pure drop cells are judged on safety, not on effects (a) and (c) (2026-12-12, the client UAF fix).
Under safe ownership a client send thread holds a shared reference to the client, so releasing the
last handle during an in-flight send does not destroy it: the client keeps processing (callbacks
continue) and the in-flight call stays pending until settle/stop/peer. The client runner therefore
marks every `drop` cell with `CellProbe::markPureDrop`, and `effectFailures()` skips (a) and (c) for
it; the cell asserts safety instead (no crash, no leak, teardown completes within bound). Effect
(b) (the drop returns within `kStopBound`) still applies. Cancellation and callback-stop come from
`stop` or destroy, never from a pure drop.

## Cell tables

`cells_router.json`, `cells_client.json`, `cells_server.json`; each lists the objects it owns and
every cell of those objects exactly once, one cell per line:

```json
{
  "objects": ["router"],
  "cells": [
    {"id": "router/idle/external-thread/stop", "status": "pass"},
    {"id": "router/legacy-handler-future-pending/external-thread/stop", "status": "prefix", "reason": "G-33 ...", "observed": "fail (plain build): ..."},
    {"id": "router/idle/request-handler/drop", "status": "prefix", "reason": "...", "observed": "crash (address build): ...", "sanitizer": "address"},
    {"id": "router/subscription-open/external-thread/stop", "status": "na", "reason": "a bare Router has no subscriptions; ..."}
  ]
}
```

| status | meaning |
|---|---|
| `pass` | implemented and passes today in the plain, ASan and TSan builds; part of the gating run |
| `prefix` | implemented and does not pass reliably today; `observed` says fail, timeout or crash and the message; `reason` names the plan or gap row |
| `na` | the cell cannot exist for this object; `reason` required and equal to the object file's applicability text |
| `unimplemented` | not written yet; `reason` required. It counts as missing, not as a pass |

`sanitizer` (`address` or `thread`, prefix cells only) marks a defect that only that sanitizer shows
deterministically (a use-after-free that may or may not crash a plain build). Other builds do not judge
the cell. Statuses are set by hand after reading a run; no tool changes a status.

`intermittent` (prefix cells only) marks a cell whose result varies from run to run today, because a
defect of today's code decides it by timing. The text names that defect and how often the cell was seen
to fail. Such a cell is kept out of the gating run even if it passes most of the time: a gating test
that fails once in a hundred runs is worth less than none. `run_cells.py --check` accepts either result
for it, and `--write-observed` leaves its hand-written `observed` text alone. It becomes `pass` in the
package that removes the defect.

An `na` reason that names a later package (for example the router's `response-callback`, which needs
the callback overload of `sendRequest` from RTR) marks a cell that becomes applicable with that package.

## Test cases (`mcp_sdk_test_concurrency_teardown_matrix`)

| Case | Tags | Scenario |
|---|---|---|
| `teardown matrix: every cell of the plan is listed exactly once` | `[CM-N-701]` | the product of the axes equals the union of the tables; no unknown or duplicated id; every `na`/`unimplemented` has a reason; every `prefix` has an observed result; table and object files agree on `na` |
| `teardown matrix: the cells that pass today still pass` | `[CM-P-701]` | runs every `pass` cell in this process, one after the other, and requires all three effects; prints one `CM-MATRIX-CELL` line per cell |
| `teardown matrix: one cell` | `[.][cm-matrix-cell]` (hidden) | runs the cell named by `MCP_CM_MATRIX_CELL`; used by `run_cells.py` |
| `teardown matrix: no cell is left to do` | `[CM-P-702]` | requires zero `prefix` and zero `unimplemented` cells; prints one `CM-MATRIX-OPEN` line per such cell and one `CM-MATRIX-COUNT` line per object. A defect a cell shows from now on is fixed, or the cell stays `prefix` and this case fails |

## run_cells.py

```sh
python3 tests/concurrency/teardown_matrix/run_cells.py --build-dir build/cm [--status prefix|pass|all] \
    [--object router] [--cell ID] [--timeout 60] [--jobs 4] [--out FILE] [--check] [--write-observed]
```

Runs each selected implemented cell in its own process
(`MCP_CM_MATRIX_CELL=<id> <exe> "[cm-matrix-cell]"`) and classifies it:

- `pass`: exit 0 and the cell reported a pass;
- `fail`: a failed effect, a setup problem, a ThreadSanitizer or UBSan report, or the cell did not run;
- `timeout`: killed after `--timeout`, or the cell detected a hang itself (exit 86, `CM-ABANDON`);
- `crash`: a signal, a Windows exception code or an AddressSanitizer report.

`--out FILE` writes `{"commit", "lane", "started_at", "finished_at", "cells": [{"id", "result",
"duration_ms", "detail"}]}` and refuses to overwrite. The lane is `L1-cm-matrix` for a plain build,
`L6-cm-matrix-asan` / `L6-cm-matrix-tsan` for a sanitizer build (read from `MCP_SDK_SANITIZER` in
`CMakeCache.txt`). `--check` exits 1 when a `pass` cell does not pass or a `prefix` cell passes
("promote it"); a cell marked `sanitizer` is judged only in a build with that sanitizer.
`--write-observed` rewrites only the `observed` text of the prefix cells that ran, from the build that
shows the defect (a cell marked `sanitizer` from a build with that sanitizer, an unmarked cell from a
plain build), keeping the one-cell-per-line layout.

## The object-file contract

`matrix.hpp`, `matrix_test.cpp`, `run_cells.py`, `cells_router.json` and `matrix_router.cpp` belong to
the matrix owner. An object file (`matrix_client.cpp` with `cells_client.json`, `matrix_server.cpp`
with `cells_server.json`) is filled independently and touches nothing else. It must provide:

1. **Registration**, once per object it owns, at namespace scope in an anonymous namespace:
   `[[maybe_unused]] const bool kClientStdioRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectClientStdio), &applicability, &run);`
   The registered names are exactly the `objects` of its table.
2. **`applicability(const Cell &) -> std::optional<std::string>`**: pure (no threads, no I/O). Returns
   the reason when the cell cannot exist for the object, else `std::nullopt`. The table's `na` reason
   must equal this text character for character (case `[CM-N-701]` compares them); a `pass` or
   `prefix` cell must be applicable.
3. **`run(const Cell &) -> CellOutcome`**, on real threads:
   - a cell that is `na` or not written returns `cm_matrix::notImplemented(cell, reason)`;
   - `const cm_matrix::CellProbe probe(cell, stops, judgement);` with `stops` = number of stopping
     origins (2 for `two-origins-at-once`) and `judgement` as described above;
   - every user callback the object can call (request and notification handlers, progress, response
     and subscription callbacks, token providers and verifiers, task work functions, error reporters,
     senders or peers the object calls back) captures `probe.counter()` **by value** and calls
     `counter->hit("<name>")` on entry. Never capture a reference to the stack: SDK threads that are
     detached may call late;
   - set up the pending state; register every future obtained before the stop with
     `probe.expectReadyAtStop(label, future.share())`, and a future owned by the stopping frame with
     `probe.expectReadyAfterFrame(label, future)`; check the state still holds before firing, else
     `probe.setupProblem(text)`;
   - fire the origin on that origin's own thread (the SDK thread that runs the callback; for
     `external-thread` a thread the test owns): `stop()`, or release the last owning handle (the
     cell's threads may keep raw pointers, never a second owner); on the same thread, right after it
     returned, call `probe.stopReturned(origin, started)`;
   - wait for an `external-thread` stop with `cm_support::completesWithin(cm_matrix::kHangLimit, ...)`
     and for in-callback origins with `probe.waitForStops(cm_matrix::kHangLimit)`; bound every other
     wait by `kHangLimit`; on a hang call `cm_matrix::abandonHang(cell, what)` (it never returns);
   - no sleep as a mechanism: force interleavings with promises, latches and `cm_matrix::Rendezvous`;
     the only sleep is `probe.quiesceUntil(t)`, with `t` past the end of any armed timer
     (`cm_matrix::kArmedTimeout` is the timeout of `request-in-flight-with-timeout`);
   - release what was pending (latches, a silent peer that answers late; after a `stop` the late input
     may be delivered to the object: nothing may start), call `probe.quiesceUntil(...)`, release
     everything (after a `stop` also the last handle, bounded), call `probe.released()` and return
     `probe.finish()`;
   - join every thread it started and stop every peer it started; each cell is independent of the
     others (case `[CM-P-701]` runs them in one process, `run_cells.py` each in its own);
   - an object whose stop legitimately needs longer than `kStopBound` calls
     `probe.widenStopBound(bound, reason)`; the reason is printed with the cell.
4. **A header comment** saying what `stop` and `drop` mean for each object, which callback each origin
   is, and which two origins form `two-origins-at-once`.
5. **Its table**: every cell of its objects exactly once. Workflow: implement, build the target under
   the lock, run `run_cells.py --object <name> --status all` in `build/cm`, `build/cm-asan` and
   `build/cm-tsan`, set each status by hand (`pass` only when it passes in all three; otherwise
   `prefix`, with `sanitizer` when only a sanitizer shows it, and a `reason` naming the plan or gap
   row), run `run_cells.py --write-observed` from the build that shows each defect, then cases
   `[CM-N-701]` and `[CM-P-701]`, `run_cells.py --check`, and `tools/checks/check_extension_scenarios.py`.

## The router object (`matrix_router.cpp`)

- A bare `mcp::jsonrpc::Router` with default (dedicated, lazily created) pools, an outbound sender
  standing in for a silent peer, and an error reporter; all three plus every handler and progress
  callback increment the counter.
- `stop`: calls `Router::stop()`. `drop`: the last `std::shared_ptr<Router>` is released and
  `~Router` runs.
- States: `request-in-flight` sends a request the peer never answers (no timeout);
  `request-in-flight-with-timeout` arms `kArmedTimeout`; `legacy-handler-future-pending` dispatches an
  inbound request whose handler returns a future the test completes after the stop. Subscriptions,
  SSE, GET listen, discover probe, token verification and tasks do not exist on a router (`na`).
- Origins run where they run in production, on a test-owned transport thread that calls
  `dispatchRequest` / `dispatchNotification`: `request-handler` (handler of `cm/stop`),
  `notification-handler` (handler of the `cm/stop` notification), `progress-callback` (the
  `onProgress` of an outbound request, fired by a `notifications/progress`), `response-callback`
  (the callback overload of `sendRequest`, fired by `dispatchResponse`). `two-origins-at-once` is
  the external thread and the notification handler, released together by a `Rendezvous`; with `drop`
  each releases one of two owners. `subscription-callback`, `token-provider-or-verifier` and
  `task-work-function` are `na`.
- After a `stop` the peer answers late, after the quiesce window (an answer would cancel a timer that
  survived the stop): the silent request gets its response, the progress request a late
  `notifications/progress` and its response.
- Not covered: shared pools (`applySharedPools`), a notification handler registered for
  `notifications/progress` next to a progress callback that stops, and stops issued from the outbound
  sender or the timeout thread.
