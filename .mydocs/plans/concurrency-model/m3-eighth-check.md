Verdict: OPEN

# Gate M3: narrow check of one commit (`9d37ee1`)

Reviewer: M3EighthCheck (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `66cc0fd` (= `9d37ee1` + the report of the seventh
check), `git status` empty before this check; afterwards only this report is new (untracked).
Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan). Their
`libmcp_sdk.a` were written 17:35:12 / 17:36:50 / 17:39:38, after the newest product source of `9d37ee1`
(`client_core.cpp`, `streamable_http_client_transport.cpp` 17:34:52); the test objects of `http_client_model_test.cpp`
and `client_model_test.cpp` 17:33:18..17:40:54, after their sources (17:29:02, 17:29:56).

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-eighth/` (nothing else written):

- `S/s7.cpp`, `S/s7_common.hpp`, `S/run_m3.py`, `S/mutate.py`, `S/s7sum.py`, `S/s7tags.txt`: copies of
  `tmp/m3-seventh/` (only the path of the stack samples, `DIR`/`SCRATCH` and the mutant list changed; `mutate.py` also
  takes `(label, [args])` cases so that Catch2 sections run alone). Binaries `S/s7_{release,asan,tsan}`.
- `S/s8.cpp` (binaries `S/s8_{release,asan,tsan}`): 42 new reproducers. Public headers, the scripted HTTP peer of
  `tests/concurrency/cm_http_peer.hpp`, the in-memory transport `MemPeer` of `s7.cpp`, Catch2. `S/s8tags.txt` lists the
  tags, `S/s8sum.py` summarizes runs (every number of the OBSERVED lines as min..max over the runs).
- Logs: `S/run_s7_<build>.log`, `S/run_s8_<build>.log` (38 tags), `S/run_s8task_<build>.log` (3 tags),
  `S/run_s8drop_<build>.log` (1 tag), `S/mutate_<build>.log`, `S/mutate_repro_<build>.log`; per run `S/logs/*`,
  `S/mutants/*`; stack samples `S/logs/sample_*.txt`; summaries `S/s7_runs_summary.txt`, `S/s8_runs_summary.txt`,
  `S/mutants_summary.txt`, `S/sanitizers_summary.txt`; `S/product.diff`, `S/tests.diff`, `S/statements.diff`
  (`git show 9d37ee1 -- ...`).
- No ASan/UBSan report and no TSan data race or lock report in any log. TSan reports only `thread leak` at `_Exit` in
  runs that abandon or exit on purpose after a stall (rc 66 instead of 77/86): the B1 stalls, `d1-out`,
  `d1-no-before-walk-repro`, and `[s8-gaveup-inside-returns]` against the transport of `165f453`.

Commands (from `S`; `<b>` = release, asan, tsan, the three builds run in parallel; 3 runs per build each):
- `M3_SRC=s7.cpp M3_BIN=s7 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --builds <b> --runs 3 --timeout 90 $(< s7tags.txt)` -> `run_s7_<b>.log`
- `M3_SRC=s8.cpp M3_BIN=s8 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --builds <b> --runs 3 --timeout 90 <tags>` -> `run_s8_<b>.log`, `run_s8task_<b>.log`, `run_s8drop_<b>.log`
- `BUILD_KEY=<b> RUNS=3 CONTROL=0 python3 mutate.py control-http control-client d1-out d1-no-before-walk n3-out n2-out n2-out-http n5-out` -> `mutate_<b>.log`
- `BUILD_KEY=<b> RUNS=3 REPRO_BIN=s8 python3 mutate.py d1-no-before-walk-repro n5-out-repro transport-165f453-repro` -> `mutate_repro_<b>.log`
- `python3 s8sum.py run_s7` / `run_s8 run_s8task run_s8drop`, `python3 s7sum.py mutants`, `python3 s7sum.py sanitizers`

## D1 and the remarks of the last check

| Item | Status | Evidence |
|---|---|---|
| D1 (two transport `stop()` calls inside calls of different kinds wait for each other) | closed | [reproduced] `[s7-two-stops-hook-first]` 3/3 pass per build `101..110 / 0 ms`; `[s7-two-stops-executor-first]` 3/3 `0 / 2106..2117 ms` (the documented DELETE timeout, `streamable_http_client_options.hpp:58-59`); `[s7-two-client-stops]` 3/3 `100..111 / 0 ms`. The places the last check did not run, both orders, and three stops: all pass 3/3 per build (Step 1). Without the early return (`d1-out`) the new test abandons 3/3 per build (Step 6). The walk over `Run::before` is needed (`[s8-before-ex-first]` stalls 3/3 per build without it) but no test guards it (N13). |
| N2 (a second `stop(timeout)` gives up before anything has stopped) | documented as stated | [reproduced] `[s7-second-timeout]` 3/3 per build `false after 100..107 ms; callback called=0, future ready=0, transport running=1; later SUCCESS 695..703 ms after`; `client.hpp:455-457` now says so. "Changed nothing" holds [read-only]: `beginStop()` only copies `transport_` when `stopStarted_` (`client_core.cpp:606-613`), `isCalledBy()` reads, a timed `AsyncScope::join()` unmarks the joining thread before it returns (`async_scope.cpp:414-440`). A third `stop()` waits correctly (Step 4). No test guards the change (N14). |
| N3 (no session DELETE after a `stop(timeout)` that gave up) | closed for the case of the last check; N9, N10, N15 remain | [reproduced] `[s7-timeout-executor]` `DELETEs after it=1` (last check 0), H2 test asserts it and fails without the change (Step 6). Exactly once in every case of Step 3. With a token provider (`[s7-timeout-token]`, `[s8-delete-token]`) no DELETE is ever sent (N10, older code). |
| N4 (`kSerial` does not cover `handleRequest()`) | documented as stated on threaded runtimes; not on `Runtime::manual()` (N12) | [reproduced] `[s7-serial-handlerequest]` 3/3 `most handlers inside at once=2; order=r1,r99`; `[s8-handlerequest-manual-serial]` 3/3: on a manual runtime `handleRequest(99)` is queued behind the serial handler and runs on the polling thread. |
| N5 (`stop()` inside a serial handler gives queued requests up while the sentence said they are handled) | closed; the change introduces B1 | [reproduced] `[s7-serial-stop-inside]` 3/3 per build `calls: r1,r1-returns,n1,n2` (requests 2..4 never run, notifications after as documented); the sentence is gone; `client.hpp:428-430` says a request whose handler has not started is not handled. |
| N7 (queued requests handled but their answers dropped) | closed; the change introduces B1 | [reproduced] `[s7-serial-stop-queued]` 3/3 per build `calls: r1,r1-returns,n1,n2` (last check `r1,r1-returns,r2,n1,r3,n2,r4`), `responses sent:` none. |

## B1 (blocking, introduced by `9d37ee1`): `Client::stop()` made inside a RequestExecutor waits for good when the work of a task-augmented request has not started

Code:
- `Client::Core::stopTransportAndRequests()` now starts with `router_.abortUnstartedInboundRequests(...)`
  (`client_core.cpp:662`), before `stopTransport()` (`:669`) and before `session_->stop()` (`:681`).
- `sweepUnstartedInbound()` completes each swept entry inline on the stopping thread (`router.cpp:2044-2051`,
  `completeWith()` `:1219-1230`; the completion of task work has no executor).
- The completion of task work (`startTaskWork()`, `client_inbound_handlers.cpp:146-156`) calls
  `TaskReceiver::completeTaskWithResponse()`, which marks the task failed and calls the status observer
  (`tasks.cpp:1849-1855`). The client's observer sends `notifications/tasks/status` unless the session is stopped
  (`client_core.cpp:354-383`, check `:370`); the session is not stopped yet, so it calls
  `Session::sendNotification()` -> `transport->send()`, synchronously (`session.cpp:625-631`).
- With the SDK's HTTP transport and an application `RequestExecutor` under `serializeExecutorCalls` (the default),
  that send waits for the executor turn (`client.cpp:2241-2251`, `TurnTaking` `:486-495`). When `stop()` is made inside
  a call of that executor, the turn is held by the same thread: the send and with it `stop()` never return.
- Before `9d37ee1` the only sweep was `abortAllInboundRequests()` at the end of `stopUntil()`, after `session_->stop()`;
  the observer then returned early and nothing was sent.
- `stop()` inside a `RequestExecutor` is a documented use: `client.hpp:439-443`, `streamable_http_client_options.hpp:58-59`.

Reproducer (`S/s8.cpp`, `runTaskExecutor()`): `Client::connectHttp(StreamableHttpClientOptions, executor)` with
sampling and `tasks.requests.sampling.createMessage` declared, a sampling handler, a `test/act` request handler.
The server answers a `test/carry` request with an SSE body that carries three requests to the client: `g0`
(`test/act`, blocks), `s1` (task-augmented `sampling/createMessage`), `r1` (`test/act`, blocks). `kSerial`: `g0` is
released, `s1` creates the task and queues its work behind `r1`, `r1` blocks. `kConcurrent` with two handler threads:
`g0` holds one, `s1` runs on the other and posts its work behind `r1`. Then a `test/stopper` request reaches the
executor, which calls `Client::stop()`. `r1` is released 500 ms later.

| Tag | Release | ASan+UBSan | TSan |
|---|---|---|---|
| `[s8-task-swept-executor-stop]` (`kSerial`), variant `stop() inside the RequestExecutor` | 3/3 stall: `Client::stop() inside the RequestExecutor has not returned after 10000 ms; notifications/tasks/status POSTs=0; sampling handler calls=0; calls: g0,r1,r1-returns` (rc 77) | 3/3 same (rc 77) | 3/3 same (rc 66) |
| `[s8-task-swept-executor-stop-concurrent]` (`kConcurrent`) | 3/3 same (rc 77) | 3/3 same | 3/3 same (rc 66) |
| same two with the sweep taken out (`n5-out-repro`) | 3/3 pass: `stop() inside the RequestExecutor returned after 2000..2008 ms` (`kConcurrent` 2004..2005; the documented DELETE timeout), `tasks/status POSTed=0` | 3/3 pass (2002..2007 / 2006..2007 ms) | 3/3 pass (2000..2010 / 2002..2010 ms) |

Sample (every one of the 19 samples `S/logs/sample_s8-task-swept-executor-stop*_*.txt` shows it): the thread is in
`Operation::callBlockingExecutor` -> the case's executor -> `Client::Core::stop` -> `stopUntil` ->
`stopTransportAndRequests` -> `Router::abortUnstartedInboundRequests` -> `sweepUnstartedInbound` -> `completeWith` ->
the completion of `startTaskWork` -> `TaskReceiver::completeTaskWithResponse` -> `notifyStatusObserver` -> the observer
of `Client::Core::Core` -> `Session::sendNotification` -> `StreamableHttpClientTransport::send` ->
`StreamableHttpClient::send` -> `WaitingCaller::wait`.

Consequence: the application's executor call, the thread that runs it and every later `stop()`/destructor of the
client hang for good. [read-only] The same holds for `stop(timeout)` (the send is not bounded) and for the destructor
when the last handle is dropped inside the executor (`destroy()` -> `stop()`). Without the deadlock the same path still
changes `stop()`: see N16.

## B2 (blocking, older than `9d37ee1`, found in Step 7): the transport's `stop()` does not cover the inbound handler calls of `send()`

Code: `StreamableHttpClientTransport::send()` hands the messages of its exchange to `inboundMessageHandler_` on the
calling thread after `client_.send()` has returned (`streamable_http_client_transport.cpp:282-296`), outside any frame
of `deliveries` or `hookCalls`; `stop()` waits only for those (`:216-222`). The stop() bullet that `9d37ee1` rewrote
(`streamable_http_client_transport.hpp:47-49`) says stop() "returns only when no call of @p inboundMessageHandler ... is
in progress or will start"; `:23-25` says send() calls the handler on its thread. The code is from `bc06309`
(`git blame`).

Reproducer `[s8-send-inbound-after-stop]` (`S/s8.cpp`): `makeStreamableHttpClientTransport()`; `send(test/two)` on a
thread, the server answers with an SSE body holding a notification and then the response; the inbound handler blocks
on the notification; the case calls `stop()` from another thread, then releases the handler.

Observed, 3/3 per build (Release, ASan+UBSan, TSan) and the same against the transport source of `165f453`
(`transport-165f453-repro`, 3/3 per build): `stop() from another thread returned after 0 ms; inbound handler in progress
then=1; inbound calls: notifications/test/one,response; inbound calls that started after stop() returned: response;
send() returned`.

Consequence: the inbound handler is called after `stop()` returned (and was running while it returned); an
application that frees what the handler uses once `stop()` has returned uses it after free. Only the transport used on
its own with `send()`; a `Client` uses `asyncSend()`, whose deliveries are in frames.

## Step 1: D1 again, and the places the last check did not run

All [reproduced] with the SDK's transport over `HttpClientRuntime::execute()`, 3/3 pass per build unless named. Places of
the `deliveries` kind: `reconnectDelay` (failing GETs), the inbound handler (a message of an `asyncSend()` response, on
the handler strand), the error reporter (report of a failing GET). Places of the `hookCalls` kind: the `RequestExecutor`,
the token provider, `waitBeforeReconnect` (resume of a POST stream that ended without its answer). "x -> y": x calls
`stop()` first, y 100 ms later; both wait until both are inside.

| Probe (tag) | Observed (ms over 9 runs) |
|---|---|
| inbound handler -> executor / executor -> inbound handler (`[s8-pair-in-ex-d]`, `-h`) | `100..109 / 0`, DELETEs 1; `0 / 2102..2116`, DELETEs 0 |
| error reporter -> executor / reverse (`[s8-pair-er-ex-d]`, `-h`) | `104..111 / 0`, DELETEs 1; `0 / 2101..2121`, DELETEs 0 |
| reconnectDelay -> token provider / reverse (`[s8-pair-rd-tp-d]`, `-h`) | `101..109 / 0`; `0 / 101..109`; DELETEs 1 |
| reconnectDelay -> waitBeforeReconnect / reverse (`[s8-pair-rd-wb-d]`, `-h`) | `101..110 / 0`; `0 / 102..110`; DELETEs 1 |
| inbound handler -> token provider / reverse (`[s8-pair-in-tp-d]`, `-h`) | `101..110 / 0`; `0 / 101..110`; DELETEs 1 |
| error reporter -> waitBeforeReconnect / reverse (`[s8-pair-er-wb-d]`, `-h`) | `100..110 / 0`; `0 / 102..110`; DELETEs 1 |
| same kind: inbound handler -> reconnectDelay; token provider -> executor (`[s8-pair-in-rd]`, `[s8-pair-tp-ex]`) | `101..110 / 0`; `101..111 / 0`; DELETEs 1 |
| three: outside -> reconnectDelay -> executor (`[s8-three-outside-first]`) | inside ones `0 / 0`, outside `202..218`, DELETEs 1 |
| three: reconnectDelay -> outside -> executor (`[s8-three-outside-middle]`) | `203..218`, executor `0`, outside `101..110`, DELETEs 1 |
| three: executor -> reconnectDelay -> outside (`[s8-three-outside-last]`) | reconnectDelay `0`, executor `2103..2116`, outside `0` (N11), DELETEs 0 |
| three: inbound handler -> outside -> token provider (`[s8-three-in-out-tp]`) | `208..220`, token provider `0`, outside `102..110`, DELETEs 1 |
| `Run::before`: `Client::stop(100 ms)` false on an attached transport, `start()`, then executor of run 2 -> reconnectDelay of run 1 (`[s8-before-ex-first]`) | `false after 101..109 ms`; reconnectDelay `0`, executor `2103..2117`; DELETEs 0 |
| same, reconnectDelay of run 1 first (`[s8-before-rd-first]`) | `false after 100..108 ms`; `102..110 / 0`; DELETEs 1 |

DELETEs 0 in the rows where the executor's stop ends the run: the DELETE needs the turn the executor holds, as
documented (`streamable_http_client_options.hpp:58-59`); that session is never ended.

## Step 2: does the early return break a promise?

- `streamable_http_client_transport.hpp:47-51`: the new sentence covers a stop made inside a call "when another stop()
  is already ending the transport". The code returns at once whenever the run is already taken (`run == nullptr`,
  `streamable_http_client_transport.cpp:208-211`), also when no stop is running because an earlier `stop(timeout)` gave
  up (N8) and when that call is the destructor (N9).
- `streamable_http_client_options.hpp:48-49` ("The transport's stop() waits for a call that is in progress and may be
  made from inside it"): still true for a stop from outside; the early-returning stop waits for no other call, which the
  transport header now says for the case of another running stop. `:58-59`: observed as stated (Step 1).
  `http_client_options.hpp`: no statement about `stop()` beyond `:72-79` (by reference), unchanged and as stated.
- `client.hpp:426-443` (`stop()`), `:445-461` (`stop(timeout)`): `Client::stop()` keeps away from the transport when
  called inside its calls (`isCalledBy()`, `client_core.cpp:728`), so the early return is not reached through it;
  `[s7-two-client-stops]`, `[s7-timeout-inside-hook]` as before. Other reasons break them: B1 (`stop()` made inside a
  RequestExecutor never returns) and N16 (the timeout does not bound a send that `:458-461` does not list).
- Who keeps the transport alive [read-only]: a `stop()` call needs a reference held by its caller:
  `Client::Core::stopUntil()` holds `taken.transport` for the whole call (`client_core.cpp:601`, `:609`), an
  application holds its own `shared_ptr`; `reconnectDelay` runs while `askReconnectDelay()`'s caller holds `self`
  (`streamable_http_client_transport.cpp:690-697`); the inbound handler and the error reporter hold only the `Run` and
  copies of the handler (`:508-534`, `:409-416`); hook calls hold the client's `Impl`. So while another stop runs, the
  caller of the early-returning stop cannot destroy the transport; what it can free is application state that the
  other stop still uses: that stop still calls the RequestExecutor and the token provider for the DELETE after the
  early return. When no other stop runs (after a give-up), the application can destroy the transport inside a call:
  `[s8-drop-inside-inbound-ex-running]` 3/3 per build `transport destroyed inside the inbound handler=1 while the
  RequestExecutor call was in progress=1; asyncSend completed with error after the executor returned; DELETEs=0`, no
  sanitizer report [reproduced].

## Step 3 (N3): the session DELETE

[reproduced], 3/3 per build with the same values:

| Case (tag) | DELETEs |
|---|---|
| `stop(timeout)` false (executor blocking), next `Client::stop()` from outside (`[s7-timeout-executor]`) | after false 0, after it 1 |
| next stop from inside the same `reconnectDelay` that is still running (`[s8-delete-inside-same-hook]`) | it returns after 0 ms without taking `sessionEndOwed_`: 0 then, 0 500 ms after the hook returned, 1 after a later `stop()` from outside, 1 at the end |
| two transport `stop()` and one `Client::stop()` from outside at once (`[s8-delete-two-later]`) | 0 while the hook runs; each returns after 301..310 ms; 1 at the end |
| `start()` between, without / with a new `initialize` (sessions `s1`, `s2`) (`[s8-delete-start-between]`) | 1 `[s1]` / 1 `[s2]`; `s1` is never ended (N15) |
| the `Client` destructor as the next stop, hook released before / while dropping (`[s8-delete-destructor]`) | 1 / 1 (drop 0..1 ms / 301..311 ms) |
| the destructor made inside the inbound handler (the application drops its last references) (`[s8-delete-drop-inside-inbound]`) | 0, also 500 ms later (N9) |
| manual runtime polled by another thread, `stop()` / `stop(100 ms)` false then `stop()` (`[s8-delete-manual]`) | 0 / 0, as documented (`streamable_http_client_options.hpp:55-57`, `CHANGELOG.md:24-25`) |
| `connectHttp()` with a token provider: `stop()`, `stop(2000 ms)` true, control without provider (`[s8-delete-token]`) | 0, 0 (one token call each), control 1 (N10) |

## Step 4 (N2)

- `[s7-second-timeout]` as in N2 above. "This call has changed nothing": as stated [read-only].
- `[s8-second-timeout-third]` [reproduced], 3/3 per build: `second stop(100 ms) false after 100..108 ms (callback called
  then=0); third stop() returned 0 ms after the first; callback called when the third returned=1, got SUCCESS; handler of
  a request delivered after the false ran=0`. The first stop goes on (it runs the application transport's `stop()`,
  which delivers the pending answer as a success), the third waits for it.

## Step 5 (N5/N7): `abortUnstartedInboundRequests()`

[reproduced], 3/3 per build:

| Probe (tag) | Observed |
|---|---|
| `Router`, 4 handler threads, 300 rounds x 8 `dispatchInbound()`, sweep at a random 0..300 us, then `abortAllInboundRequests()`; `kConcurrent` / `kSerial` (`[s8-router-race-concurrent]`, `-serial`) | answered by the sweep 16..120 / 555..819; `handler ran for a request the unstarted sweep answered=0; completions not exactly once=0; handler ran twice=0` |
| one handler thread, handler 1 blocking, 2..5 behind it; a started handler; manual runtime, both concurrencies (`[s8-router-cases]`) | `sweep returned 4; handlers ran=1; 2..5:UNSTARTED`; started handler: `sweep returned 0, then abortAll returned 1`, its late answer dropped; manual: `sweep returned 3`, after polling `handlers ran=0` |
| `Client`, `kConcurrent`, one handler thread busy, requests 2..4 posted (`[s8-client-busy-concurrent]`) | `stop() 302..310 ms; calls: r1,r1-returns; after stop(): none` |
| `Client` on a manual runtime, requests not polled, `stop()`, then 50 polls; both concurrencies (`[s8-client-manual-poll-after-stop]`) | `calls=none` |
| `stop()` inside a serial handler (`[s7-serial-stop-inside]`) | see N5 |
| task work queued behind a serial handler, `MemPeer` (`[s8-task-swept-memory]`), `stop()` from another thread / inside `r1` | `sampling handler (task work) calls=0`; the client sent `notifications/tasks/status(failed)` during `stop()`; with the sweep taken out (`n5-out-repro`, 3/3 per build) none, and the task work ran when stopped from another thread (`calls=1`) |

[read-only] A swept entry cannot start: `sweepUnstartedInbound()` marks it `removed` under `mutex_`
(`router.cpp:2027-2042`), `startInbound()` checks `removed` and `start` under the same lock (`:1921-1928`); a started
entry has `start` reset and is left to `abortAllInboundRequests()`. A completion completes at most once
(`tryComplete`). Task work that is swept is completed with the sweep's error: the task becomes `failed` with "Client
stopped before the request handler started." (`tasks.cpp:1849-1853`) and its status is sent while the transport still
runs (B1, N16).

## Step 6: do the tests fail without their change?

Each mutant is a text edit of a private copy of one product source, compiled with the build's own command and linked
before the archives into a relink of the existing test objects (or of `S/s8_<build>.o`). 3 runs per build. Controls
(`control-http`: H2 and both H7 sections; `control-client`: C4; same relink without a mutant) pass 3/3 per build.
H2 = "http client: stop with a timeout returns false while reconnectDelay is being called and the next stop waits for
the call", H7 = "http transport: stop called inside reconnectDelay and inside a RequestExecutor at once returns from
both", C4 = "client: stop gives up the requests that wait behind a serial handler".

| Test | Mutant (what is taken out) | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| H7, section "the stop inside reconnectDelay comes first" | `d1-out` (the early return, `:208-211`) | 3/3 abandon: `CM-ABANDON: two stop() calls of the transport ... waited for each other` (rc 86) | 3/3 (rc 86) | 3/3 (rc 66) |
| H7, section "the stop inside the RequestExecutor comes first" | `d1-out` | 3/3 abandon (rc 86) | 3/3 | 3/3 (rc 66) |
| H2 | `d1-out` | 3/3 pass (its stops are made from outside) | 3/3 pass | 3/3 pass |
| H7 (both sections), H2 | `d1-no-before-walk` (`isInsideCallOf()` checks only the ending run) | 3/3 pass all | 3/3 pass all | 3/3 pass all |
| `[s8-before-ex-first]` / `[s8-before-rd-first]` | `d1-no-before-walk-repro` | 3/3 stall (rc 77) / 3/3 pass | 3/3 stall / pass | 3/3 stall (rc 66) / pass |
| H2 | `n3-out` (DELETE only by the stop that ended the run) | 3/3 fail `:1071` | 3/3 | 3/3 |
| C4 | `n5-out` (the sweep in `stopTransportAndRequests()`) | 3/3 fail `:2550` | 3/3 | 3/3 |
| C4; H2, H7 | `n2-out`, `n2-out-http` (the early `return false`, old `inTime` line back) | 3/3 pass all | 3/3 pass all | 3/3 pass all |

Result: the tests of D1, N3 and N5/N7 fail without their change, as the commit message says. The `Run::before` walk
(N13) and the N2 change (N14) are guarded by no test. Classification runs: `n5-out-repro` (B1 gone, Step 5 and B1) and
`transport-165f453-repro` (the transport source of `165f453`): `[s8-send-inbound-after-stop]`,
`[s8-outside-after-inside-done]`, `[s8-delete-hook-after-stop]`, `[s8-delete-token]`, `[s8-delete-drop-inside-inbound]`
give the same output 3/3 per build (older than `9d37ee1`); `[s8-gaveup-inside-returns]` stalls 3/3 per build by
construction (the stop inside `reconnectDelay` waits for the executor call, which the case releases only after the hook
returned), so N8's early return is new.

## Step 7: the changed statements

- `CHANGELOG.md:35-39` (`HandlerConcurrency`): as stated on threaded runtimes ([reproduced] `[s7-serial-load]`,
  `[s7-serial-handlerequest]`). "`Client::handleRequest()` and `Router::dispatchRequest()` run their handler on the
  calling thread in either case": not on `Runtime::manual()` (N12; `router.hpp:46-48` and `client.hpp:120-121` say so).
- `CHANGELOG.md:41-42`, `router.hpp:155-158` (`abortUnstartedInboundRequests()`): as stated ([reproduced] Step 5);
  N17 [read-only].
- `client.hpp:109-114` (`kSerial`): as stated except "handleRequest() is not part of that queue" on a manual runtime
  (N12). The removed sentence: `client.hpp:428-430` now holds ([reproduced] `[s7-serial-stop-queued]`, `-inside`).
- `client.hpp:452-454` (DELETE after a stop that gave up "is sent by the stop() that finds the hook returned"): as
  stated without a token provider on a threaded runtime, when the stop that finds the hook returned is made from
  outside the transport's calls (Step 3); not with a token provider (N10); never when the application destroys the
  transport inside a call (N9); the manual runtime is documented elsewhere. [reproduced]
- `client.hpp:455-457` (N2): as stated (Step 4). [reproduced] / [read-only]
- `session_options.hpp:35-41`: as `client.hpp`; ":41 Client::handleRequest() runs its handler on the calling thread in
  either case" not on a manual runtime (N12). [reproduced]
- `streamable_http_client_transport.hpp:47-51` (stop() bullet): "returns only when no call of @p inboundMessageHandler,
  of a hook of the options or of their ErrorReporter is in progress or will start": broken by B2 (inbound handler of
  `send()`), N11 (a stop from outside after an inside stop finished; the DELETE's executor call); "when another stop()
  is already ending the transport, it then returns at once": the code also returns at once when none is (N8, N9);
  "gives the server sessionTerminationTimeout to answer the DELETE": not with a `Client` token provider (N10).
  [reproduced]
- Private `http_client_transport.hpp:46-52` ("The next stopUntil() or stop() that is not itself made from inside such
  a call waits for the call and sends the DELETE"): as stated ([reproduced] `[s8-delete-inside-same-hook]`,
  `[s8-delete-two-later]`, `[s8-delete-destructor]`), except with a token provider (N10).
- Unchanged but affected: `CHANGELOG.md:30-34` and `client.hpp:458-461` list what the timeout does not bound; the
  `notifications/tasks/status` send of B1/N16 is not in the list.

## Remarks

- N8 (early return without a running stop). After `stop(timeout)` gave up, a `stop()` made inside the call it gave up
  on returns at once although no stop is running, while another call of the transport is still in progress, and
  sends no DELETE: `[s8-gaveup-inside-returns]` 3/3 per build `stop() inside reconnectDelay (no other stop running)
  returned after 0 ms; RequestExecutor call still in progress when it returned=1; DELETEs then=0, 300 ms after
  reconnectDelay returned=0, 300 ms after the executor returned=0; stop() from outside then 0..2 ms, DELETEs=1`. At
  `165f453` this stop waited for the executor call. The header sentence names only the case of a running stop. No call
  starts after it. [reproduced]
- N9 (destructor inside a call after a give-up). The application drops its last references inside the inbound handler:
  the destructor's `stop()` returns at once, the transport is gone while other calls run, the session DELETE is never
  sent (`[s8-delete-drop-inside-inbound]`, `[s8-drop-inside-inbound-ex-running]`, 3/3 per build, no sanitizer report).
  The DELETE count is the same at `165f453`. [reproduced]
- N10 (no session DELETE with a token provider). `connectHttpTransport()` wraps the provider for the DELETE in
  `AuthorizationMarkingTokenProvider` (`client_core.cpp:482`), which throws once the client has stopped
  (`:133`, `:159-162`, from `c9b8413`); the DELETE is made during `stop()`, so it always fails: `[s8-delete-token]`
  `DELETEs=0` for `stop()` and `stop(2000 ms)` true (control 1), `[s7-timeout-token]` `DELETEs after it=0`. Contradicts
  `client.hpp:452-454` and the stop() bullet's DELETE clause. [reproduced]
- N11 (stop() returns while a call is in progress; older code). (a) After a stop made inside `reconnectDelay` has
  finished, a `stop()` from outside returns after 0 ms while that `reconnectDelay` call still runs for 443..458 ms
  (`[s8-outside-after-inside-done]`, `unfinished_` already reset, `:232-235`); same in `[s8-three-outside-last]`.
  (b) The DELETE's executor call outlives `stop()` at `sessionTerminationTimeout`
  (`[s8-delete-hook-after-stop]`: `stop() returned after 201..209 ms; executor call for the DELETE still in progress
  then=1`), which `streamable_http_client_options.hpp:54-55` describes only as "given up". Both the same at `165f453`.
  No call starts after `stop()` returned in either. [reproduced]
- N12 (N4 on a manual runtime). `Router::dispatchRequest()` on `Runtime::manual()` calls `dispatchInbound()`
  (`router.cpp:679-683`), so with `kSerial` `handleRequest()` joins the serial queue and runs on the polling thread:
  `[s8-handlerequest-manual-serial]` 3/3 per build `calls before request 1 was released: r1; calls in order:
  r1,r1-returns,r99; r99 ran on the another thread`. Contradicts `client.hpp:114`, `session_options.hpp:41`,
  `CHANGELOG.md:39`. [reproduced]
- N13 (the `Run::before` walk is untested). `d1-no-before-walk` passes H7 and H2 3/3 per build; `[s8-before-ex-first]`
  then stalls 3/3 per build. [reproduced]
- N14 (N2 is untested). `n2-out` passes C4, H2 and both H7 sections 3/3 per build. What the old code did after the
  timeout (`abortAllInboundRequests()` while the first stop runs) is not observable through the public API: the
  answers it drops are not sent by a stopping client anyway. [reproduced]
- N15 (`start()` between a give-up and the next stop). The next stop ends the session that is current then; a session
  replaced by a new `initialize` is never ended (`[s8-delete-start-between]` `[s2]` only). No statement promises
  otherwise; `client.hpp:452-454` does not consider a restarted transport (a `Client` does not restart it, only an
  application that keeps the transport given to `attachTransport()`). [reproduced]
- N16 (the sweep sends `notifications/tasks/status` during `stop()`). Apart from B1: from another thread,
  `[s8-task-swept-executor-stop]` 3/3 per build `notifications/tasks/status POSTed during the stop=1`, `stop() returned
  after 500..510 ms`; with the server holding that answer 1000 ms, `stop(100 ms) returned true after 1004..1011 ms`
  (with the sweep taken out: `false after 100..102 ms`). The send runs on the stopping thread through the transport's
  hooks and is not bounded by the timeout, which `CHANGELOG.md:33-34` and `client.hpp:458-461` do not list.
  [reproduced]
- N17 [read-only]. `router.hpp:155-157` says every pending request whose handler has not started is completed; an
  entry admitted by `dispatchRequest()` on a threaded runtime never has `start` set (`router.cpp:690-697`) and is not
  swept in the moment between admission and its inline start. `abortAllInboundRequests()`'s doc names that case
  (`:151-152`), this one does not.
- N18 [read-only, not reproduced, unchanged by `9d37ee1`]. On the `false` path of `stop(timeout)` the scope is not
  joined (`client_core.cpp:745`, short-circuit); a `handleMessage()` that entered the scope before it closed and admits
  its request after the final `abortAllInboundRequests()` (`:751`) would start a handler after `false` returned.

## What I did not look at

- Windows, `build/linux-ci`, `build/cm-authoff`; full test suites (only H2, H7, C4 through relinks); TLS.
- The server side, stdio (`StdioClientOptions` shutdown under `stop(timeout)`), the legacy HTTP+SSE fallback (its sends
  also take turns; B1 there not tried), `Runtime::shutdown()` while `stop()` runs or with requests queued.
- B1 through `stop(timeout)` and the destructor made inside the executor, and with elicitation task work (only sampling
  task work was run); the 2026-07-28 live-stream path of a synchronous `send()` for B2.
- The code before `165f453` was not built; "at `165f453`" statements come from relinking with that commit's transport
  source only (`transport-165f453-repro`); the `client_core.cpp` of `165f453` was approximated by `n5-out`/`n2-out`.
- The remarks R2, R3, R9, R10 of the seventh check (not touched by `9d37ee1`).
