Verdict: OPEN

# Gate M3: narrow check of one commit (`bd7a96a`)

Reviewer: M3TenthCheck (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `2a21815` (= `bd7a96a` + the report of the ninth
check), `git status` empty before and after this check; only this report is new.
Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan). Their
`libmcp_sdk.a` were written 21:37:38 / 21:38:07 / 21:40:22; the newest source of `bd7a96a` is 21:36:43
(`src/transport/http/client.cpp`, `src/transport/streamable_http_client_transport.cpp`), the test sources 21:21:50 /
21:22:09, the test binaries 21:37:39 and later.

Verdict OPEN: B3 is closed. B4 is closed for the call it names (`authorizationContext()`), but the same defect remains
through another call of the same wrapper: B5 (blocking; older than `bd7a96a`, and now contrary to the statements the
commit adds): when the provider's `accessTokenWithContext()` for the session DELETE outlasts the DELETE's bound and
returns `std::nullopt`, the wrapper calls `accessToken()` after `stop()` (and after a `stop(timeout)` that returned
`true`) has returned.

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-tenth/` (nothing else written):

- `S/s9.cpp`, `S/s9_common.hpp`, `S/s7_common.hpp`, `S/s9tags.txt`: copies of `tmp/m3-ninth/`, only the sample path in
  `s7_common.hpp` changed. `S/run_m3.py`: copy, `DIR` changed and `-I<worktree>/src` added to the compile (for the
  SDK's internal `transport/http_client_transport.hpp`: `closeRequestStream()`, `stopUntil()`). `S/mutate.py`: copy,
  `SCRATCH` and the mutant list new. `S/s8sum.py`: copy, its number placeholder changed (`#` collided with `whatOf()`).
- `S/s10.cpp` (includes `s9.cpp`): 18 new reproducers (`S/s10tags.txt`); `S/s10b.cpp` (includes `s10.cpp`): 2 more.
  Binaries `S/s9_<b>`, `S/s10_<b>`, `S/s10b_<b>`, linked against the existing builds the way `run_m3.py` does.
- Logs: `S/run_s9_<b>.log`, `S/run_s10_<b>.log`, `S/run_s10b_<b>.log`, `S/mutate_<b>.log`, `S/mutate_repro_<b>.log`,
  `S/mutate_window_<b>.log`; per run `S/logs/*`, `S/mutants/*`; stack samples `S/logs/sample_*.txt`; summaries
  `S/s9_runs_summary.txt`, `S/s10_runs_summary.txt`, `S/s10b_runs_summary.txt` (every number min..max over the runs),
  `S/mutants_summary.txt` (`S/msum.py`); `S/product.diff`, `S/tests.diff`, `S/statements.diff`
  (`git show bd7a96a -- ...`). `S/try1_release.log`, `S/try2_release.log` are the first trial runs of `s10`, not counted.
- No ASan/UBSan report and no TSan data race or lock report in any log. TSan reports only `thread leak` at `_Exit` in
  runs that exit on purpose after a stall (rc 66 instead of 77/86), all of them mutants. No new crash report in
  `~/Library/Logs/DiagnosticReports/` (newest is the known 20:03 one); no stdio case was run.

Commands (from `S`; `<b>` = release, asan, tsan, the three builds run in parallel; 3 runs per build each):
- `M3_SRC=s9.cpp M3_BIN=s9 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --no-build --builds <b> --runs 3 --timeout 120 $(< s9tags.txt)` -> `run_s9_<b>.log`
- `M3_SRC=s10.cpp M3_BIN=s10 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --no-build --builds <b> --runs 3 --timeout 300 $(< s10tags.txt)` -> `run_s10_<b>.log`
- `M3_SRC=s10b.cpp M3_BIN=s10b ... --timeout 120 "[s10b-b3-client-handler-calls]" "[s10b-router-completion-thread]"` -> `run_s10b_<b>.log`
- `BUILD_KEY=<b> RUNS=3 CONTROL=0 python3 mutate.py control-http control-router recall-out recall-pump-out precheck-out postcheck-out selfwait-out holding-out legacy-holding-out over-out origin-pause origin-pause-noflag b4-out n21-out b2-live-out` -> `mutate_<b>.log`
- `BUILD_KEY=<b> RUNS=3 python3 mutate.py origin-pause-repro origin-pause-noflag-repro postcheck-out-repro recall-out-repro legacy-holding-out-repro b4-out-repro` -> `mutate_repro_<b>.log`
- `BUILD_KEY=<b> RUNS=3 python3 mutate.py window-repro window-nopost-repro` -> `mutate_window_<b>.log`
- Release only: `M3_ROUNDS=5000 timeout 300 <bin> "[s10-b3-cancel-race]"` for `<bin>` = `s10_release` and `mutants/postcheck-out-repro__release__s10`, 3 runs each -> `logs/long_cancel_race_*.log`
- `python3 s8sum.py run_s9` / `run_s10` / `run_s10b`; `python3 msum.py`

