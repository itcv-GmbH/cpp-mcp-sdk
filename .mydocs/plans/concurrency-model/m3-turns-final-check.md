Verdict: OPEN

# Gate M3: narrow check of the turn rules (`991dee4`)

Reviewer: M3TurnsFinal (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `d92da04`, product commit `991dee4`; working tree
clean. Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan); their
`libmcp_sdk.a` were written 08:34:37 / 08:35:18 / 08:35:24, after `src/transport/http/client.cpp` (08:33:48, content =
`991dee4`). `tmp/m3-turncheck-after/run_after.log` (08:31) predates these libraries, so I re-ran those reproducers.

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-turns-final/` (nothing else written):

- `S/run_m3.py`: the runner of `tmp/m3-turncheck-after` with `DIR` changed. Every run has a timeout; a stalled
  reproducer samples itself (`sample`) before it goes on and keeps what stalled alive.
- `S/m3_turnsfinal.cpp`: new reproducers (public headers, Boost.Asio for `MiniPeer`, a loopback HTTP/1.1 server that
  answers one request per connection, Catch2). Binaries `tf_*` (first batch) and `tf2_*` (same file, later batch with
  the tags added since; the earlier tags are unchanged).
- `S/m3_turncheck.cpp`, `S/m3_fixcheck.cpp`: the earlier reproducers, unchanged except the sample path (`tc_*`, `fx_*`).
- `S/mutate.py`: step 5 and before/after controls (the earlier `mutate.py`, new mutant list). A copy of `client.cpp`
  with a rule taken out (text edit) or of an older commit is compiled with the exact compile command of the build and
  linked before the archives, into a relink of the existing test objects (with an unmutated relink as control) or into
  a link of `tf_<build>.o`.
- Logs: `S/run_tf.log`, `S/run_tf2.log`, `S/rerun_turncheck.log`, `S/rerun_fixcheck.log`,
  `S/mutate_{release,release2,asan,tsan}.log`, `S/mutate_tf_{release,asan,tsan}.log`; per run `S/logs/*`,
  `S/mutants/*`; stack samples of every stalled run in `S/logs/sample_*.txt`. No sanitizer report in any log.

## T1 and R1..R8

| ID | Result | Evidence |
|---|---|---|
| T1 | closed for the executor turn; open in a new shape through the legacy turn (F1) | `client.cpp:619-678`: `pump()` calls every `ThreadWaiter` whenever the turn is free, whatever `waking_` says (`:625-634`); `runInTurn()` (`:1992-2024`) puts work whose driver has a thread (`CallerDriver::hasThread`, `:757`) there (`:2012-2016`). The earlier reproducers re-run on these builds, 3/3 per build: `[tc-future-handler-wake]` `the handler's notification returned, ping success`; `[tc-sync-wake]` `second call returned, ping success`; controls pass (`S/rerun_turncheck.log`). In the legacy fallback with a user `RequestExecutor` and one blocking thread: `[tf-legacy-sync-wake]`, `[tf-legacy-future-handler]` 3/3 per build `second synchronous send returned, ping success; executor overlaps=0`. The commit's T1 test fails without rule B (step 5). But the T1 pattern comes back when the holder of the legacy turn waits for a blocking thread: `[tf-legacy-filter-t1]` 3/3 per build (F1). |
| R1 | closed | The N2 test now uses two blocking threads (`http_client_model_test.cpp:1291`). With `pump()` nesting again (`pump-nests`): Release 3/3 `rc=-10` (SIGBUS), ASan 3/3 `AddressSanitizer: stack-overflow ... T4`, TSan 3/3 `rc=-4`, no output; control 3/3 pass per build (step 5). |
| R2 | closed for a send that succeeds; a send that fails gives the turn up before its failure is delivered (remark Q1) | `SendOperation::sendLegacy` (`:2407-2420`) runs `complete()` inside the work, which holds the turn until it returns: a successful send is delivered before the next legacy send can take the turn, as in `1bff34c` (`TurnEnd` around the piece). [read-only] |
| R3 | closed | `Impl::beginLegacyFallback` (`:1304-1332`), `Impl::waitForLegacyResponse` (`:1408-1464`) and `Impl::sendLegacy` (`:1466-1570`) differ from `1bff34c` in their comment lines only (`git diff 1bff34c 991dee4 -- src/transport/http/client.cpp`, hunks at `1bff34c` lines 1218, 1322, 1380). What they throw reaches `fail()` through the catch of `runInTurn()` (`:2019-2022`) as it did through `guarded()`; error texts, retry limit, `Last-Event-ID`, endpoint event and buffered messages are those of `1bff34c`. [read-only] |
| R4 | documented as stated | `transport.hpp:82-84` now says the follow-up `notifications/cancelled` goes through `send()`; matches `client_dispatch.cpp:1376-1381` -> `sendNotificationWithoutProbe()` (`:903`), and `client_subscriptions.cpp:113`, `:352`. [read-only] |
| R5 | documented as stated | `transport.hpp:77`: "An override reports either through @p completion or by throwing, not both." [read-only] |
| R6 | documented as stated | Barging is rule B now (class comment `:489-491`, `tryTake()` `:505-506`). No starvation either way: `[tf-sync-behind-queue]` (200 runtime-driven calls queued behind a parked call, then a synchronous call) 3/3 per build `its executor call was number 1 of 201 after the parked call; queued calls answered 200 of 200`; `[tc-barging]` 3/3 per build `ping answered after iteration 6 of 300`. [reproduced] |
| R7 | open (remark, bounded) | Not addressed by the commit and not documented; unchanged code path (`streamable_http_client_transport.cpp:596-627`). [read-only] |
| R8 | closed | `callBlockingExecutor()` (`:2226-2244`) gives the turn up as soon as the executor has returned or thrown, before `deliver()` / `failExchange()`; the hook-call scope ends before that. [read-only] |

## F1 (blocking): with the built-in executor, a legacy send keeps the legacy turn and a blocking thread while its exchange waits for a blocking thread

**Code.**
- `SendOperation::sendLegacy()` (`client.cpp:2407-2420`) runs the whole legacy send as one `TurnWork` through
  `runInTurn()`. For a send the runtime drives (`asyncSend()`, `RuntimeDriver::user()` `:775`) that is a thread of the
  blocking executor, and it keeps the legacy turn until the send has ended.
- Each exchange of the send is `executeBlocking()` (`:1141-1149`, called at `:1317`, `:1438`, `:1492`): `runBlocking()`
  with a `CallerDriver` on that thread. With the built-in executor (`Client::connectHttp(HttpClientOptions)`,
  `client_core.cpp:419-446`, `config.asyncRequestExecutor` -> `HttpClientRuntime::asyncExecute()`) the exchange starts
  on the runtime and the thread waits in `WaitingCaller::wait()`.
- `HttpClientRuntime::asyncExecute()` (`http_client_runtime.cpp:1341-1359`) runs the application's `addressFilter` and
  `dnsResolver` of every exchange on the exchange runtime's `blockingExecutor()` (`:1358`; `runAddressPolicy()`
  `:929-963`, reached from `afterResolved()` `:911-919` and `resolve()` `:879-883`), as `http_client_options.hpp:89-91`
  documents; `connectHttp()` makes that runtime the client's own (`client_core.cpp:422-426`).
- So the legacy send waits, on a blocking thread and holding the legacy turn, for a blocking thread. Neither the connect
  deadline nor a cancellation ends that wait: `armDeadline()` (`:1174-1195`) and `onCancelRequested()` (`:806-812`)
  only abort the connection and set a flag that the next step reads, and the next step is the posted policy
  (`onAddressPolicyDone()` `:965-978`). The endpoint GET of `beginLegacyFallback()` carries no cancellation anyway
  (`client.cpp:1317`).

Rule A ("the turn is never held by work that waits for a thread", `client.cpp:487-489`) does not hold on this path.
`1bff34c` had the same structure; `56f5903`, where the legacy send was a chain, did not (before/after below).

**Reproducers** (`S/m3_turnsfinal.cpp`; `MiniPeer` as a legacy HTTP+SSE server: POST `/mcp` 404, GET `/events` ->
`event: endpoint` `/rpc`, POST `/rpc` answers).
- `[tf-legacy-filter]`: runtime 1 I/O, 1 handler, 1 blocking thread; `connectHttp(HttpClientOptions{
  enableLegacyHttpSseFallback=true, enableGetListen=false, addressFilter=allow all})`; `initialize()`. Controls:
  `[tf-legacy-filter-two-threads]` (2 blocking threads), `[tf-legacy-nofilter]` (no filter), `[tf-modern-filter]`
  (Streamable HTTP peer, with the filter).
- `[tf-legacy-filter-t1]` (the shape of T1, 2 blocking threads): after a legacy `initialize()` that succeeds, a
  `std::future` request handler (`test/act`, handed in with `handleMessage()`) parks one blocking thread (the router
  awaits its future there); a runtime-driven `ping` takes the other thread and the legacy turn and waits for its address
  filter; the application thread that fulfils the future first makes `Client::sendNotification()`. Control
  `[tf-legacy-filter-t1-alone]`: the same thread fulfils the future without calling the client.
- `[tf-legacy-filter-two-clients]`: two clients, each with its own legacy peer, fall back at once on a runtime with 2
  blocking threads (the peers answer the two 404s together). Control `[tf-legacy-filter-one-client]`.

**Command.** `cd S && MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 M3_SRC=m3_turnsfinal.cpp M3_BIN=tf python3 run_m3.py --runs 3 --timeout 150 "[tf-legacy-filter]" "[tf-legacy-filter-two-threads]" "[tf-legacy-nofilter]" "[tf-modern-filter]" ...`
(`S/run_tf.log`); the same with `M3_BIN=tf2 ... "[tf-legacy-filter-two-clients]" "[tf-legacy-filter-one-client]" "[tf-legacy-filter-t1]" "[tf-legacy-filter-t1-alone]"`
(`S/run_tf2.log`); before/after `BUILD_KEY=<release|asan|tsan> RUNS=3 python3 mutate.py tf-client-56f5903 tf-client-1bff34c`
(`S/mutate_tf_<build>.log`).

**Observed.**

| Build | `[tf-legacy-filter]` | `[tf-legacy-filter-t1]` | `[tf-legacy-filter-two-clients]` | controls |
|---|---|---|---|---|
| Release | 3/3 stall: `initialize within 10 s: pending; address filter calls=1; peer saw: [POST /mcp initialize]`, then `stop() returned after 0 ms; initialize then: error(Client stopped before response was received.); blocking executor runs new work within 3 s=0` | 3/3 stall: `within 10 s: the worker's synchronous send pending, ping pending; ... peer saw: [POST /mcp initialize, GET /events, POST /rpc initialize, POST /rpc notifications/initialized]`, then `stop() returned after 0 ms; 3 s later the worker's synchronous send: still pending; ping: error(Client stopped before response was received.); blocking executor runs new work=0` | 3/3 stall: `initialize within 10 s: success 0, pending 2` | every control 3/3 pass (`initialize ...: success`, `blocking executor runs new work ...=1`; `-t1-alone`: `ping success`) |
| ASan+UBSan | 3/3 stall, same lines, no sanitizer report | 3/3 stall, same lines | 1/3 (timing; not counted) | 3/3 pass each |
| TSan | 3/3 stall, same lines, no TSan report | 3/3 stall, same lines | 1/3 (not counted) | 3/3 pass each |
| each build, `client.cpp` of `56f5903` | 3/3 pass: `initialize within 10 s: success; address filter calls=4` | not run | not run | |
| each build, `client.cpp` of `1bff34c` | 3/3 stall, same lines | not run | not run | |

Samples: in `[tf-legacy-filter]` the one blocking thread sits in `SendOperation::sendLegacy(bool)::lambda` ->
`Impl::beginLegacyFallback` -> `runBlocking<ServerResponse, executeBlocking...>` -> `WaitingCaller<...>::wait()`
(`S/logs/sample_tf-legacy-filter_*.txt`). In `[tf-legacy-filter-t1]` one blocking thread sits in `runInTurn` lambda ->
`Impl::sendLegacy` -> `executeBlocking` -> `WaitingCaller::wait()`, the other in
`Router::Core::consumeLegacyFutureIntoResponder`, and the application thread in `Client::sendNotification` -> ... ->
`WaitingCaller::wait()` (`S/logs/sample_tf-legacy-filter-t1_*.txt`).

**Consequence.** `initialize()` (or whichever legacy send meets the condition) never completes. `Client::stop()`
returns, but the blocking thread never comes back, so `Runtime::shutdown()` or the destruction of that runtime would
wait for it forever (owned threads are joined, `runtime.hpp:72-74`) [read-only, not run]. The legacy turn stays held,
so every later send of the client waits behind it. In the T1 shape an application's synchronous call never returns,
which `CHANGELOG.md:159-163` and rule B say cannot happen. Conditions: `Client::connectHttp(HttpClientOptions)` with
the legacy fallback enabled (opt-in; build default OFF in these builds) and an `addressFilter` or a `dnsResolver`
(`dnsResolver` takes the same `runAddressPolicy()` path, [read-only]); a legacy peer; and no other blocking thread of
the client's runtime free when the send needs one: at once with `blockingThreads = 1`, with N threads when N-1 wait for
the application (a `std::future` handler, as in T1), or when N clients fall back at once (Release 3/3). No documented
rule is broken: `RuntimeOptions::blockingThreads` names no lower bound (`runtime_options.hpp:26-29`).

**Direction.** An exchange made from the blocking legacy code must not wait for the runtime whose thread it blocks: for
example `executeBlocking()` runs the built-in exchange as `HttpClientRuntime::execute()` does (resolver and filter on
the calling thread, a response read whole on the caller's own context, `http_client_runtime.cpp:1361-1400`), or the
legacy send becomes a chain again with a turn rule that allows it.

## F2 (blocking): on `Runtime::manual()`, a legacy send blocks inside `poll()` on an exchange that only that `poll()` could run

**Code.** The same path on a manual runtime. The runtime-driven legacy send runs inside `Runtime::poll()` on the
application's driving thread (`RuntimeDriver::user()` `client.cpp:775`). `executeBlocking()` starts the built-in
exchange on the I/O executor of the same manual runtime (`http_client_runtime.cpp:1355-1358`, `:796`) and waits in
`WaitingCaller::wait()`; nothing else runs that runtime. No application hook and no blocking call of the application
take part: the application only polls (`runtime.hpp:22-24` is kept). The commit's own suite asserts this property for
the Streamable HTTP path: "a step of the handshake that waited for another step would never end"
(`http_client_model_test.cpp:571-640`).

**Reproducer.** `[tf-manual-legacy]`: `Runtime::manual()`, one application thread that loops `poll()` (sleeping 1 ms
when nothing ran), `connectHttp(HttpClientOptions{enableLegacyHttpSseFallback=true, enableGetListen=false})` against
the legacy `MiniPeer`, `initialize()` from the main thread. Control `[tf-manual-modern]`: Streamable HTTP peer.

**Command.** As F1 (`S/run_tf.log`; before/after in `S/mutate_tf_<build>.log`).

**Observed.**

| Build | `[tf-manual-legacy]` | `[tf-manual-modern]` |
|---|---|---|
| Release | 3/3 stall: `initialize within 10 s: pending; poll() calls that returned in the next 500 ms=0, poll thread inside poll()=1; peer saw: [POST /mcp initialize]`, then `the poll thread did not leave poll() within 3 s; Client::stop() from another thread returned after 0 ms; initialize then: error(Client stopped before response was received.); poll thread left poll() 3 s later=0` | 3/3 pass: `success; poll() calls that returned in the next 500 ms=350` to `366` |
| ASan+UBSan | 3/3 stall, same lines, no report | 3/3 pass |
| TSan | 3/3 stall, same lines, no report | 3/3 pass |
| each build, `client.cpp` of `56f5903` | 3/3 pass: `success; poll() calls that returned in the next 500 ms=348` to `362` | |
| each build, `client.cpp` of `1bff34c` | 3/3 stall, same lines | |

Sample: the poll thread sits in `Runtime::poll()` -> ... -> `SendOperation::sendLegacy(bool)::lambda` ->
`Impl::beginLegacyFallback` -> `runBlocking<...executeBlocking...>` -> `WaitingCaller::wait()`
(`S/logs/sample_tf-manual-legacy_*.txt`).

**Consequence.** The application's `poll()` never returns and nothing of that runtime runs again; `Client::stop()`
returns, the driving thread stays parked. Conditions: `Runtime::manual()`, `Client::connectHttp(HttpClientOptions)`
with the legacy fallback enabled, a legacy peer. Same root cause and direction as F1.

## Step 2: `pump()`

[read-only unless named]
- No lost wake-up: `wait()` and `waitWithThread()` add the waiter under the mutex and then call `pump()`; `gone()`
  clears its flag under the mutex and then calls `pump()` (`:525-552`, `:594-601`). A `pump()` that finds the loop
  running sets `repump_`, and the loop returns only when, under the mutex, nothing is callable and `repump_` is unset
  (`:635-639`). So a waiter added while the turn is free, or a turn given up while waiters wait, is always seen.
- No waiter called twice: `withThread_` is swapped out and `waiting_.front()` popped under the mutex; a waiter is added
  again only by its own work when that finds the turn taken again.
- No spin: the loop goes round only after it called someone or after a `pump()` call set `repump_`. A called waiter
  never runs work inline: `CallerDriver::user()` hands it to the waiting thread's queue, `RuntimeDriver::user()` posts.
- No nesting: the `pumping_` gate. Taken out, the N2 test crashes in all three builds (step 5).
- Never two holders: `taken_` is set under the mutex by `tryTake()` only; one `Token` per turn. Barging thread waiters
  and a woken waiter race through `tryTake()`, and the loser waits again. `[tf-legacy-mix]` (3 application threads x 60
  synchronous legacy sends and 120 runtime-driven legacy requests on one blocking thread, both turns nested) 3/3 per
  build `synchronous sends ended 180 of 180 (threw 0), runtime-driven requests answered 120 of 120 (success 120);
  executor overlaps=0`; `[fx-queue-shutdown]` 3/3 per build `most executor calls at once=1`. [reproduced]
- The `Wake` of work without a thread is released when the posted handler is destroyed: after it ran, when a shut-down
  runtime drops it, or when the post throws (`runInTurnAgain()` catch). It stays held only while an executor keeps the
  handler without running or destroying it (a manual runtime nobody polls). `[tc-waiters-shutdown]` 3/3 per build
  `1000 calls waited for the turn; callbacks after stop()=1001 of 1001`. [reproduced]

## Step 3: stalls of the kind of T1 and N1

- T1 shapes with the executor turn: closed (T1 row). The legacy fallback with a user `RequestExecutor`, one blocking
  thread, concurrent runtime-driven and synchronous sends: `[tf-legacy-sync-wake]`, `[tf-legacy-future-handler]`,
  `[tf-legacy-sync-alone]`, `[tf-legacy-mix]` pass 3/3 per build. A legacy send that holds the legacy turn and waits for
  the executor turn waits with its thread (a thread waiter), and the executor turn is held only while an executor runs.
- N1: `[fx-legacy-deadlock]`, `[fx-legacy-two-threads]`, `[fx-legacy-alone]` 3/3 per build `initialize within 10 s
  after the 404: success` (`S/rerun_fixcheck.log`).
- New shapes with the built-in executor: F1 (threaded runtime) and F2 (manual runtime).

## Step 4: the legacy send against `1bff34c`

The three `Impl` functions are those of `1bff34c` (R3 row). `SendOperation::sendLegacy()` differs in the turn handling
only: `OneAtATime::run(piecesGoToDriver(), guarded(...))` became `runInTurn(legacyTurn, TurnWork)`. The `ended` check
and the catch that calls `fail()` moved from `guarded()` into `runInTurn()` (same effect). The one difference beyond
the waiting: a send that throws gives the turn up before `fail()` delivers its failure (`1bff34c` delivered it inside
the turn) (Q1). F1 and F2 reproduce with `client.cpp` of `1bff34c` too; `56f5903` did not have them.

## Step 5: do the two tests fail without their rule?

`BUILD_KEY=<build> RUNS=3 python3 S/mutate.py <mutant>`; control = the same relink without the mutant object, 3/3 pass
in every row.

| Test | Rule taken out (mutant) | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| http client: a synchronous call is not kept waiting by an executor call that waits for a thread of the runtime | work whose thread waits joins the queue of work without a thread (`if (false && self->driver->hasThread())`, `rule-b-queue`) | 3/3 fail `CM-ABANDON: a synchronous call waited for an executor call that waited for the thread the synchronous call was made on` | 3/3, same | 3/3, same |
| same test | `pump()` calls thread waiters only when no `Wake` is held and no waiter without a thread is due (`rule-b-fifo`) | 3/3 fail, same line | 3/3, same | 3/3, same |
| same test | `client.cpp` of `56f5903` (`client-56f5903`) | 3/3 fail, same line | 3/3, same | 3/3, same |
| same test | `pump()` skips thread waiters while a `Wake` is held (`rule-b-wake`) | 3/3 **pass** | not run | not run |
| http client: executor calls that wait for their turn end when the runtime is shut down | `pump()` nests again (`if (false && pumping_)`, `pump-nests`) | 3/3 fail `rc=-10` (SIGBUS) | 3/3 fail `AddressSanitizer: stack-overflow ... T4` (2 runs then `CM-ABANDON: Runtime::shutdown() did not return ...`, 1 run `http_client_model_test.cpp:1319: FAILED`) | 3/3 fail `rc=-4`, no output |
| same test | `client.cpp` of `56f5903` | 3/3 pass | 3/3 pass | 3/3 pass |

Both tests fail without their rule. `rule-b-wake` is an equivalent mutant for the test's sequence, not a gap: the
thread waiter is swapped out in the same pass of `pump()` that wakes the runtime-driven waiter, before `waking_` is
set. The N2 test passes with `56f5903` because `56f5903` already had the `pumping_` gate (the rule it guards).

## Remarks

- Q1 (R2, step 4) A legacy send that fails gives the legacy turn up before its failure is delivered: the `Turn`
  argument dies while the exception leaves `(*work)(std::move(turn))`, before the catch of `runInTurn()` calls `fail()`
  (`client.cpp:2004-2008`, `:2019-2022`); a send that succeeds delivers inside the turn. The next legacy send can then
  end before the failure of the one before it is delivered. [read-only]
- Q2 The legacy turn is held while the completion of a successful legacy send is delivered (`complete()` inside the
  work), as in `1bff34c`. A synchronous send of the same client made from that delivery would wait for the turn its own
  thread holds. The SDK's one synchronous send made from a send completion is the follow-up cancel of a listen (R4); I
  did not trace whether a listen can run over the legacy transport. [read-only]
- Q3 The endpoint GET of `beginLegacyFallback()` has no cancellation (`client.cpp:1317`, as in `1bff34c`; `56f5903` set
  it): a peer that never answers that GET keeps the thread and the legacy turn past `Client::stop()`. [read-only]
- Q4 `streamable_http_client_options.hpp:51-55` still says the executor calls are "serialized via an internal mutex".
  [read-only]
- Q5 `[tf-legacy-filter-two-clients]` stalls 3/3 in Release but 1/3 under ASan and TSan; counted for Release only. F1
  stands on `[tf-legacy-filter]` and `[tf-legacy-filter-t1]`, 3/3 per build each. [reproduced]

## What I did not look at

- `dnsResolver` as the trigger of F1 (read only: same `runAddressPolicy()` path as `addressFilter`), TLS endpoints, a
  hostname resolved by the system resolver (that path stays on the I/O executor and does not trigger F1).
- The token provider's 401 retry and `waitBeforeReconnect` inside a legacy send beyond reading (both run on the thread
  of the send, `client.cpp:2107`, `:2140`, `:1183-1192`); a legacy send driven by the raw synchronous
  `StreamableHttpClient` API without a `Client`.
- Whether `Runtime::shutdown()` actually hangs after F1/F2 (inferred from `runtime.hpp:72-74`, not run: the
  reproducers keep the runtime alive).
- Q2's listen over the legacy transport; R7 beyond the code path.
- Client core, stdio, server, auth, tasks, Windows paths, the teardown matrix, full test suites (only the named cases,
  through relinks), `build/linux-ci`, `build/cm-authoff`. Step 5 mutant `rule-b-wake` ran on Release only.
