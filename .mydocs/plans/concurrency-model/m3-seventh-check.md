Verdict: OPEN

# Gate M3: narrow check of two commits (`6801ad1`, `165f453`)

Reviewer: M3SeventhCheck (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `165f453`, `git status` empty.
Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan). Their
`libmcp_sdk.a` were written 16:24:37 / 16:26:31 / 16:28:35, after the newest product source (`client_core.cpp`
16:24:24); the test objects of `http_client_model_test.cpp` and `client_model_test.cpp` 16:20-16:29 (sources 16:17).

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-seventh/` (nothing else written):

- `S/m3_close.cpp` (binaries `S/mc_{release,asan,tsan}`): `tmp/m3-close/m3_close.cpp` of the last check, only the
  path of its stack samples changed, relinked against the current builds.
- `S/s7.cpp` + `S/s7_common.hpp` (binaries `S/s7_{release,asan,tsan}`): new reproducers. `s7_common.hpp` is lines
  1-513 of `m3_close.cpp` (helpers, scripted peer of `tests/concurrency/cm_http_peer.hpp`). `s7.cpp` adds an in-memory
  transport (`MemPeer`, a copy of the `ScriptedPeer` of `tests/concurrency/client_model_test.cpp` with a `stop()` hook
  and answers from another thread). Public headers, Catch2, Boost.Asio only.
- `S/run_m3.py` (runner of the last check, `DIR` changed; `M3_SRC=s7.cpp M3_BIN=s7` selects the new file),
  `S/mutate.py` (mutation runner of the last check, `SCRATCH` and mutant list new), `S/s7sum.py` (summaries).
- Logs: `S/run_mc_<build>.log`, `S/run_s7_<build>.log`, `S/mutate_<build>.log`, `S/mutate_d1_<build>.log`,
  `S/mutate_b1_<build>.log`; per run `S/logs/*`, `S/mutants/*`; stack samples `S/logs/sample_*.txt`;
  `S/s7_runs_summary.txt` (`python3 s7sum.py runs run_s7`). `python3 s7sum.py mutants`, `python3 s7sum.py sanitizers`.
- No ASan/UBSan report and no TSan data race or lock report in any log. TSan reports only `thread leak` at `_Exit` in
  runs that abandon on purpose (rc 66 instead of 77: the D1 stalls and the stalls of the B1 mutant).

Commands (from `S`):
- `MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --builds <build> --runs 3 --timeout 150 <20 mc tags>` -> `run_mc_<build>.log`
- `M3_SRC=s7.cpp M3_BIN=s7 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --builds <build> --runs 3 --timeout 90 $(< s7tags.txt)` -> `run_s7_<build>.log`
- `CONTROL=0 BUILD_KEY=<build> RUNS=3 python3 mutate.py control-http control-client control-r8 ends-stream-out longlived-out listen-opened-out rd-no-frame pause-cancel-out pause-after-stop timeout-ignored-http timeout-ignored-client unfinished-not-waited returns-false serial-out serial-not-passed second-stop-returns-h2` -> `mutate_<build>.log`
- `BUILD_KEY=<build> RUNS=3 REPRO_BIN=s7 python3 mutate.py second-stop-returns` -> `mutate_d1_<build>.log`;
  `BUILD_KEY=<build> RUNS=3 REPRO_BIN=mc python3 mutate.py mc-ends-stream-out` -> `mutate_b1_<build>.log`

## B1 and the remarks of the last check

| Item | Status | Evidence |
|---|---|---|
| B1 (`Client::stop()` waits for the server's answer to a listen over a transport of the application) | closed | [reproduced] `[mc-app-stop-withheld]`, `[mc-app-timeout-withheld]`, `[mc-cancel-app]`, `[mc-app-stop-withheld-late]` and the controls `[mc-sdk-stop-withheld]`, `[mc-app-*-noserial]`, `[mc-cancel-http]`, `[mc-cancel-attachpreset]`, `[mc-cancel-legacy]`: 3/3 pass per build. Over the application transport: `stop() 0 ms`, `listen connection closed by the client=1`, `notifications/cancelled=0`, `server subscriptions active 1.5 s later=0`; the listen with a 500 ms timeout `threw after 500..505 ms`. With `6801ad1` taken out (`mc-ends-stream-out`) `[mc-app-stop-withheld]` stalls again (see Step 6). The break attempts of Step 1 found nothing. |
| R1 (untested promise: `stop()` waits for `reconnectDelay`) | closed | [reproduced] new test "stop waits for a call of reconnectDelay that is in progress" fails 3/3 per build under `rd-no-frame` (`:986`) |
| R2 (what the rewritten `ebcb4e3` tests guard) | open (not addressed) | [read-only] neither commit touches `tests/ext_framework_defects_test.cpp`. The new transport test "notifications/cancelled for a subscriptions/listen in flight ..." guards the end of the stream at the transport level. |
| R3 (dead-looking `isCurrentRun()` check) | open (unchanged, harmless) | [read-only] `streamable_http_client_transport.cpp:591` unchanged |
| R4 (spurious report after stop/start) | closed | [reproduced] `[mc-loop-restart-close-nodelete]`: `reports naming 'terminated'=0` in 30 rounds, 3/3 per build (last check: 24..29). New test "a run opens its listen stream ..." fails 3/3 per build under `listen-opened-out` (`:1090`) |
| R5 (SDK server keeps a listen cancelled by `notifications/cancelled` open) | closed for the SDK's HTTP transport | [reproduced] the stream is now ended instead: `[mc-cancel-app]` all four ways `server subscriptions active 1.5 s later=0`, 3/3 per build. The server side for other transports was not looked at. |
| R6 (`attachTransport()` needs the revision preset) | documented as stated | [read-only] `streamable_http_client_transport.hpp:39-41`; `[mc-cancel-attachpreset]` 3/3 per build |
| R7 (wording of `HttpClientOptions::reconnectDelay`) | documented as stated | [read-only] `http_client_options.hpp:75-78`, `CHANGELOG.md:28-29`; `client_core.cpp:512` (`config.runtime = runtime_`), `header_utils.hpp:36` (1000 ms) |
| R8 (no cap at 0, pause not cancelled by `stop()`) | closed in the code, untested | [reproduced] `stop()` cancels the pause (`streamable_http_client_transport.cpp:170`, `:181-190`), `continueListenLoopAfter()` starts none for a taken run (`:689-698`). Both mutants pass every test (N6). `[mc-rd-max-nolimit]` unchanged (`stop() 0..1 ms`, `~Runtime 0 ms`). The 49.7-day cap at 0 stays (now harmless). |
| R9 (CHANGELOG "Unreleased" wording) | open (unchanged) | [read-only] `CHANGELOG.md:138-144` vs `:348-353` |
| R10 (`F1-N-645` section 2) | open (unchanged) | [read-only] |

## D1 (blocking): two `stop()` calls of the SDK's HTTP transport wait for each other

Code (`165f453`, `src/transport/streamable_http_client_transport.cpp`):
- `stopUntil()` (`:155-234`): a call that finds the run already taken (`run == nullptr`) no longer returns. It takes
  `ending = unfinished_` (`:173`), which the first call has set to the same run, and waits like the first one:
  `deliveries.joinUntil()` of that run (`:205-209`), then `waitForHookCalls()` (`:210`). At `ebcb4e3` the second call
  returned at once (`if (run == nullptr) return;`, old `:168-171`).
- `AsyncScope::join()` exempts only frames of threads that are joining the same scope. `reconnectDelay` runs inside a
  `deliveries` frame (`askReconnectDelay()`, `:672-678`; so do the inbound handler `:492-494` and the transport's
  error reporter `:378-380`). A `RequestExecutor` runs inside a `hookCalls` frame (`client.cpp:2301-2303`; so do the
  token provider `:2177`, `:2210` and `waitBeforeReconnect` `:2342`).
- So when one `stop()` is made inside a `deliveries` frame and another inside a `hookCalls` frame, each waits in one
  scope for the frame the other holds in the other scope: the one in `reconnectDelay` waits in `waitForHookCalls()`
  for the executor call, the one in the executor waits in `deliveries.join()` for the `reconnectDelay` call. Either
  order.
- Both places are documented: `streamable_http_client_options.hpp:48-49` ("The transport's stop() waits for a call
  that is in progress and may be made from inside it", `reconnectDelay`), `:58-59` ("a stop() that a RequestExecutor
  makes under `serializeExecutorCalls` ... returns after this timeout"). `Client::stop()` is not affected:
  `isCalledBy()` (`client_core.cpp:724`) keeps a second call made inside the transport away from the transport.

Reproducer (`S/s7.cpp:54-138`, `runTwoStops()`): `makeStreamableHttpClientTransport()` over `HttpClientRuntime`
against a peer whose GETs fail; `initialize` + `notifications/initialized` start the listen loop; its first failure
calls `reconnectDelay`, which waits until a `send("test/block")` on another thread is inside the `RequestExecutor`;
then one of the two calls the transport's `stop()`, the other one 100 ms later.

| Tag | Release | ASan+UBSan | TSan |
|---|---|---|---|
| `[s7-two-stops-hook-first]` (`reconnectDelay` first) | 3/3 stall: `after 10000 ms: stop() inside reconnectDelay returned=0, stop() inside the RequestExecutor returned=0` (rc 77) | 3/3 same | 3/3 same (rc 66) |
| `[s7-two-stops-executor-first]` (executor first) | 3/3 same | 3/3 same | 3/3 same (rc 66) |
| control `second-stop-returns` (the `ebcb4e3` behaviour: `if (run == nullptr) return true;` in a private copy) | 3/3 pass: hook first `102/0 ms`; executor first `0/2105..2108 ms` (the documented DELETE timeout) | 3/3 pass | 3/3 pass |
| `[s7-two-client-stops]` (the same with `Client::stop()`) | 3/3 pass `105 / 0 ms` | 3/3 `104 / 0 ms` | 3/3 `101..105 / 0 ms` |

Sample (`S/logs/sample_s7-two-stops-hook-first_52197.txt`, the same in every stalled run): the blocking thread is in
`retryListenLoopLater` -> `runTwoStops::$_0` (`reconnectDelay`) -> `StreamableHttpClientTransport::stopUntil` ->
`AsyncScope::joinUntil` -> `join()` -> `__psynch_cvwait`; the sending thread is in `StreamableHttpClient::send` ->
`Operation::callBlockingExecutor` -> `runTwoStops::$_1` (executor) -> `stopUntil` -> `joinUntil` -> `join()`.

Consequence: a transport used on its own, or given to `attachTransport()` while the application also keeps it, hangs
for good in `stop()`, and with it the listen loop's blocking thread and the thread that sends (the destructor of the
transport calls `stop()` too). The second `stop()` waiting is what the H2 test ("stop with a timeout returns false
... and the next stop waits for the call") needs: with the `ebcb4e3` behaviour it fails 3/3 per build
(`second-stop-returns-h2`, `:1047`). So a fix has to keep the wait of a later `stop()` but not make a call that is
itself inside a `deliveries` or `hookCalls` frame wait for the other scope (for example: a call made inside a frame
of either scope that finds the run taken returns, as `Client::stop()` does through `isCalledBy()`).

## Step 1: B1 again, and attempts to break the fix

All [reproduced], 3/3 per build pass with the same observation unless named; transport-level cases use a 2026-07-28
scripted peer (`S/s7.cpp`, `listenPeerScript`), `serializeExecutorCalls = true` unless named.

| Probe (tag) | Observed |
|---|---|
| B1 reproducers of the last check | see the table above |
| cancel twice while the answer is withheld, then once after the listen ended (`[s7-cancel-twice]`) | `cancel 1: 0 ms, cancel 2: 0 ms; listen send failed; closed by client=1; posted while in flight=0; cancel after it ended: 0 ms, posted then=1` |
| cancel from inside the live message handler of the listen (`[s7-cancel-inside-live]`) | `returned after 0 ms; listen send failed; closed by client=1; posted=0` |
| cancel racing the response head, 60 rounds, head delay and cancel time random 0..3 ms (`[s7-cancel-race-head]`) | `listen send failed=60, still pending 5 s after the cancel=0; longest cancel 0 ms; closed by client=60; posted=0` |
| two listens cancelled at once from two threads, streams open / answers withheld (`[s7-cancel-two]`) | `cancels 0 / 0 ms; listen sends failed / failed; closed by client=2; posted=0` (both) |
| no revision in the header state (2025-11-25 / legacy) (`[s7-cancel-legacy]`) | `posted=1; closed by client=0; listen send pending` (nothing swallowed) |
| cancel naming another id while a listen is in flight (`[s7-cancel-ordinary]`) | `posted=1; listen 7 closed by client=0` |
| 2025-11-25 through every client wiring (`[mc-cancel-legacy]`) | as in the last check: listen unavailable, nothing on the wire |

[read-only] A cancel for a listen whose `SendOperation` has not registered its lease yet is posted
(`endsStreamOfCancelledRequest()` remembers nothing, `client.cpp:1898-1941`) and the listen is not ended. Through
`Client` this needs an application transport that reorders sends; the SDK's `asyncSend()` registers the lease before it
returns. A reused id: only `longLived` entries match (`:1919`); an ordinary request with the id of a listen in flight
would be a duplicate JSON-RPC id. Server side [read-only]: `Server::handleNotification()` (`server.cpp:612-622`) cancels
a subscription by id when it gets the notification; over Streamable HTTP the end of the stream now ends it
(`[mc-cancel-app]` active 0), so nothing on the server depends on the notification there.

## Step 2: R4 and R8 (stop/start rounds)

[reproduced], 3/3 per build pass: `[mc-loop-restart-hold|fail|close|close-nodelete|mix]` (30 rounds each):
`rounds whose handshake opened no GET=0, GETs while stopped=0, reports while stopped=0`; reports only for real
failures (fail: 38..42 for 39..42 GETs). `[mc-loop-stop-race]` (zero-pause `reconnectDelay`, `stop()` from another
thread while the loop spins, so the pause timer's handler is often queued at `stop()`/`start()`): 807..1028 GETs per
run, `GETs while stopped=0`, `reports while stopped=0`, longest `stop()` 4 ms. No run issued a GET after `stop()`
returned; no new run missed its first GET.

## Step 3: `Client::stop(timeout)`

[reproduced], 3/3 per build with the same values (ms within a few):

| Probe (tag) | Observed |
|---|---|
| idle client, `stop(0)`, `stop(-5 ms)`, `stop(1 ms)` (`[s7-timeout-zero]`) | `true after 0 ms`; `stop(0)` again `true` |
| inside a request handler, a notification handler, a response callback (`[s7-timeout-inside]`) | `stop(200 ms) ... true after 0 ms` each |
| inside `reconnectDelay`, alone / with another thread in `stop()` (`[s7-timeout-inside-hook]`) | `true after 0 ms`; the other `stop()` 100..105 ms |
| `RequestExecutor` / token provider blocking at the deadline (`[s7-timeout-executor]`, `[s7-timeout-token]`) | `false after 101..105 ms; pending request then: error(Client stopped before response was received.); DELETEs after false=0; stop() then 400..405 ms, after the hook returned=1; DELETEs after it=0` |
| control: `stop(2000 ms)` true / `stop()` (`[s7-delete-control]`) | `DELETEs=1` / `DELETEs=1` |
| six threads: `stop(50)`, `stop(100)`, `stop()`, `stop(1000)`, `stop(0)`, `stop()` while a 400 ms handler runs (`[s7-timeout-multi]`) | `false 50`, `false 100`, `stop() 401..404 (after the handler returned)`, `true 401..404`, `false 0`, `stop() 401..404` |
| `false`, then the last handle dropped on another thread while the handler runs (`[s7-timeout-false-drop]`) | `stop(50 ms) false after 50 ms; dropping the last handle ... took 400..405 ms; handler had returned before the drop finished=1; handler then: client gone`; no sanitizer report |
| manual runtime polled by another thread, handler on the polling thread (`[s7-timeout-manual]`) | `false after 100..101 ms; stop() then 0 ms` |
| `true`, then a request and a notification delivered (`[s7-timeout-true]`) | `calls into the application after it=0` |
| second thread `stop(100 ms)` while the first `stop()` is in the `stop()` of an application transport that takes 800 ms and then delivers the answers it had (`[s7-second-timeout]`) | `false after 101..104 ms; at that moment: sendRequestAsync callback called=0, sendRequest future ready=0, transport running=1; later: callback got SUCCESS 698..701 ms after that return, future success` (N2) |

Unbounded `stop()` compared with `ebcb4e3` [read-only + reproduced]: the measurements of the last check are unchanged
(`[mc-rd-stop-during-hook]` 795..803 ms, `[mc-rd-stop-inside-concurrent]` 201..205 ms, `[mc-rd-stop-inside-transport]`
0 ms). What changed: a second `Client::stop()` now also calls the transport's `stopUntil()` (`client_core.cpp:730`,
harmless: it finds nothing left), the transport's own second `stop()` now waits (D1), and the pause is cancelled (R8).
Not tested: stdio, `Runtime::shutdown()` meanwhile, the error reporter and `waitBeforeReconnect` at the deadline (both
go through the waits covered above: the router queue and `hookCalls`).

## Step 4: the HTTP transport's `stopUntil()`

- Two `stop()` calls, one inside `reconnectDelay` (or the inbound handler or the transport's error reporter) and one
  inside a `RequestExecutor` (or the token provider or `waitBeforeReconnect`): D1.
- Two calls from outside, or both inside the same kind of frame: no wait for each other (both exempt in the same
  scope) [read-only]; `[s7-timeout-multi]`, `[mc-rd-stop-inside-concurrent]`, `[s7-two-client-stops]` pass.
- `stop(timeout)` false, `start()`, `stop()` [read-only]: reachable only through the private interface (a `Client` is
  not started again). `start()` moves `unfinished_` into `run_->before` (`:146-148`), `stopUntil()` walks the chain
  (`:205-209`). Through `Client` the next `stop()` waits: H2 test, `[s7-timeout-executor]`, `[s7-timeout-token]`.
- Session DELETE: not sent after `false`, as the header says, and not by the `stop()` that follows either
  (`DELETEs after it=0`; control 1) (N3).

## Step 5: `HandlerConcurrency::kSerial`

[reproduced], 3/3 per build with the same observation:

| Probe (tag) | Observed |
|---|---|
| 3 senders x 150 requests + 225 notifications + 100 `sendRequestAsync` callbacks, 4 handler threads (`[s7-serial-load]`) | `most calls inside at once=1; per-sender order kept=1; responses sent=450` |
| default `kConcurrent`, 4 handler threads, 12 requests (`[s7-concurrent-default]`) | `most handlers inside at once=4` (as before the commit) |
| serial handler waits for `sendRequest()` answered inside `send()` / 20 ms later from another thread (`[s7-serial-sendrequest]`) | `success after 0 ms` / `success after 24 ms` |
| `stop()` from another thread, requests 2..4 and notifications 1..2 queued behind a blocking handler (`[s7-serial-stop-queued]`) | `stop() returned after 301..305 ms; calls in order: r1,r1-returns,r2,n1,r3,n2,r4; calls after stop() returned: none; responses sent: ` (none: the transport is stopped before the wait) |
| `stop()` inside request 1 with the same queue (`[s7-serial-stop-inside]`) | `stop() ... returned after 0 ms; calls in order: r1,r1-returns,n1,n2; calls after that stop() returned: r1-returns,n1,n2` (requests 2..4 never run; N5) |
| `stop(100 ms)` with the same queue (`[s7-serial-timeout-queued]`) | `false after 100..101 ms; stop() then 0 ms; calls ...: r1,r1-returns,n1,n2` (no request handler started after false) |
| `handleRequest()` while a serial handler runs (`[s7-serial-handlerequest]`) | `success; most handlers inside at once=2; order=r1,r99` (N4) |
| request 1 drops the last handle with the queue behind it (`[s7-serial-drop-client]`) | `calls in order: r1,dropped(client gone=1)`; no sanitizer report |
| manual runtime polled by another thread (`[s7-serial-manual]`) | `order=1,2,3,4,n4,5,6,7,8; most inside=1; stop() 0 ms` |

[read-only] Task-augmented work goes through `router_.dispatchInbound()` (`client_inbound_handlers.cpp:146`), so it is
serial too. A serial handler that throws is answered by `runInboundHandler()` (`router.cpp:1950-1958`), unchanged.
Not tested: a runtime shut down with requests queued.

## Step 6: do the tests fail without their change?

Each mutant is a text edit of a private copy of one product source, compiled with the build's own command and linked
before the archives into a relink of the existing test objects. 3 runs per build. Controls (`control-http`,
`control-client`, `control-r8`: the same relink without a mutant) 3/3 pass per build for every case.

| Test (title start) | Mutant (what is taken out) | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| "http client: stop waits for a call of reconnectDelay ..." | `rd-no-frame` (hook outside the frame) | 3/3 fail `:986` | 3/3 | 3/3 |
| "http client: stop with a timeout returns false while reconnectDelay ..." | `timeout-ignored-http` (`stop(timeout)` = `stop()`) | 3/3 fail `:158` (did not return) | 3/3 | 3/3 |
| same | `unfinished-not-waited` (`ending = run`) | 3/3 fail `:1047` | 3/3 | 3/3 |
| same | `second-stop-returns-h2` (the `ebcb4e3` second call) | 3/3 fail `:1047` | 3/3 | 3/3 |
| "http transport: a run opens its listen stream ..." | `listen-opened-out` | 3/3 fail `:1090` | 3/3 | 3/3 |
| "http transport: notifications/cancelled for a subscriptions/listen ..." | `ends-stream-out` (`SendOperation::start()` posts) | 3/3 fail `:158`, `:2131`, `:2132` | 3/3 | 3/3 |
| same | `longlived-out` (every request treated as a listen) | 3/3 pass | 3/3 pass | 3/3 pass |
| "http transport: notifications/cancelled for a request whose answer is no stream ..." | `longlived-out` | 3/3 fail `:2176` | 3/3 | 3/3 |
| same | `ends-stream-out` | 3/3 pass (negative test) | 3/3 pass | 3/3 pass |
| "http client: stop returns while the server withholds the answer to a listen ..." | `ends-stream-out` | 3/3 fail `:158` | 3/3 | 3/3 |
| "client: with HandlerConcurrency::kSerial ..." | `serial-out` (router), `serial-not-passed` (client) | 3/3 fail `:2441` (`:2440` in some runs) | 3/3 | 3/3 |
| "client: stop with a timeout returns false while a request handler runs ..." | `timeout-ignored-client` | 3/3 abandon (rc 86) | 3/3 | 3/3 (run 1 `:2465`, `:2466`, `:2484`) |
| same | `returns-false` | 3/3 pass | 3/3 pass | 3/3 pass |
| "client: stop with a timeout returns true once ..." | `returns-false` (always false) | 3/3 fail `:2516` | 3/3 | 3/3 |
| R8: T3 "the pause that reconnectDelay chose ...", `[CM-P-103]`, `[CM-N-109]`, H1..H3 | `pause-cancel-out` (pause not cancelled), `pause-after-stop` (pause for a taken run) | 3/3 pass all | 3/3 pass all | 3/3 pass all (N6) |
| B1 reproducers `[mc-app-stop-withheld]`, `[mc-app-timeout-withheld]` (last check) | `mc-ends-stream-out` | 3/3 + 3/3 stall: `Client::stop() while the server withholds the answer to a listen did not return within 20000 ms` / `Client::stop() while listen() is stuck after its timeout did not return within 20000 ms` (rc 77) | 3/3 + 3/3 same (rc 77) | 3/3 + 3/3 same (rc 66) |

Result: every test the two commits added fails without its part of the change, as the commit messages say; the R8
part of `6801ad1` is guarded by no test.

## Step 7: the changed statements

- `client.hpp:105-114` (`kSerial`): one at a time, in order, one queue with notification handlers and response
  callbacks: as stated (`[s7-serial-load]`). Task work: as stated [read-only]. "may still wait for the future of
  `sendRequest()`": as stated (`[s7-serial-sendrequest]`). "Requests that wait in that queue when stop() is called are
  handled before it returns": as stated for `stop()` from another thread (their answers are not sent: the transport
  stops first, as with `kConcurrent`); not for `stop()` from inside a serial handler (N5). [reproduced]
- `client.hpp:120-121` (`handleRequest()` on the calling thread): as stated, also with `kSerial`, which it bypasses (N4).
- `client.hpp:316-326` (`cancelSubscription()`): as stated (`[mc-cancel-app]`). [reproduced]
- `client.hpp:445-457` (`stop(timeout)`): as stated for the call that stops the client (Step 3); "After false the
  session DELETE ... has not been sent": as stated, and it is never sent later (N3); the list of what the timeout
  does not bound matches `stopTransport()`, `terminateSession()` and `quiesceUntil()` [read-only]. Not as stated for a
  call that finds another `stop()` running (N2). [reproduced]
- `session_options.hpp:35-41`: as stated except `handleRequest()` (N4). [reproduced]
- `router.hpp:41-44`, `:160-163`, `router_options.hpp:52-55`: `dispatchInbound()` -> `enqueueCallback()`
  (`router.cpp:738-750`); `waitForActiveCallbacks(timeout)` -> `quiesceUntil()` (`:1296-1314`), which runs queued
  callbacks itself without a bound, as stated. [read-only]
- `streamable_http_client.hpp:57-61` (`send()`): as stated (Step 1). [reproduced]
- `streamable_http_client_transport.hpp:35-41`: as stated. The unchanged `stop()` bullet (`:47-49`) together with the
  documented `stop()` inside `reconnectDelay` and inside a `RequestExecutor` is broken by D1. [reproduced]
- `http_client_options.hpp:75-78`: as stated (R7). [read-only]
- `docs/quickstart_client.md:49`, `:52`, `docs/api_overview.md:23`: as `client.hpp`; "the client has stopped for
  everything else" does not hold for a second caller (N2).
- `CHANGELOG.md:28-29` (`reconnectDelay`): as stated. `:30-34` (`stop(timeout)`): N2, N3. `:35-38`
  (`HandlerConcurrency`: "the request handlers of a `Client` ... run one at a time"): N4. `:39-40`
  (`waitForActiveCallbacks(timeout)`): as stated. `:94-99` (Fixed, listen cancel): as stated, including "the SDK's
  server kept the stream open" (now active 0). `:143-144` (Removed, amended): as stated. [reproduced]
- Private `http_client_transport.hpp:46-51` (`stopUntil()`: "The next stopUntil() or stop() waits for the call"): as
  stated (H2 under `unfinished-not-waited`), and D1 follows from that wait.

## Remarks

- N2 (a second `stop(timeout)` gives up before anything has stopped). `stopUntil()` of a call that is not the first
  returns false as soon as `stopWork_.joinUntil(deadline)` times out (`client_core.cpp:730`), while the first call may
  still be inside `stopTransportAndRequests()` (in the `stop()` of an application transport, which the timeout does
  not bound, or waiting for a hook). Then the transport still runs, pending requests are still pending, and an answer
  that arrives is delivered as a success: `[s7-second-timeout]` 3/3 per build (`transport running=1`, `callback got
  SUCCESS 698..701 ms after that return`). `client.hpp:448-450` says that after false "the transport and the session
  have stopped then as well, every pending request has been answered with an error". No request handler starts (the
  scope is closed and the call sweeps the inbound requests), so I count it as a statement defect, not a callback the
  header forbids. [reproduced]
- N3 (no session DELETE after a `stop(timeout)` that returned false, ever). The later `stop()` waits for the call and
  returns without `terminateSession()` (`run == nullptr`, `streamable_http_client_transport.cpp:229-232`):
  `[s7-timeout-executor]`, `[s7-timeout-token]` `DELETEs after it=0`, control 1. The header says only "has not been
  sent"; the server keeps the session until it expires it. [reproduced]
- N4 (`kSerial` does not cover `handleRequest()`). `Client::handleRequest()` -> `Router::dispatchRequest()` runs the
  handler inline (`router.cpp:689-696`), so it overlaps a serial handler (`[s7-serial-handlerequest]`: 2 inside).
  `client.hpp:120` says so; `session_options.hpp:35-38` and `CHANGELOG.md:35-38` say all request handlers of a client
  run one at a time. [reproduced]
- N5 (`stop()` from inside a serial handler gives the queued requests up). Requests queued behind the handler are
  answered with an error and never handled; notifications queued behind it run after that `stop()` returned
  (`[s7-serial-stop-inside]`). The notifications follow the existing rule ("nor for callbacks queued behind that
  one"); the sentence "Requests that wait in that queue when stop() is called are handled before it returns" does
  not cover this case. [reproduced]
- N6 (R8 untested). `pause-cancel-out` and `pause-after-stop` pass every listen-loop and new test 3/3 per build. The
  effect is not visible through the public API except that a cancelled pause no longer keeps its `Run` until the
  timer fires. [reproduced]
- N7 (`kSerial` and `stop()`): queued requests are handled, but their answers and the answer of the handler that was
  running are dropped, because the transport is stopped before the wait (`[s7-serial-stop-queued]`: no response sent).
  Same as with `kConcurrent`; "handled" in `client.hpp:113-114` means the handler ran. [reproduced]

## What I did not look at

- Windows, `build/linux-ci`, `build/cm-authoff`; full test suites (only the named cases, through relinks).
- The code before the commits was not built: every "at `ebcb4e3`" statement is [read-only], except the mutant
  `second-stop-returns`, which restores only the early return of the second `stop()`.
- stdio (`StdioClientOptions` shutdown under `stop(timeout)`), `Runtime::shutdown()` while `stop(timeout)` runs or with
  serial requests queued, the error reporter and `waitBeforeReconnect` blocking at the deadline, TLS.
- D1 with the inbound handler, the transport's error reporter, the token provider or `waitBeforeReconnect` as one of
  the two places (same code path [read-only]; not run).
- Typed methods (`callTool()` with input-required rounds) inside a serial handler; `sendRequestAsync()` awaited inside
  a serial handler (documented as held back).
- The server side beyond `Server::handleNotification()`; an application transport that does not wrap the SDK's HTTP
  transport.