## B3, B4 and the remarks of the last check

"3/3 per build" = 3 of 3 runs on each of Release, ASan+UBSan and TSan; numbers are min..max over those 9 runs.

| Item | Status | Evidence |
|---|---|---|
| B3 (`stop()` inside a RequestExecutor waits for good for an inbound handler that waits in `send()` for the executor's turn) | closed | [reproduced] `[s9-b2-nested-send]` 3/3 per build `A's stop() inside the RequestExecutor took 0 ms; B's nested send() threw (SSE stream terminated before delivering the JSON-RPC response.)` (ninth: stall 3/3); `[s9-b2-nested-async]` the same, `B's asyncSend completed=1` (ninth: stall); `[s9-b2-nested-noturns]` unchanged (`returned`). The cases the ninth check did not run, and the attack on the recall: Step 1. Each part of the change fails H11/H15 without it, except the second look of `runInTurn()` (N28): Step 6. |
| B4 (the token wrapper calls `authorizationContext()` after `Client::stop()` returned) | closed for `authorizationContext()`; the defect remains through `accessToken()` (B5) | [reproduced] `[s9-n10-401-slow]` 3/3 per build, both wirings: slow token `provider calls after it returned: accessToken-returns` (ninth: `accessToken-returns,authorizationContext`), `stop(300 ms)` `true after 301..305 ms`, the same; 401 path `accessToken,handleUnauthorized,accessToken; after it returned: none`. `[s10-b4-after-stop]`: after a slow `handleUnauthorized()` only `handleUnauthorized-returns`, after a slow second `accessToken()` only `accessToken-returns`, after a slow `accessTokenWithContext()` that returns a pair only `accessTokenWithContext-returns`; after one that returns `nullopt`: `accessTokenWithContext-returns,accessToken` (B5). |
| N19 (the DELETE's token call outlives `stop()`) | documented as stated for the call in progress; "no call follows it" is broken by B5 | `client.hpp:432-435`, `CHANGELOG.md:89-90`, `streamable_http_client_transport.hpp:50-52`, `client_core.cpp:131-132`. [reproduced] in-progress call `=1` in every slow case of `[s9-n10-401-slow]` and `[s10-b4-after-stop]`. With `stop(timeout)` the DELETE is given up at the deadline, not at `sessionTerminationTimeout` (N33). |
| N20 (the live half of B2 is untested) | closed | New test H13. [reproduced] `b2-live-out` fails H13 3/3 per build (`http_client_model_test.cpp:2859`). |
| N21 (`stopInboundRequests()` refusals) | closed | [reproduced] `[s9-router-refusals]` 3/3 per build, threaded and manual: registered method, unknown method, the running request's id, id 2 again: all `-32603 STOPPED` (ninth: `-32601`, `-32600 Duplicate ...`); the running request answered `ok`. `[s10-router-stateless]` 3/3 per build: stateless registered / unknown method / seen id, session seen id, id 9 twice: all `-32603 STOPPED`; a new router answers id 9 `ok`, then `-32600 Duplicate`. `n21-out` fails R1 3/3 per build (`jsonrpc_router_model_test.cpp:3337`). |
| N22 ("started" in the router's sense) | open (remark, unchanged on purpose) | [reproduced] `[s9-router-race-threaded]` handler entered after `stopInboundRequests()` returned: `dispatchInbound 0..8`, `dispatchRequest 0..1`, all dispatched before it; zeros elsewhere. |
| N23 (`send()` returns normally when `stop()` skipped its response) | documented as stated | `streamable_http_client_transport.hpp:61-62`. [reproduced] `[s9-b2-skipped]` `inbound calls: one; send() returned`, `[s9-b2-result-inside]` `send() returned`. A response read live is cut instead and `send()` throws the stream-termination error (`[s9-b2-live-*]`). |
| N24 (no last word on a task given up by `stop()`) | documented as stated | `client.hpp:430-432`, `CHANGELOG.md:183-184`. [reproduced] `[s9-b1-task-left]` `messages the client sent from the stop on: none`; `[s9-b1-*]` `task work handler calls=0; notifications/tasks/status POSTed during the stop=0`. |
| N25 (stale `liveMessageHandler` comment) | closed | `streamable_http_client_options.hpp:98-99` vs `streamable_http_client_transport.cpp:472` [read-only]; `[s9-b2-public-send]` as in the ninth check [reproduced]. |
| N26 (the router refusal is not what stops a `Client`'s handlers) | open (remark, unchanged on purpose) | [read-only] nothing in `bd7a96a` touches `Client::handleMessage()`/`handleRequest()`; `[s9-client-after-stop]` 3/3 per build as in the ninth check. |

## B5 (blocking; older than `bd7a96a`): the wrapper calls `accessToken()` after `Client::stop()` returned

Code:
- `AuthorizationMarkingTokenProvider::accessToken()` (`client_core.cpp:104-171`) calls the application's
  `accessTokenWithContext()` first (`:115`); when that returns `std::nullopt` it reads `clientStopped()` and calls the
  application's `accessToken()` (`:133-134`). Nothing between the two calls looks at the client or at the DELETE.
- The DELETE's token is asked for in `Operation::authorizeAndExecute()` (`client.cpp:2247-2261`) on the blocking
  executor; `terminateSession()` (`streamable_http_client_transport.cpp:806-816`) waits `sessionTerminationTimeout` (or
  what `stop(timeout)` leaves), cancels the DELETE and lets `stop()` return without waiting for the token call (by
  design, N19).
- So a provider whose `accessTokenWithContext()` overrides the default, takes longer than that bound and returns
  `nullopt` gets a fresh `accessToken()` call once it returns, after `stop()` has returned. `bd7a96a` removed the
  `authorizationContext()` that followed (B4), not this call.

Reproducer `[s10-b4-after-stop]` (`S/s10.cpp`, `Provider10` with `slowWithContext`): `accessTokenWithContext()` takes
800 ms once armed after `initialize` and returns `nullopt`; `connectHttp(HttpClientOptions)` and
`connectHttp(options, RequestExecutor)`; `sessionTerminationTimeout` 200 ms with `stop()`, the default with
`stop(300 ms)`. Every provider call is logged when it starts.

| Case | Release, ASan+UBSan, TSan (3/3 each, both wirings) | With the wrapper of `841b5b3` (`b4-out-repro`, 3/3 per build) |
|---|---|---|
| `stop()` | `stop() took 200..205 ms; provider call in progress when it returned=1; provider calls until then: accessTokenWithContext; provider calls that started or returned after it returned: accessTokenWithContext-returns,accessToken; DELETEs []` | `... after it returned: accessTokenWithContext-returns,accessToken,authorizationContext` |
| `stop(300 ms)` | `stop(300 ms) true took 300..305 ms; ... accessTokenWithContext-returns,accessToken; DELETEs []` | the same with `,authorizationContext` |
| same, `accessTokenWithContext()` returns a pair | `... after it returned: accessTokenWithContext-returns` (no further call) | the same |

Consequence: a call into the application starts about 600 ms after `stop()` (or a `stop(timeout)` that returned
`true`) returned to the caller that stopped the client from outside. `client.hpp:432-435` says the DELETE's token call
"goes on, and no call follows it", `CHANGELOG.md:89-90` "the provider is not called again after it". An application
that frees what its provider uses once `stop()` returned has it used after free. Affected: providers that override
`accessTokenWithContext()` and can return `nullopt` from a slow call (a forwarding or decorating provider, one that
returns `nullopt` after a failed attempt). Providers that do not override it (the base returns `nullopt` at once) or
that return a pair are not affected; a transport made with `makeStreamableHttpClientTransport()` has no wrapper and
calls only `accessToken()` [read-only].

## Step 1: B3 again, the cases the ninth check did not run, and the recall

- The ninth check's 23 reproducers: all pass 3/3 per build (`S/s9_runs_summary.txt`), as the commit message says.
  Changed outputs: B3 and B4 rows above. [reproduced]
- Cases not run before, all 3/3 per build pass [reproduced]:

| Probe (tag) | Observed |
|---|---|
| `Client` with a RequestExecutor: handler `test/act` waits in `sendNotification()` for the turn while the executor call of `test/stopper` makes `stop()`, `stop(100 ms)`, `stop(5000 ms)`, or drops the last handle (`[s10-b3-client-inside]`) | returned after 0..1 ms (`true` for both timed ones; `use_count before the drop=1`); the handler ended 0 ms after, its `sendNotification()` threw the stream-termination error; executor calls for it 0; executor calls after: none |
| the same with the handler making `sendRequest().get()`, and both with a session (`[s10b-b3-client-handler-calls]`) | no session: stop 0 ms, handler call `error(Client stopped before response was received.)` after 100..105 ms. With a session `stop()` takes 2000..2005 ms: its own DELETE waits for the turn the stopping thread holds and is never sent (`executor calls for the DELETE=0`, N27); the handler's typed call ends after 2102..2109 ms, when the client fails its pending requests |
| inbound handler that sends through `asyncSend()` while the executor has the turn; stop inside the executor, and from a third thread with the executor call released 300 ms later (`[s10-b3-async-handler]`) | 0 ms / 301..305 ms; the handler had returned; the nested `asyncSend` failed with the stream-termination error (0 ms after `stop()` returned); executor calls for it 0; nothing after `stop()` returned |
| legacy HTTP+SSE: legacy send L in its executor call (`test/slow`), W (notification) and W2 (request) wait for the legacy turn; stop from a third thread, and inside L's executor call (`[s10-b3-legacy]`) | `legacy=1`. Third thread: W and W2 ended before L's executor call was released, `stop()` 1..2 ms; inside: 0 ms. W, W2 threw the stream-termination error, L `Operation canceled [system:89]` (N34); no executor call for W/W2, nothing after `stop()` |

- The recall [reproduced, 3/3 per build]:

| Probe (tag) | Observed |
|---|---|
| A holds the executor turn; w11, w12 (requests) and w13 (notification) wait with their threads; `closeRequestStream(12)`; then 20 recalls for unknown ids and a cancel notification (`[s10-b3-recall-many]`) | w12 ended after 1 ms with the stream-termination error; w11 and w13 still waiting; CPU time of the process over 501..506 ms of waiting 0..2 ms (no busy loop); after the release w11 and w13 returned, executor calls `test/w11=1, test/w12=0, notifications/test/w13=1` (no lost wake-up, nobody called twice). With `recall-out`: w12 does not end until the release (`ended=0 after 2000 ms`) |
| 300 rounds: an executor call of 0..2 ms, two thread waiters, a third thread recalling in a burst around the give-up (`[s10-b3-recall-giveup]`) | 14653..294076 recalls per run; sends that threw 0; executor calls exactly 300 each; slowest round 5..21 ms |
| 300 rounds, a new transport each: a live handler sends in a loop while the executor call of another send stops the transport 0..300 us after the loop started (`[s10-b3-cancel-race]`) | `stop()` at most 0..1 ms; the loop ended at most 0 ms after; loop ends: the stream-termination error, a few `HTTP transport must be running before send().` on TSan. Release, 5000 rounds x 3: the same. With `recall-out`: stall in round 0..1, 3/3 per build |
| a cancellation between `tryTake()` and `waitWithThread()`: a 1 ms pause put there in a private copy (`window-repro`, `window-nopost-repro`, `[s10-b3-cancel-race]`) | with the second look of `runInTurn()`: 300 rounds pass 3/3 per build, `stop()` at most 2..5 ms; without it: stall in round 0 or 1, 3/3 per build (rc 77/77/66). The unpaused stress never reaches that window (N28) |
| runtime-driven waiters: 5 `asyncSend()` queued behind an executor call that has the turn, with a token provider; stop from another thread (executor call released 300 ms later) and inside the executor call (which goes on 200 ms after) (`[s10-b3-runtime-waiters]`) | 300..305 ms / 0 ms; the five fail with the stream-termination error when the turn is given up (0 ms / 200..205 ms after `stop()` returned); executor calls for them 0; provider calls after `stop()` returned: none (the token is asked for before the turn) |

- Runtime-driven waiters are not recalled: a cancelled one ends when the turn is given up, so behind an executor call
  that never returns it never ends; `stop()` from outside waits for that executor call anyway, `stop(timeout)` gives
  up. `waitBeforeReconnect`: `backoff()` looks at the cancellation before and inside the hook frame
  (`client.cpp:2395-2431`), so a cancelled operation does not call it [read-only, not reproduced with a hook].

## Step 2: the self-wait refusal

[reproduced] 3/3 per build unless named; the refusal text is `The call was made from inside the call it would have to
wait for: a RequestExecutor call under serializeExecutorCalls, or a send of the legacy HTTP+SSE fallback.`

| Probe (tag) | Caller gets | Covered by `serializeExecutorCalls` (`options.hpp:70-76`)? |
|---|---|---|
| a send from another thread while the executor call (300 ms) runs (`[s10-self-other-thread]`) | waits, `returned after 247..255 ms` | yes |
| the inbound handler sends on the thread of `send()` after that thread's executor call returned: after the exchange, and live (`[s10-self-after-return]`) | `returned` / `returned` | yes |
| legacy fallback with the application's executor under `serializeExecutorCalls`: initialize, request, notification; another thread's send while a legacy send is in its executor call (`[s10-self-legacy]`) | all `returned`; the other thread's after 302..305 ms | yes |
| `send()` inside the executor call of a legacy send (`[s10-self-legacy]`) | refused; an `asyncSend()` there completes after the outer send | yes ("one that the executor itself makes on its thread") |
| `send()` into a second transport, and into the same one, from inside the executor of the first (`[s10-self-second-client]`) | second: `returned`; same: refused; `asyncSend()` on the same completes after | yes |
| `Runtime::manual()`: `sendNotification()` inside an executor call that runs in `poll()`, and in a request handler that runs in `poll()` on the same thread (`[s10-self-manual]`) | executor: refused; handler: `returned` | yes |
| `Client::sendNotification()` made by the executor itself (`[s10-self-client-calls]`) | refused after 0 ms | options yes; `client.hpp:448-451` names only calls that wait for a busy executor |
| `Client::sendRequest()` (500 ms timeout) made by the executor itself | not refused: `Request timed out.` after 500..501 ms; the request is sent once the executor returned, then `notifications/cancelled` | not claimed; own doing |
| `Client::sendRequest()` by the executor, `Client::stop()` from another thread 200 ms later | the future stays pending; `stop()` waits 2796..2802 ms, until the executor gives up at its own 3 s bound (once `Failed to send outbound request.` instead of `Client stopped ...` for `test/x` on ASan) | own doing per the brief; N32 |
| `Client::stop()` made by the executor itself | see Step 1; with a session it waits for its own DELETE (N27) | missed refusal, bounded |

No false refusal found: the frame belongs to one client's `TurnTaking` (a second client is free), is entered only
while the turn is held and ends before the turn is given up (`client.cpp:2371-2390`, `:2567-2583`). Missed: the
session DELETE of a `stop()` made inside the executor (N27); a synchronous call that another thread makes while the
executor call waits for that thread, and typed calls (both own doing) [read-only].

## Step 3: the Origin

- Both directions [reproduced]: a private copy of the transport source pauses 400 ms between `currentRun()` and
  `ClientAccess::send()` / `asyncSend()` for `notifications/test/nested`. With the check (`origin-pause`): H11 passes
  3/3 per build; `[s9-b2-nested-send]` and `[s9-b2-nested-async]` pass 3/3 per build, `A's stop() inside the
  RequestExecutor took 296..304 ms` (the pause), B's nested send threw the stream-termination error. Without it
  (`origin-pause-noflag`, also without `run->over.store()`): H11 abandoned 3/3 per build (rc 86/86/66), the two
  reproducers stall 3/3 per build (rc 77/77/66; samples `S/logs/sample_s9-b2-nested-*`: the B3 picture,
  `StreamableHttpClientTransport::stopUntil` -> `AsyncScope::join` under `callBlockingExecutor`, B's nested `send()` in
  `WaitingCaller::wait`). The commit message's claim holds on all three builds. `[s10-b3-async-handler]` passes both
  ways; without the flag the nested `asyncSend` fails with `HTTP transport stopped before request completed.` (the
  running guard of the executor) instead of the stream-termination error, and still makes no executor call.
- The reverse risk [reproduced, 3/3 per build]: `[s10-origin-restart-race]` 200 `stop()`+`start()` from one thread
  while another sends: sends begun and ended inside one run 807..3314 per run, failed 0; sends that spanned a restart
  failed with the stream-termination error (193..200) or `must be running` (0..10). `[s10-origin-restart-listen]`:
  the next run's GET listen delivers `g2` after a plain `stop()` and after `stopUntil(+100 ms)` returned `false` (the
  run before still inside its handler), `start()` and `initialized`.
  [read-only] An operation gets `originOf(run)` for the run `currentRun()` returned under `mutex_`
  (`streamable_http_client_transport.cpp:282`, `:330`, `:624-628`); `over` is set only for the run `stopUntil()`
  takes under the same mutex (`:174`); a new run is a new `Run`; the listen loop carries the run it was started for.
  An operation of a new run cannot see an old run's flag. An operation that began in the old run and registers after a
  restart is ended, by design.
- Keep-alive [read-only, not measured]: the aliasing pointer lives in `Operation::origin`; an `Operation` lives in the
  closures of its steps, in the `TurnTaking` queues and in its completion, which already held the `Run` (`asyncSend`'s
  completion captures `run`, `send()` holds it until it returns, the listen completion captures it). The remembered ids
  (`pendingClosedRequestIds`, `recentlyCompletedRequestIds`) hold ids only. Nothing new keeps a `Run` beyond its
  operations; `Run::before` chains are as before.

## Step 4: B4, which provider calls can start after `stop()` returned

[reproduced] 3/3 per build, both wirings, `stop()` and `stop(300 ms)` (`true`) unless named:
- `authorizationContext()`: none in any case (`[s9-n10-*]`, `[s10-b4-*]`).
- `accessToken()`: after a slow `accessTokenWithContext()` that returns `nullopt` (B5); not after a slow
  `handleUnauthorized()` (`throwIfCancelled()` before the second token call, `client.cpp:2292`), not after a slow
  first or second `accessToken()`.
- `handleUnauthorized()`, `accessTokenWithContext()`: none observed; a 401 that arrives just before the bound and a
  preemption between `throwIfCancelled()` and the call could start one after `stop()` returned [read-only, not
  reproduced].
- `[s9-n10-wirings]`, `[s9-n10-provider-stops]`, `[s9-n10-timeout]`: `provider calls after it returned: none`;
  `DELETEs [Bearer tok1]` (none when the provider throws, `(no token)` without one); provider calls during `stop()` 1
  (ninth: 2), `provider-stops` 2 from arming (ninth: 3).
- A request whose token call returns after another thread began `stop()` (`[s10-b4-request-during-stop]`, the call held
  300 ms): `stop()` waits for it (300..306 ms); the request gets `Failed to send outbound request.` (`Client stopped
  before response was received.` with `stop(100 ms)`, which returns `false` after 100..105 ms), never reaches the peer,
  and no `authorizationContext()` is made for it; with `accessTokenWithContext()` its context is handed to the capture
  but the request is not sent. So no result is cached under a context; a request sent while the client runs still gets
  its context (`stoppedAfter` false, `client_core.cpp:138-155`) [read-only for the caching itself].

## Step 5: N21

[reproduced] 3/3 per build: `[s9-router-refusals]` and `[s10-router-stateless]` (table row N21), `[s9-router-race-threaded]`
and `[s9-router-race-manual]`: `handler ran for a request answered STOPPED=0; completions not exactly once=0; handler
ran twice=0; entries left in the tables=0; dispatched after it and not answered STOPPED=0`. [read-only]
`seenRequestIdsBySender_` is read only in `admitInbound()` (`router.cpp:1759`); after `stopInboundRequests()` the
refusal comes first, so an id that is not remembered can never be admitted on that router, and a new router has its
own table: nothing relied on it. The stateless contexts never used it.

## Step 6: each change taken out

A mutant is a text edit of a private copy of one product source, compiled with the build's own command and linked
before the archives into a relink of the existing test objects (or of `S/s10_<b>.o`). 3 runs per build. Controls (the
same relinks without a mutant; H11..H15, R1) pass 3/3 per build. H11 = "http transport: stop inside a RequestExecutor
returns while an inbound handler waits in send for the turn of the executor", H12 = "... a send made inside the
RequestExecutor call it would have to wait for throws", H13 = "... stop waits for the inbound handler call that send
makes for a message it reads live", H14 = "http client: a token provider that outlasts the session DELETE is not asked
for its context after stop returned", H15 = "http client: stop inside a RequestExecutor returns while a request handler
waits in sendNotification for the turn of the executor", R1 = the router test with its three new refusals.

| Mutant (what is taken out) | Test | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| `recall-out` (body of `recallTurnWaiters()`) | H11, H15 | 3/3 abandon each (rc 86) | 3/3 / 3/3 | 3/3 (rc 66) / 3/3 (rc 86) |
| `recall-pump-out` (`|| recall_` in `pump()`) | H11, H15 | 3/3 / 3/3 | 3/3 / 3/3 | 3/3 / 3/3 |
| `precheck-out` (first `isCancelled()` look) | H11, H15 | 3/3 / 3/3 | 3/3 / 3/3 | 3/3 / 3/3 |
| `postcheck-out` (second look after `waitWithThread()`) | H11, H15 | 3/3 pass | 3/3 pass | 3/3 pass |
| `selfwait-out` (the `isHeldByCallingThread()` throw) | H12 | 3/3 abandon | 3/3 | 3/3 |
| `holding-out` (frame in `callBlockingExecutor()`) | H12 | 3/3 abandon | 3/3 | 3/3 |
| `legacy-holding-out` (frame of the legacy send) | H11..H15 | 3/3 pass each | 3/3 pass | 3/3 pass |
| `over-out` (`run->over.store()`) | H11..H15 | 3/3 pass each | 3/3 pass | 3/3 pass |
| `b4-out` (the wrapper of `841b5b3`) | H14 | 3/3 fail `:2929` | 3/3 | 3/3 |
| `n21-out` (the refusal back after the other checks) | R1 | 3/3 fail `:3337` | 3/3 | 3/3 |
| `b2-live-out` (841b5b3's live frame; N20) | H13 | 3/3 fail `:2859` | 3/3 | 3/3 |

Reproducers against mutants (3/3 per build): `postcheck-out-repro` passes `[s10-b3-cancel-race]` and
`[s10-b3-recall-many]`, and 5000 rounds x 3 on Release; with the window widened see Step 1. `legacy-holding-out-repro`:
`[s10-self-legacy]` stalls (`send(test/inner) did not return within 10000 ms`, rc 77/77/66). `origin-pause-*`: Step 3.
`recall-out-repro`: `[s10-b3-cancel-race]` stalls, `[s10-b3-recall-many]` and `[s10-b3-legacy]` show the waiters ending
only with the turn. `b4-out-repro`: B5 table.

Result: each change the commit message lists fails a test without it, except three parts that no test guards: the
second look of `runInTurn()` (N28), the frame of the legacy send (N29) and the run flag (N30, as the commit message
says). Each of the three is needed: their mutants stall reproducers.

## Step 7: the changed statements

- `CHANGELOG.md:88-90` (DELETE given up after `sessionTerminationTimeout`; "the provider is not called again after
  it"): the first part as stated (`[s9-n10-401-slow]` 200..205 ms); the second is broken by B5; with `stop(timeout)` the
  bound is the deadline (N33). [reproduced]
- `CHANGELOG.md:182-185` and `client.hpp:430-432` (task work not run, no `notifications/tasks/status`): as stated
  (`[s9-b1-*]`, `[s9-b1-task-left]`). [reproduced]
- `CHANGELOG.md:196-199` ("A call that waits on its thread for its turn ends with an error when its request is
  cancelled or the transport is stopped, so a `stop()` made inside the executor is not kept waiting by a handler that
  sends; a call the executor itself makes on its thread fails"): as stated for `send()`, `sendNotification()`, legacy
  sends and `Runtime::manual()` (Steps 1 and 2); a `stop()` made inside the executor is still kept waiting by its own
  DELETE when there is a session (N27); typed calls are not covered (N32). [reproduced]
- `client.hpp:432-435` (the DELETE's token call "goes on, and no call follows it"): broken by B5; names only
  `sessionTerminationTimeout` (N33). [reproduced]
- `client.hpp:443-447` (stop() waits for the token provider "apart from the call named above"): as stated
  (`[s10-b4-request-during-stop]` 300..306 ms). [reproduced]
- `client.hpp:448-451` (a call that waits on its thread for a busy executor ends with an error when `stop()` begins):
  as stated for `sendNotification()` (`[s10-b3-client-inside]`, `[s10b-b3-client-handler-calls]`); reads wider than it
  is (N32). [reproduced]
- `router.hpp:155-161`: "whatever else is wrong with the request": as stated, threaded and manual (Step 5); "It does
  not wait": as stated [read-only]; "the completions of the requests it fails run on the calling thread": only for a
  completion without an executor (N31). [reproduced]
- `streamable_http_client_options.hpp:70-76` (`serializeExecutorCalls`): as stated in every case of Step 2; the
  stream-termination error is what the waiting calls get (`SSE stream terminated before delivering the JSON-RPC
  response.`). [reproduced]
- `streamable_http_client_options.hpp:95-99` (`liveMessageHandler` left unset by the transport): as stated
  (`streamable_http_client_transport.cpp:472`) [read-only]; `[s9-b2-public-send]` [reproduced].
- `streamable_http_client_transport.hpp:47-52` (stop() ends a call that waits for the turn; the DELETE's executor or
  token provider call is left behind): as stated (`[s9-b2-nested-*]`, `[s10-b3-*]`, in-progress `=1`). [reproduced]
- `streamable_http_client_transport.hpp:61-64` (a response after `stop()` began is not handed over and `send()`
  returns; a `send()` inside the executor call it would wait for throws): as stated (`[s9-b2-skipped]`,
  `[s9-b2-result-inside]`, `[s10-self-second-client]`, H12). [reproduced]
- `streamable_http_client_access.hpp:34-37` (`Origin`): as stated (Step 3). [reproduced]
- Commit message: "Each fails without its change": true for the five changes with tests, not for N28-N30; "The 23
  reproducers of the ninth check pass 3/3": confirmed.

## Remarks

- N27 (missed self-wait; older than `bd7a96a`). A `stop()` (of the `Client` or the transport) made inside the
  RequestExecutor of a client with a session waits the whole `sessionTerminationTimeout` for a DELETE that waits for the
  executor turn the stopping thread holds; the DELETE is never sent. `[s10b-b3-client-handler-calls]` "with a session"
  3/3 per build `stop() returned after 2000..2005 ms; executor calls for the DELETE=0`; `[s9-b1-*]` 2000..2005 ms,
  `DELETEs=0`. Bounded, not a stall; the session is left to the server. `isHeldByCallingThread()` could tell
  `terminateSession()` so. [reproduced]
- N28 (the second look of `runInTurn()` is guarded by no test). `postcheck-out` passes H11/H15 and the unpaused stress;
  with a 1 ms window it is what keeps B3 closed (Step 1). [reproduced]
- N29 (the frame of the legacy send is guarded by no test). `legacy-holding-out` passes all new tests; a `send()` made
  inside the executor call of a legacy send then waits for itself for good (`[s10-self-legacy]` stalls 3/3 per build).
  [reproduced]
- N30 (the run flag is guarded by no test), as the commit message says; Step 3 shows it is needed. [reproduced]
- N31 (`router.hpp:159-160`). A `dispatchInbound()` completion bound to an executor is scheduled there:
  `[s10b-router-completion-thread]` 3/3 per build `completion bound to the handler executor: ... already when
  stopInboundRequests returned=0; the completion ran on the calling thread=0` (without an executor: `=1`, `=1`).
  [reproduced]
- N32 (`client.hpp:448-451` reads wider than it is). For a `Client` the calls that wait on their thread for the turn are
  `sendNotification()` and legacy sends. A typed call waits for a request that waits for the turn without a thread: in a
  handler it ends only when the client fails its pending requests after the transport stop; made by the executor
  itself it is neither refused nor ended by a `stop()` from another thread, which then waits for the executor (Step 2).
  Own doing per the brief; no header promises otherwise. [reproduced]
- N33 (wording). `client.hpp:434` names `sessionTerminationTimeout`; with `stop(timeout)` the DELETE and its token call
  are given up at the deadline when that comes first (`[s9-n10-401-slow]` `stop(300 ms)` 301..305 ms with the default
  2000 ms). [reproduced]
- N34 (observation). A legacy send whose executor call `stop()` cancels throws `Operation canceled [system:89]`, the
  sends that waited for the legacy turn throw the stream-termination error (`[s10-b3-legacy]`). Consistent with "send()
  also throws what the exchange failed with". [reproduced]
- N14, N22, N26 unchanged on purpose.

## What I did not look at

- Windows, `build/linux-ci`, `build/cm-authoff`; full test suites (only H11..H15 and R1 through relinks); TLS; the
  server side and stdio (no stdio case was run, so the ASan fork artifact did not come up).
- B3 on `Runtime::manual()` polled by several threads; a 2026-07-28 `Client` over HTTP (`server/discover`), so the
  `Client`'s own cancel notification as a recall trigger was exercised only at transport level.
- `waitBeforeReconnect` after `stop()` returned, and the window between `throwIfCancelled()` and
  `handleUnauthorized()` / the second token call: read-only only.
- The lifetime of a `Run` through the `Origin`: read-only, not measured.
- The code before `bd7a96a` was not built: "older" for B5 rests on `b4-out-repro` (the wrapper of `841b5b3`), for N27
  on the ninth check's B1 outputs.
- The remarks R2, R3, R9, R10 of the seventh check.
