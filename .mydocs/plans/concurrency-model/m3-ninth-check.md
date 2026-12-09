Verdict: OPEN

# Gate M3: narrow check of one commit (`841b5b3`)

Reviewer: M3NinthCheck (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `21457c9` (= `841b5b3` + the report of the eighth
check), `git status` empty before and after this check; only this report is new (untracked).
Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan). Their
`libmcp_sdk.a` were written 20:15:32 / 20:15:40 / 20:15:48; the objects of the five product sources of `841b5b3`
18:54:22..19:02:04, after those sources (newest 18:57:14); the objects of the three test sources 18:54:31..19:03:08,
after them (18:51:34..18:54:55).

Verdict OPEN: B1 and B2 are closed as far as they go, but each fix brings a new blocking defect: B3 (the frame B2 adds
deadlocks against the executor turn) and B4 (the N10 change makes a new call into the token provider after `stop()`
returned).

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-ninth/` (nothing else written):

- `S/s7.cpp`, `S/s7_common.hpp`, `S/s8.cpp`, `S/run_m3.py`, `S/s7sum.py`, `S/s8sum.py`, `S/summarize.py`,
  `S/s7tags.txt`, `S/s8tags.txt`: copies of `tmp/m3-eighth/`, only the paths changed (`DIR`, `SCRATCH`, sample path).
  `s8.cpp` called `abortUnstartedInboundRequests()`: all 8 occurrences (4 calls, comments and output text) now read
  `stopInboundRequests()`.
- `S/mutate.py`: copy with a new mutant list; a mutant may name its reproducer binary (`repro_bin`).
- `S/s9_common.hpp`: lines 1-252, 357-370, 566-857, 2166-2257 of `s8.cpp`, unchanged. `S/s9.cpp`: 23 new reproducers
  (`S/s9tags.txt`), binaries `S/s9_{release,asan,tsan}`.
- Logs: `S/run_s7_<b>.log`, `S/run_s8_<b>.log`, `S/run_s9_<b>.log`, `S/mutate_<b>.log`, `S/mutate_repro_<b>.log`; per
  run `S/logs/*`, `S/mutants/*`; stack samples `S/logs/sample_*.txt`, `S/mutants/*.sample.txt`; summaries
  `S/s7_runs_summary.txt`, `S/s8_runs_summary.txt`, `S/s9_runs_summary.txt` (every number as min..max over the runs),
  `S/mutants_summary.txt`; `S/product.diff`, `S/tests.diff`, `S/statements.diff` (`git show 841b5b3 -- ...`).
- No ASan/UBSan report and no TSan data race or lock report in any log. TSan reports only `thread leak` at `_Exit` in
  runs that exit on purpose after a stall (rc 66 instead of 77/86): B3, `n13-out`, `b1-out-repro`,
  `pre-841b5b3-transport-repro` (the asyncSend variant of B3). No new crash report in
  `~/Library/Logs/DiagnosticReports/` (newest is the known 20:03 one); no stdio case was run, so the ASan fork artifact
  did not come up.

Commands (from `S`; `<b>` = release, asan, tsan, the three builds run in parallel; 3 runs per build each):
- `M3_SRC=s8.cpp M3_BIN=s8 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --no-build --builds <b> --runs 3 --timeout 90 $(< s8tags.txt)` -> `run_s8_<b>.log` (same with `s7`, `s7tags.txt` -> `run_s7_<b>.log`)
- `M3_SRC=s9.cpp M3_BIN=s9 MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --no-build --builds <b> --runs 3 --timeout 120 $(< s9tags.txt)` -> `run_s9_<b>.log`
- `BUILD_KEY=<b> RUNS=3 CONTROL=0 python3 mutate.py control-client control-http control-router b1-out n18-out b2-out b2-live-out n10-out n13-out` -> `mutate_<b>.log`
- `BUILD_KEY=<b> RUNS=3 python3 mutate.py b1-out-repro n18-out-repro b2-live-out-repro n10-out-repro pre-841b5b3-transport-repro` -> `mutate_repro_<b>.log`
- `python3 s8sum.py run_s7` / `run_s8` / `run_s9`

## B1, B2 and the remarks of the last check

"3/3 per build" = 3 of 3 runs on each of Release, ASan+UBSan and TSan; numbers are min..max over those 9 runs.

| Item | Status | Evidence |
|---|---|---|
| B1 (`Client::stop()` inside a RequestExecutor waits for good when task work is swept) | closed | [reproduced] `[s8-task-swept-executor-stop]` 3/3 per build pass `stop() inside the RequestExecutor: returned after 2002..2010 ms; tasks/status POSTed during the stop=0` (eighth: stall 3/3), `-concurrent` `2002..2009 ms`. Cases the eighth did not run, all 3/3 per build pass with `tasks/status POSTed=0` and `task work handler calls=0`: `[s9-b1-timeout-destructor]` (kSerial and kConcurrent) `stop(100 ms)` false after 100..110 ms, `stop(5000 ms)` true after 2000..2010 ms, the destructor (last handle dropped inside the executor, `use_count before the drop=1`) after 2002..2010 ms; `[s9-b1-elicitation]` (task-augmented `elicitation/create`) the same three ways; `[s9-b1-legacy]` (legacy HTTP+SSE fallback, sampling and elicitation) `stop()` after 500..510 ms (it waits for `r1`, released at 500 ms), `stop(100 ms)` false after 100..112 ms. The 2 s are the documented DELETE timeout (`streamable_http_client_options.hpp:58-59`, DELETEs=0). Step 5: `b1-out` fails the new test 3/3 per build, `b1-out-repro` stalls 3/3 per build. |
| B2 (the transport's `stop()` does not cover the inbound handler calls of `send()`) | closed; the fix introduces B3 | [reproduced] `[s8-send-inbound-after-stop]` 3/3 per build `stop() from another thread returned after 10001..10011 ms; inbound handler in progress then=0; inbound calls: notifications/test/one; ... after stop() returned: none; send() returned` (the case releases the handler only after `stop()` returned, so `stop()` waits out the handler's own 10 s bound; eighth: 0 ms, `response` after). Live path (2026-07-28 `subscriptions/listen` read live by `send()`): `[s9-b2-live-outside]` `returned while the handler was inside=0; stop() took 302..310 ms; calls that started after stop() returned: none`; `[s9-b2-two-sends]` 300..310 ms, none after; `[s9-b2-live-inside]`, `[s9-b2-result-inside]` (stop inside the live handler, inside the handler of a message handed over after the exchange) return after 0 ms, nothing after. At `66cc0fd` (transport + HTTP client sources relinked): `[s9-b2-live-outside]` `returned while inside=1; took 0 ms`, `[s9-b2-skipped]` `one,response(5)`. Step 5: `b2-out` fails the new test 3/3 per build; the live half is guarded by no test (N20). |
| N8 (early return without a running stop) | documented as stated | `streamable_http_client_transport.hpp:52-56`. [reproduced] `[s8-gaveup-inside-returns]` 3/3 per build, same output as the eighth (`returned after 0 ms; ... DELETEs ... =0; stop() from outside then 0..2 ms, DELETEs=1`). |
| N9 (destructor inside a call after a give-up) | documented as stated | `streamable_http_client_transport.hpp:52-56` ("a stop() made from inside one of those calls returns at once and sends no DELETE"), `client.hpp:454-456`. [reproduced] `[s8-delete-drop-inside-inbound]` 3/3 per build `DELETEs 500 ms later=0`, `[s8-drop-inside-inbound-ex-running]` as before, no sanitizer report. |
| N10 (no session DELETE with a token provider) | closed; the change introduces B4 | [reproduced] `[s8-delete-token]` 3/3 per build `stop(): ... DELETEs=1`, `stop(2000 ms) true: ... DELETEs=1` (eighth 0/0); `[s7-timeout-token]` `DELETEs after it=1` (eighth 0); every wiring of Step 4 ends the session with the provider's token. Step 5: `n10-out` fails the new test 3/3 per build. |
| N11 (a later stop does not wait; the DELETE's executor call outlives stop) | documented as stated | `streamable_http_client_transport.hpp:50-52`. [reproduced] `[s8-outside-after-inside-done]` 3/3 per build `returned after 0 ms; reconnectDelay call still in progress then=1`; `[s8-delete-hook-after-stop]` `stop() returned after 202..210 ms; executor call for the DELETE still in progress then=1`. The token provider call of that DELETE is left behind the same way and the bullet does not name it (N19). |
| N12 (`handleRequest()` with `kSerial` on a manual runtime) | documented as stated | `client.hpp:120-122`, `session_options.hpp:41-43`, `CHANGELOG.md:39-40`. [reproduced] `[s8-handlerequest-manual-serial]` 3/3 per build `calls in order: r1,r1-returns,r99; r99 ran on the another thread`. |
| N13 (the `Run::before` walk is untested) | closed | New test H8. [reproduced] `n13-out` (walk taken out) abandons H8 3/3 per build (rc 86/86/66, `CM-ABANDON: ... waited for each other`). |
| N14 (N2 is untested) | open (remark, unchanged on purpose) | No test was added for N2. `[s7-second-timeout]` 3/3 per build as in the eighth check. |
| N15 (a session replaced before the DELETE) | documented as stated | `streamable_http_client_transport.hpp:56-57`. [reproduced] `[s8-delete-start-between]` 3/3 per build `[s1]` / `[s2]` only. |
| N16 (the sweep sends `notifications/tasks/status` during `stop()`) | closed | [reproduced] `[s8-task-swept-executor-stop]` 3/3 per build `stop(100 ms) from another thread, status answer held 1000 ms: returned false after 100..102 ms; ... POSTed during the stop=0` (eighth: true after 1004..1011 ms, 1 POST); `[s8-task-swept-memory]` `notifications the client sent after s1 was delivered: none` (eighth: `notifications/tasks/status(failed)`). |
| N17 (`dispatchRequest()` admission not swept) | documented as stated | `router.hpp:158-159` ("a request that dispatchRequest() admitted on a threaded runtime counts as started"). [reproduced] `[s9-router-race-threaded]`: `dispatchRequest` handlers entered after `stopInboundRequests()` returned 0..2 per run, none of them dispatched after it. |
| N18 (a handler after `stop(timeout)` returned false) | closed | [reproduced] `[s9-client-after-stop]` 3/3 per build, `kConcurrent` and `kSerial`, requests fed through `handleMessage()` and `handleRequest()` the whole time: `stop(100 ms) returned false after 100..101 ms; handlers that started after it: none; ... handlers after stop() returned: none`. `n18-out` fails the router test 3/3 per build. Residue: N22, N26. |

## B3 (blocking, introduced by `841b5b3` for `send()`; older for `asyncSend()`): `stop()` inside a RequestExecutor waits for good for an inbound handler that waits in `send()` for the executor's turn

Code:
- `StreamableHttpClientTransport::send()` now calls the inbound handler inside a frame of `run->deliveries`, also for
  messages read live (`streamable_http_client_transport.cpp:286-299`).
- `stop()` ends the operations (`client_.closeLiveStreams()`, `:198`), then closes `deliveries` and joins it without a
  deadline (`:217-221`); a thread only skips its own frames.
- With `serializeExecutorCalls` (the default) a `send()` waits for the executor turn in
  `TurnTaking::waitWithThread()` (`client.cpp:2062-2072`). `closeLiveStreams()` cancels the operation's
  `RequestCancellation`, but an operation that waits for the turn has no hook there and keeps waiting.
- So: thread A is in a RequestExecutor call (it holds the turn) and calls `stop()` (a documented use,
  `streamable_http_client_options.hpp:58-59`); thread B is in the inbound handler that its `send()` calls and sends a
  message with `send()` (nothing forbids that; `streamable_http_client_transport.hpp:23-25`). A waits for B's frame, B
  for A's turn.

Reproducer `[s9-b2-nested-send]` (`S/s9.cpp`, `runNestedSend()`): `makeStreamableHttpClientTransport()` with the
2026-07-28 revision in the header state; B calls `send(subscriptions/listen)` on a thread, the peer opens the stream
with `n1`, `n2`; B's handler of `n1` waits until A's executor is called and then calls
`send(notifications/test/nested)`. A calls `send(test/stopper)` on a thread; its RequestExecutor waits until B's
nested `send()` has started, 100 ms more, then calls `transport->stop()`.

| Tag | Release | ASan+UBSan | TSan |
|---|---|---|---|
| `[s9-b2-nested-send]` (B reads with `send()`) | 3/3 stall: `A's stop() inside the RequestExecutor has not returned after 10000 ms; B's nested send(): still waiting` (rc 77) | 3/3 same (rc 77) | 3/3 same (rc 66) |
| same against the transport and HTTP client sources of `66cc0fd` | 3/3 pass: `A's stop() inside the RequestExecutor took 0 ms; B's nested send() threw (SSE stream terminated ...)` | 3/3 pass | 3/3 pass |
| `[s9-b2-nested-async]` (B's listen read by `asyncSend()`, handler on the handler strand) | 3/3 stall (rc 77); at `66cc0fd` 3/3 stall too | 3/3 / 3/3 | 3/3 / 3/3 (rc 66) |
| `[s9-b2-nested-noturns]` (`serializeExecutorCalls = false`) | 3/3 pass `A's stop() ... took 0 ms; B's nested send() returned` | 3/3 | 3/3 |

Sample (`S/logs/sample_s9-b2-nested-send_*.txt`, every sample shows it): B's thread
`StreamableHttpClientTransport::send` -> `WaitingCaller::wait` -> the live sink of `send()` -> the case's handler ->
`StreamableHttpClientTransport::send` -> `WaitingCaller::wait`; A's thread `StreamableHttpClientTransport::send` ->
`WaitingCaller::wait` -> `Operation::runInTurn` -> `callBlockingExecutor` -> the case's executor ->
`StreamableHttpClientTransport::stop` -> `stopUntil` -> `AsyncScope::joinUntil` -> `AsyncScope::join`.

Consequence: A's executor call, B's `send()`, the threads running them, and every later `stop()` or destructor call of
the transport from outside hang for good. Before `841b5b3` the `send()` variant did not hang (A's `stop()` did not
wait for B; B's nested send then failed); the `asyncSend()` variant hangs at `66cc0fd` as well (same cause, older). A
`Client` is not affected: its inbound handler never sends synchronously. A `Client::stop(timeout)` made inside the
executor would return `false` at its deadline [read-only].

## B4 (blocking, introduced by `841b5b3`): the token wrapper calls `authorizationContext()` after `Client::stop()` returned

Code: `AuthorizationMarkingTokenProvider::accessToken()` (`client_core.cpp:133-150`) now goes on when the client was
already stopping before the call (`stoppedBefore`): after the application's `accessToken()` returns, it calls the
application's `authorizationContext()` (`:139`). The token of the session DELETE is asked for while the client stops;
the transport gives the DELETE up after `sessionTerminationTimeout`, or after the time `stop(timeout)` leaves, without
waiting for that token call (`streamable_http_client_transport.cpp:804-808`, comment "A token provider that is still
being asked for the token of that DELETE is not waited for"). When `accessToken()` takes longer, it returns after
`stop()` returned and the wrapper then starts a new call into the application. Before `841b5b3` the wrapper found the
client stopped and threw instead. The DELETE wrapper has no `onTokenAcquired`, so the context it fetches is not used.

Reproducer `[s9-n10-401-slow]` (`S/s9.cpp`): a provider without `accessTokenWithContext()` whose `accessToken()` takes
800 ms once armed after `initialize`; `connectHttp(HttpClientOptions)` and `connectHttp(options, RequestExecutor)`;
`sessionTerminationTimeout` 200 ms with `stop()`, and the default with `stop(300 ms)`.

| Case | Release, ASan+UBSan, TSan (3/3 each) | Same with the change taken out (`n10-out-repro`, 3/3 per build) |
|---|---|---|
| 200 ms, `stop()`, both wirings | `stop() took 200..210 ms; provider call in progress when it returned=1; provider calls after it returned: accessToken-returns,authorizationContext; DELETEs []` | `... 201..210 ms; ... after it returned: accessToken-returns; DELETEs []` |
| `stop(300 ms)`, both wirings | `returned true after 301..310 ms; provider call in progress when it returned=1; provider calls after it returned: accessToken-returns,authorizationContext; DELETEs []` | `returned true after 301..310 ms; ... after it returned: accessToken-returns` |

Consequence: a call into the application starts after `stop()` (and after a `stop(timeout)` that returned `true`)
returned to the caller that stopped the client from outside; `client.hpp:431-432` says nothing of what was going on
calls into the application after `stop()` has returned. An application that frees what its provider uses once
`stop()` returned has it used after free. Only providers that do not implement `accessTokenWithContext()`.

## Step 1: B1 again, and the cases the eighth check did not run

- The eighth check's reproducers: all of `s7` (29 tags) and `s8` (42 tags) pass 3/3 per build except
  `[s8-router-cases]`, which stalls 3/3 per build by construction: it calls `stopInboundRequests()` and later
  dispatches request 77 on the same router, which is now refused for good (`handler 77 did not start`); its first part
  gives the eighth check's output (`sweep returned 4; ... 2..5:UNSTARTED`). `[s8-router-race-*]` reuse one router for
  300 rounds, so after the first round everything is refused (`answered by the unstarted sweep=2392..2399`); Step 2
  replaces them. Changed outputs: see B1, B2, N10, N16 above. [reproduced]
- Other sends that `stop()` makes on the stopping thread before the transport is stopped [read-only]:
  `stopInboundRequests()` completes swept entries inline: the completion of `handleMessage()` returns on
  `hasStopped()` (`client_dispatch.cpp:1211`), task work goes through `sendTaskStatus()`, which returns on
  `hasStopped()` (`client_core.cpp:372`), `handleRequest()` futures are set; `endUnstartedWork()` completes probe
  waiters and deferred work with "stopped" and sends nothing (`client_dispatch.cpp:512`, `:586`);
  `cancelSubscriptionsForStop()` sends `notifications/cancelled` only when `closeRequestStream()` is false, which for
  the SDK's HTTP transport on 2026-07-28 does not happen (it ends the stream, no turn); with an application transport
  the notification goes through that transport's `send()`, inside its own bound. Response completions run after the
  transport has stopped. No other send was found.
- What a task given up during `stop()` leaves [reproduced]: `[s9-b1-task-left]` 3/3 per build: the peer was answered
  `s1` with a task in status `working`, then `messages the client sent from the stop on: none`; the HTTP cases show
  `"s1":task(working)` as the last word on the task. The work never runs (`sampling handler calls=0`); locally the task
  ends failed (swept) or cancelled (`startTaskWork()` after `hasStopped()`, `client_inbound_handlers.cpp:140-144`)
  [read-only]. No task stays `working` in the client; the peer is never told (N24).

## Step 2: `stopInboundRequests()` against the start of handlers

[reproduced], 3/3 per build; 200 rounds, a new `Router` each round, 6 `dispatchInbound()` and 4 `dispatchRequest()`
on two threads, `stopInboundRequests()` at a random 0..300 us on a third:

| Probe (tag) | Observed |
|---|---|
| threaded, `kConcurrent` / `kSerial`, alone, racing `abortAllInboundRequests()`, racing `Router::stop()` (`[s9-router-race-threaded]`) | `handler ran for a request answered STOPPED=0; completions not exactly once=0; handler ran twice=0; entries left in the tables=0; dispatched after it and not answered STOPPED=0`; handler entered after `stopInboundRequests()` returned: `dispatchInbound` 0..3, `dispatchRequest` 0..2 per run, all dispatched before it (N17, N22); racing `stop()` some answers are `Router shutdown before request handler completed.` (from `stop()`) |
| manual runtime polled by another thread, both concurrencies, alone and racing `abortAllInboundRequests()` (`[s9-router-race-manual]`) | the same zeros; handler entered after it returned 0..1 |
| what a request gets afterwards, threaded and manual (`[s9-router-refusals]`) | registered method `-32603 STOPPED`; unknown method `-32601 Method not found`; the id of the running request and the same id again `-32600 Duplicate request id for sender within session.`; the running request is answered `ok` (N21) |
| `Client`, requests fed through `handleMessage()` and `handleRequest()` during `stop(100 ms)` false and the later `stop()` (`[s9-client-after-stop]`) | see N18; `handleRequest()` answers seen: `Client is stopped.` and (before the stop) `ok` |

[read-only] Who depends on inbound requests after a client began to stop: task work that a handler still running
starts is cancelled by `startTaskWork()` (`hasStopped()`), or, when the stop began between that check and
`dispatchInbound()`, refused with "Client stopped before the request handler started." and the task fails; a
`handleRequest()` gets "Client is stopped." (`client_dispatch.cpp:971-977`), or the router's refusal when it entered
the scope before it closed. Neither runs a handler.

## Step 3: B2

[reproduced], 3/3 per build unless named:

| Probe (tag) | Observed |
|---|---|
| stop from another thread while the live handler runs (`[s9-b2-live-outside]`) | waits (302..310 ms), nothing after, `send() threw (SSE stream terminated before delivering the JSON-RPC response.)` |
| stop inside the live handler, alone and with a stop from another thread (`[s9-b2-live-inside]`) | 0 ms / 0 ms, nothing after, `send()` threw as above |
| stop inside the handler of the notification / of the response handed over after the exchange (`[s9-b2-result-inside]`) | 0 ms; `one` / `one,response(5)`; `send() returned` |
| what `send()` does when its response was skipped (`[s9-b2-skipped]`) | `inbound calls: one; send() returned` (N23); live: throws as above |
| two `send()` with handlers inside, stop from a third thread (`[s9-b2-two-sends]`) | waits for both (300..310 ms), nothing after, both throw |
| A's executor stops while B's live handler is inside (`[s9-b2-cycle-ex-first]`) | A's `stop()` returns 100..109 ms after B's handler (released after 100 ms) |
| B's live handler stops while A's executor call runs (`[s9-b2-cycle-handler-first]`) | B's `stop()` 100..109 ms (waits for A's hook call), A's `stop()` 0 ms: no cycle with `hookCalls` |
| B's handler sends while A's executor holds the turn and stops (`[s9-b2-nested-*]`) | B3 |
| public `StreamableHttpClient::send()` with `liveMessageHandler` set / unset, and the transport (`[s9-b2-public-send]`) | set: `result.messages=[]; response=1; handler calls: l1-n1,l1-n2; all on the calling thread=1`; unset: `result.messages=[l1-n1,l1-n2]`; transport: `l1-n1,l1-n2,response(7)` on the calling thread. Identical at `66cc0fd` (3/3 per build): behaves as before. |

## Step 4: N10, the session DELETE with a token provider

[reproduced], 3/3 per build, both wirings (`connectHttp(HttpClientOptions)`, `connectHttp(options, RequestExecutor)`):

| Case (tag) | Observed |
|---|---|
| `accessToken()` only / `accessTokenWithContext()` / throws / none, `stop()` and `stop(2000 ms)` (`[s9-n10-wirings]`) | `DELETEs [Bearer tok1]` (2 / 1 provider calls during stop), `[]` when it throws, `[(no token)]` without; provider calls after `stop()` returned: none; `stop(2000 ms)` true |
| `accessToken()` calls `Client::stop()` during a request (`[s9-n10-provider-stops]`) | request `error(Client stopped before response was received.)`; inner stop 0..1 ms; 3 provider calls (the request's, the DELETE's `accessToken` and `authorizationContext`); calls after the inner stop returned: none; outer `stop()` 0 ms, none after; `DELETEs [Bearer tok1]` |
| `stop(100 ms)` false on a held `reconnectDelay`, later `stop()` (`[s9-n10-timeout]`) | `false after 100..110 ms; DELETEs then []; provider calls after the false: none, after the hook returned: none; stop() then 0..1 ms; DELETEs [Bearer tok1]; ... after it returned: none` |
| DELETE answered 401 once (`[s9-n10-401-slow]`) | `accessToken,authorizationContext,handleUnauthorized,accessToken,authorizationContext` during stop, none after; `DELETEs [Bearer tok1,Bearer tok2]` |
| provider slower than the DELETE's bound (`[s9-n10-401-slow]`) | B4 |

Is the provider called after `stop()` returned? Only when its DELETE token call outlives the DELETE's bound: that call
goes on (older, N19) and the wrapper then calls `authorizationContext()` (new, B4).

## Step 5: do the tests fail without their change?

Each mutant is a text edit of a private copy of one product source, compiled with the build's own command and linked
before the archives into a relink of the existing test objects (or of `S/s8_<b>.o` / `S/s9_<b>.o`). 3 runs per build.
Controls (the same relinks without a mutant; C5, H8, H9, H10, R1) pass 3/3 per build.
C5 = "client: stop sends no notifications/tasks/status for the task work it gives up"; H8 = "http transport: a stop
inside a call of an earlier run does not wait for a stop inside a RequestExecutor of the next run"; H9 = "http
transport: stop waits for the inbound handler call that send makes and send hands over nothing after it"; H10 = "http
client: stop ends the session with a DELETE that carries the token of the provider"; R1 = "router:
stopInboundRequests fails what has not started and refuses what arrives later and leaves a running handler alone".

| Test | Mutant (what is taken out) | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| C5 | `b1-out` (the `hasStopped()` return of `sendTaskStatus()`) | 3/3 fail `client_model_test.cpp:2628` | 3/3 | 3/3 |
| R1 | `n18-out` (the `inboundStopped_` refusal in `admitInbound()`) | 3/3 fail `jsonrpc_router_model_test.cpp:3326` | 3/3 | 3/3 |
| H9 | `b2-out` (the frame of `handOver`, live and after the exchange) | 3/3 fail `:1402`, `:1404` | 3/3 | 3/3 |
| H9 | `b2-live-out` (the frame for live messages only) | 3/3 pass | 3/3 pass | 3/3 pass |
| H10 | `n10-out` (the old `clientStopped` line) | 3/3 fail `:1448`, `:1449` | 3/3 | 3/3 |
| H8 | `n13-out` (`isInsideCallOf()` without the `Run::before` walk) | 3/3 abandon (rc 86) | 3/3 (rc 86) | 3/3 (rc 66) |

Reproducers against mutants (3/3 per build each): `b1-out-repro` stalls `[s8-task-swept-executor-stop-concurrent]`
(rc 77/77/66); `b2-live-out-repro` `[s9-b2-live-outside]` `returned while the handler was inside=1; took 0 ms`, with
`l1-n2` started after `stop()` returned in 1 of 3 runs on Release and ASan; `n10-out-repro` see B4, and
`[s9-n10-provider-stops]` `DELETEs []`; `n18-out-repro` gives `[s9-client-after-stop]` unchanged (N26) and
`[s9-router-refusals]` `registered method: ok` / `pending` (manual); `pre-841b5b3-transport-repro` see B2, B3 and
Step 3.

Result: each change the commit message lists fails its test without it, as claimed. The live half of B2 is guarded by
no test (N20).

## Step 6: the changed statements

- `CHANGELOG.md:39-40`, `client.hpp:120-122`, `session_options.hpp:41-43` (`handleRequest()` / `dispatchRequest()`
  on `Runtime::manual()` with `kSerial` in the queue; on the calling thread otherwise, also with `kSerial`): as stated
  ([reproduced] `[s8-handlerequest-manual-serial]`, `[s7-serial-handlerequest]`; [read-only] `dispatchRequest()` on a
  manual runtime calls `dispatchInbound()`, `router.cpp:679-683`).
- `CHANGELOG.md:42-43` and `router.hpp:155-160` (`stopInboundRequests()`): "refuses every inbound request from now on,
  for good, with an internal error carrying @p reason": not for an unknown method nor for an id already seen (N21);
  "completes the pending ones whose handler has not started ... those handlers do not run", "a handler that has started
  goes on, and its request stays pending", "a request that dispatchRequest() admitted on a threaded runtime counts as
  started": as stated ([reproduced] Step 2); "it does not wait": true [read-only], but it runs the completions of the
  swept requests inline on the calling thread (`router.cpp:2050-2057`), which the sentence does not say; "it leaves
  outbound requests and notifications alone": as stated [read-only].
- `client.hpp:452-456` (DELETE by the stop or destructor that finds the hook returned, unless itself called from inside
  a call the transport makes): as stated, also with a token provider ([reproduced] `[s8-delete-inside-same-hook]`,
  `[s8-delete-destructor]`, `[s8-delete-drop-inside-inbound]`, `[s7-timeout-token]`, `[s9-n10-timeout]`).
- `streamable_http_client_transport.hpp:47-57` (stop() bullet): "returns only when no call of inboundMessageHandler
  ... is in progress or will start": now also for `send()` ([reproduced] B2 rows) - but with B3 it may not return at
  all; "a hook of the options": the token provider call of the DELETE can still be in progress (N19); "a
  requestExecutor call for that DELETE which has not returned by then is left behind": as stated
  (`[s8-delete-hook-after-stop]`), the token provider call is left behind too and not named (N19); "a stop() made
  after it has returned does not wait for it either": as stated (`[s8-outside-after-inside-done]`); "When the
  transport has been stopped already ... returns at once and sends no DELETE; the next stop() or destructor call made
  from outside them sends it": as stated (`[s8-gaveup-inside-returns]`, `[s8-delete-inside-same-hook]`,
  `[s8-three-*]`); "A session that a new initialize replaced ... is not ended": as stated
  (`[s8-delete-start-between]`). All [reproduced].
- `client_core.hpp:411-413` (`sendTaskStatus()`: "A client that is stopping sends none"): as stated (Step 1).
  [reproduced]
- `streamable_http_client_access.hpp:47-49` (`send()` with a live sink "called on the calling thread, inside this
  call"): as stated ([reproduced] `[s9-b2-public-send]` `all on the calling thread=1`).
- The commit message's "no request handler starts once Client::stop() has begun, also not after a stop with a timeout
  returned false": as observed ([reproduced] N18), in the router's sense of "start" (N22).
- Not changed but affected: `client.hpp:431-432` ("Nothing of what was going on calls into the application after
  stop() has returned") is broken by B4; `streamable_http_client_options.hpp:95-96` is stale (N25); the new comment
  `client_core.cpp:131-132` ("its stop() waits for this call") holds only within the DELETE's bound (N19).

## Remarks

- N19 (the DELETE's token call outlives `stop()`; older than `841b5b3`). `[s9-n10-401-slow]` 3/3 per build `provider
  call in progress when it returned=1`, also with `n10-out` (3/3 per build): the old wrapper called `accessToken()`
  for the DELETE too. `CHANGELOG.md:88-89` says the DELETE and its token request are given up after
  `sessionTerminationTimeout`; the new stop() bullet names only the `requestExecutor` call, `client.hpp:440` lists the
  token provider among the hooks `stop()` waits for, and `client_core.cpp:131-132` says stop() waits for this call.
  [reproduced]
- N20 (the live half of B2 is untested). `b2-live-out` passes H9 3/3 per build (H9 reads a whole body);
  `b2-live-out-repro` shows the old behaviour (`returned while the handler was inside=1`). [reproduced]
- N21 (`stopInboundRequests()` refusals). After it, an unknown method gets `-32601 Method not found` and an id already
  seen gets `-32600 Duplicate request id ...`, not the reason; a refused request's id is recorded
  (`seenRequestIdsBySender_.insert()` runs before the check, `router.cpp:1752` vs `:1768`), so the same id again gets
  `Duplicate`. `router.hpp:155-156` says every request is refused with an internal error carrying the reason.
  [reproduced] `[s9-router-refusals]` 3/3 per build.
- N22 ("started" in the router's sense). `startInbound()` takes `start` under the lock and calls the handler after
  releasing it (`router.cpp:1926-1943`); a handler taken just before `stopInboundRequests()` is entered after it
  returned (`[s9-router-race-threaded]` `dispatchInbound` 0..3 per run, all dispatched before it) [reproduced].
  `Client::stop()` waits for it (`waitForRouter()`); a `stop(timeout)` that gives up would not, which needs a
  preemption longer than the timeout between those two lines [read-only, not reproduced].
- N23 (`send()` returns normally when `stop()` skipped its response). `[s9-b2-skipped]`, `[s9-b2-result-inside]` 3/3
  per build `send() returned`; the caller of the transport alone cannot tell that the response it waited for will never
  reach the handler. The header says `send()` throws what the exchange failed with; this exchange did not fail.
  [reproduced]
- N24 (no last word on a task given up by `stop()`). The peer was answered with a task in status `working` and hears
  nothing more (`[s9-b1-task-left]`, `[s9-b1-*]`). No public statement says a stopping client reports no task status;
  only `client_core.hpp:411-413` (private). Acceptable at teardown. [reproduced]
- N25 (stale option comment). `streamable_http_client_options.hpp:95-96` "StreamableHttpClientTransport sets it to
  its inbound message handler": `makeClient()` now sets it to null (`streamable_http_client_transport.cpp:464`) and
  passes the handler as the live sink of each `send()`. Same effect for the application. [read-only]
- N26 (the router refusal is not what stops a `Client`'s handlers in practice). `n18-out-repro` leaves
  `[s9-client-after-stop]` unchanged 3/3 per build: `handleMessage()` and `handleRequest()` are already gated by the
  client's scope, closed in `beginStop()`. The refusal matters for a request that entered that scope before it closed
  and reaches the router after `stopInboundRequests()`; only R1, at router level, guards it. [reproduced]
- N14 as in the table.

## What I did not look at

- Windows, `build/linux-ci`, `build/cm-authoff`; full test suites (only C5, H8, H9, H10, R1 through relinks); TLS.
- The server side and stdio (no stdio case was run); `Runtime::shutdown()` while `stop()` runs.
- B3 with `Client::stop(timeout)` made inside the executor (argued [read-only] only), and with an inbound handler that
  sends through `asyncSend()` instead of `send()`.
- `cancelSubscriptionsForStop()` with an application transport that wraps the SDK's transport and a listen whose
  stream has already ended (the posted `notifications/cancelled` would need the turn) [not tried].
- The code before `841b5b3` was not built: "at `66cc0fd`" means relinking with that commit's transport and HTTP client
  sources (`pre-841b5b3-transport-repro`); the old wrapper behaviour was approximated by `n10-out`.
- The remarks R2, R3, R9, R10 of the seventh check.
