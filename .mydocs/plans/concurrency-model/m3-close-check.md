Verdict: OPEN

# Gate M3: narrow check of two commits (`7f922a5`, `ebcb4e3`)

Reviewer: M3CloseCheck (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `ebcb4e3`, working tree clean (`git status` empty).
Builds used, not rebuilt: `build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan). Their
`libmcp_sdk.a` were written 11:52:04 / 11:52:55 / 11:54:27, after the newest product source (`client_dispatch.cpp`
11:51, the files of both commits 11:45). Test objects: `http_client_model_test.cpp.o` 11:50 / 11:54 / 11:55 (source
11:16), `ext_framework_defects_test.cpp.o` 12:19 / 11:54 / 11:55 (source 11:53).

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-close/` (nothing else written):

- `S/m3_close.cpp` (binaries `S/mc_{release,asan,tsan}`): reproducers on public headers, Catch2, Boost.Asio, and the
  scripted peer of `tests/concurrency/cm_http_peer.hpp`. Step 3 adds a logging TCP proxy (`LoggingProxy`) between
  the client and a 2026-07-28 `StreamableHttpServerRunner`: it records every JSON-RPC method the client sends, which
  side closes a connection that carried `subscriptions/listen`, and can withhold (and later let through) the
  server's bytes on such a connection.
- `S/run_m3.py`: `tmp/m3-last/run_m3.py` with `DIR`/default source changed (timeout per run; a stalled process is
  sampled by the case itself or by the runner before it is killed). `S/tags.txt`: the 40 tags run.
- `S/mutate.py`: `tmp/m3-last/mutate.py` with a new mutant list. A text-edited copy of one product source is
  compiled with the exact compile command of the build and linked before the archives into a relink of the
  existing test objects, or into a link of `mc_<build>.o`. Controls `control-*` = the same relink without a mutant.
- Logs: `S/run_mc_{release,asan,tsan}.log`, `S/mutate_{release,release2,asan,tsan}.log`, per run `S/logs/*`,
  `S/mutants/*`, stack samples `S/logs/sample_*.txt`. Summaries: `python3 S/summarize.py [tags]`, `python3 S/mutsum.py`.
- No ASan/UBSan report and no TSan data race or lock report in any log. TSan reports only `thread leak` at `_Exit`
  in runs that abandon on purpose (rc 66 instead of 77/86: the stalls below and the abandoning mutants).

Commands (from `S`):
- `MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --builds <release|asan|tsan> --runs 3 --timeout 150 $(< tags.txt)` -> `run_mc_<build>.log`
- `CONTROL=0 BUILD_KEY=<build> RUNS=3 python3 mutate.py control-model control-defects rd-ignored rd-uncapped rd-on-io rd-never-asked rd-throw-continues rd-no-frame rd-pause-blocks rd-under-lock endpoint-cancel-out close-stream-always close-stream-never close-stream-never-008 follow-up-out loop-run-check-out mc-rd-no-frame mc-close-stream-never mc-loop-run-check-out` -> `mutate_<build>.log`
  (Release: the same list in `mutate_release.log`, plus `control-extra control-extra-defects loop-run-check-out-l1 close-stream-never-008` in `mutate_release2.log`)

Correction to the brief, item 2: `src/transport/http/client.cpp` is not part of `7f922a5` (`git show --stat`).
`endpointRequest.cancellation = cancellation;` (`client.cpp:1318`) is from `38c5116` (`git blame`); `7f922a5` only
adds the test "stop returns while the peer holds the first GET of the legacy HTTP+SSE fallback".

## B1 (blocking): `Client::stop()` waits for the server's answer to a `subscriptions/listen` over a transport of the application

Code:
- `ebcb4e3`, `src/client/client_subscriptions.cpp:61-68`: only a `transport::detail::HttpClientTransport` is asked to
  end the listen's response stream; every other transport, also one of the application that forwards to the transport
  of `makeStreamableHttpClientTransport()`, takes the `notifications/cancelled` path. Before `ebcb4e3` such a transport
  could forward the public virtual `Transport::closeRequestStream()` (`include/mcp/transport/transport.hpp` at
  `5214888`, lines 104-119) [read-only].
- `src/client/client_core.cpp:621-631`: `stopTransportAndRequests()` calls `cancelSubscriptionsForStop()` before
  `transport->stop()`. `cancelSubscriptionsForStop()` (`client_subscriptions.cpp:93-130`) sends
  `notifications/cancelled` through `sendNotificationWithoutProbe()` (`client_dispatch.cpp:903-916`) ->
  `Session::sendNotification()` -> the synchronous `Transport::send()`. `cancelListenOnWire()`
  (`client_subscriptions.cpp:342-369`, reached by `cancelSubscription()`, `ClientSubscription::cancel()` and the timeout
  of `listen()`) does the same.
- The wrapped SDK transport's `send()` (`streamable_http_client_transport.cpp:208-234`) waits for its exchange. With
  `serializeExecutorCalls = true`, the default (`streamable_http_client_options.hpp:70-74`), the executor calls take
  turns (`client.cpp:2189-2194`), and the turn is held by the listen request's executor call while it waits for the
  response head. Nothing cancels that call: only `transport->stop()` would, and it comes after.

Reproducer (`m3_close.cpp`, `runCancel()` with `Wiring::kApplication`): `ForwardingTransport` forwards `attach`,
`start`, `stop`, `isRunning`, `send`, `asyncSend` to `makeStreamableHttpClientTransport(options, HttpClientRuntime::execute, ...)`
(header state set to 2026-07-28, otherwise the client never selects 2026-07-28, see R6), given to `attachTransport()`;
`ClientProtocolMode::kStateless`; the proxy withholds the server's bytes on the listen connection.

| Tag | What | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| `[mc-app-stop-withheld]` | `dispatchSubscriptionListen()`, request on the wire, then `Client::stop()` | 3/3 `Client::stop() while the server withholds the answer to a listen did not return within 20000 ms` | 3/3 same | 3/3 same (rc 66) |
| `[mc-app-timeout-withheld]` | `listen()` with `timeout` 500 ms, `cancelOnTimeout` | 3/3 listen() had not returned after 5000 ms; then `Client::stop() while listen() is stuck after its timeout did not return within 20000 ms` | 3/3 same | 3/3 same (rc 66) |
| `[mc-cancel-app]` (timeout case) | same as above inside the matrix | 3/3 same | 3/3 same | 3/3 same (rc 66) |
| `[mc-app-stop-withheld-late]` | as the first row, the withheld bytes let through 3000 ms after `stop()` began | 3/3 `stop() 3013..3017 ms` | 3/3 `3033..3035 ms` | 3/3 `3050..3057 ms` |
| `[mc-sdk-stop-withheld]` (control) | the same with the SDK transport given to `attachTransport()` directly | 3/3 `stop() 0 ms`, listen connection closed by the client, no `notifications/cancelled` | 3/3 same | 3/3 same |
| `[mc-app-stop-withheld-noserial]` (control) | first row with `serializeExecutorCalls = false` | 3/3 `stop() 4..5 ms` | 3/3 `24..25 ms` | 3/3 `50..51 ms` |
| `[mc-app-timeout-withheld-noserial]` (control) | second row with `serializeExecutorCalls = false` | 3/3 `listen() threw after 513..515 ms` | 3/3 `532..535 ms` | 3/3 `555..559 ms` |

Sample (`S/logs/sample_mc-app-stop-withheld_29141.txt`, the same in every stalled run): the stopping thread is in
`Client::Core::stop` -> `stopTransportAndRequests` -> `cancelSubscriptionsForStop` -> `sendNotificationWithoutProbe`
-> `Session::sendNotification` -> `ForwardingTransport::send` -> `StreamableHttpClientTransport::send` ->
`StreamableHttpClient::send` -> `WaitingCaller::wait`; the only blocking thread is in `Operation::runInTurn` ->
`executeOnce` -> `callBlockingExecutor` -> `HttpClientRuntime::Impl::execute` -> `executeOnRuntime` ->
`WaitingCaller::wait` (the listen exchange).

Consequence: with a transport of the application over the SDK's HTTP transport and the default options,
`Client::stop()` (and `~Client()`), `cancelSubscription()`, `ClientSubscription::cancel()` and a `listen()` whose
timeout expired return only when the server sends the response head of the listen; a server or a proxy that never
does keeps them forever (`[mc-app-stop-withheld-late]` shows the wait ends exactly when the server answers). Nothing
in `client.hpp`, `transport.hpp` or the option headers forbids such a transport; `listen()` documents that it throws
when the acknowledgment does not come within `options.timeout` (`client.hpp:320-329`).
Attribution [read-only]: the path predates `ebcb4e3` for a transport that did not override the removed virtual
(the old default returned false and took the same path); `ebcb4e3` removes the only way an application transport
had to avoid it. The root cause is the synchronous cancel notification sent before the transport is stopped,
through a transport whose executor turn the listen holds.

## Step 1: `reconnectDelay`

All [reproduced], 3/3 per build pass unless named; figures are Release run 1 (ASan/TSan within a few ms).

| Probe (tag) | Observed |
|---|---|
| transport's `stop()` inside the hook (`[mc-rd-stop-inside-transport]`) | `stop() inside the hook returned after 0 ms; transport running=0; GETs within 800 ms after the hook returned=0` |
| `Client::stop()` inside the hook while another thread runs `Client::stop()` (`[mc-rd-stop-inside-concurrent]`) | inside `0 ms`; the other thread's `stop()` `returned after 201..206 ms, after the hook returned; GETs after both=0` |
| hook answers -5 ms / 0 / `milliseconds::min()` / `max()` under a 100 ms limit (`[mc-rd-negative]`, `-zero`, `-min`, `-max-limited`; `maxRetryAttempts` 5, default pause 60 s) | each `within 2 s GETs=6, hook attempts=[1,2,3,4,5], reports=6`; `stop()` 0..1 ms, `GETs after it=0` |
| `max()` with `maxRetryDelayMilliseconds = 0`, then stop, drop, `shutdown()`, `~Runtime` (`[mc-rd-max-nolimit]`) | `GETs=1, hook calls=1; stop() 0 ms, drop 0 ms, Runtime::shutdown() 0 ms, ~Runtime 0 ms` (the pause is a 49.7-day timer, R8) |
| hook drops the last `Client` handle; the client owns the only runtime handle (`[mc-rd-drop-last]`) | `client destroyed inside the hook=1; GETs within 1 s after the hook=0`; no sanitizer report |
| `Client::stop()` 200 ms into a 1000 ms hook (`[mc-rd-stop-during-hook]`) | `Client::stop() returned after 798..805 ms; hook calls in progress when it returned=0; hook calls after it=0; GETs after it=0` |
| transport `stop()` + `start()` during a 600 ms hook of the old run (`[mc-rd-restart-during-hook]`) | `stop() returned after 601..605 ms (after the hook returned); GETs in the 1000 ms after start() without a new handshake=0` |
| `stop()` + `start()` from inside the hook (`[mc-rd-restart-inside-hook]`) | `GETs in the 1000 ms after the hook returned ...=0`; a new handshake starts the new run's loop (65 GETs, 65 hook calls) |
| manual runtime, `Client::stop()` inside the hook / from another thread (`[mc-rd-manual-stop-inside]`, `-outside`) | `hook calls=2, all on the polling thread=1; stop() 0 ms; GETs after stop=0; hook calls after stop=0` |
| `Runtime::shutdown()` 100 ms into an 800 ms hook (`[mc-rd-shutdown-during-hook]`) | `Runtime::shutdown() returned after 695..702 ms (after the hook returned); Client::stop() then 0 ms; GETs after shutdown=0; hook calls after shutdown=0` |
| `shutdown()` while the hook is queued behind a busy blocking thread (`[mc-rd-shutdown-while-posted]`) | `Runtime::shutdown() returned after 796..805 ms` (the busy job); `hook calls in all=0`; `Client::stop() then 0 ms` |
| `Client::stop()` while the hook is queued behind a busy blocking thread (`[mc-rd-busy-blocking]`) | `Client::stop() returned after 0 ms (busy job still running then=1); hook calls in all=0, after stop()=0; GETs after stop()=0` |
| attempts (`[mc-rd-attempts]`, `maxRetryAttempts` 3) | `GETs=4, hook attempts=[1,2,3], reports=4` |

The two shutdown probes break the documented order (`runtime.hpp:75-77`: stop the clients first) and are informative.
A pause keeps no thread: the hook returns before the timer is armed on the I/O executor
(`streamable_http_client_transport.cpp:606-645`); `[mc-rd-busy-blocking]`, `[mc-rd-max-nolimit]` and the test
"the pause that reconnectDelay chose keeps no thread" agree.

## Step 2: the listen loop without the counter

[reproduced], 3/3 per build pass:

| Probe | Observed |
|---|---|
| failing GET, no hook, `maxRetryAttempts` 3 (`[mc-loop-fail]`) | `GETs=4, reports=4` (one report per failure) |
| held GET ended by the transport's `stop()` / by `Client::stop()` (`[mc-loop-stop-hold]`, `[mc-loop-client-hold]`) | `stop() 0..1 ms; held GET closed by the client=1; reports=0; GETs after stop=0` |
| 30 x `start()`/handshake/`stop()` with the peer holding, failing, closing, or mixing (`[mc-loop-restart-hold|fail|close|mix]`) | every round opened its GET; `GETs while stopped=0`, `reports while stopped=0`; reports only for real failures (fail: 36..43 for 38..43 GETs; hold and close: 0) |
| the same with a zero-pause hook and `stop()` from another thread while the loop spins (`[mc-loop-stop-race]`) | 807..2835 GETs per run, `GETs while stopped=0`, `reports while stopped=0`, longest `stop()` 4 ms |
| closing peer that refuses the DELETE (`[mc-loop-restart-close-nodelete]`) | 24..29 reports `SSE stream terminated before delivering the JSON-RPC response.` per 30 rounds (R4) |

A listen result between the moment `stop()` takes the run (`:152-160`) and the moment it closes the streams (`:167`,
`:176`) [read-only]: an error enters the scope, `isCurrentRun()` is false, and it is dropped without report or retry
(`:529-532`). A success continues the loop of the old run (`:538-566` has no run check, unchanged by the commits); the
next GET is either cancelled by `closeLiveStreams()`, or fails in `PollListenOperation::start()` on the changed close
generation (`client.cpp:2914-2919`) or in the guarded executor (`running_` false, `:70-97`), and that error is dropped.
Callers that relied on `closeStreams()` on a transport that keeps running [read-only]: none. At `5214888` the only
callers were `Client::Core::stopTransportAndRequests()` (`client_core.cpp:629`, directly followed by `stop()`) and the
transport's own `stop()` (`:164`). The `reopen` flag was set only for an error after `closeStreams()`, i.e. on a run
being stopped. A session that ended with 404 ends the loop by the 404 answer and restarts it on
`notifications/initialized`; in legacy mode open/poll throw after the fallback (`client.cpp:2804-2807`, `2901-2904`)
and end the loop: neither involved `closeStreams()`.

## Step 3: cancelling a listen after the removal

[reproduced], 3/3 per build with identical results; "wire" = what the proxy saw after the cancel; "active" = the
server's `subscriptionRegistry()->activeCount()` 1.5 s later.

| Wiring (2026-07-28) | `cancelSubscription()` | `ClientSubscription::cancel()` | listen timeout 500 ms (answer withheld) | `Client::stop()` |
|---|---|---|---|---|
| `connectHttp(HttpClientOptions)` | future `exception(Subscription cancelled)`; listen connection closed by the client, no `notifications/cancelled`; active 0 | `isActive=0`; same wire | `listen()` threw after ~500 ms (`not acknowledged`); same wire | `stop()` 0 ms; same wire |
| `connectHttp(StreamableHttpClientOptions, executor)` | same | same | same | same |
| `attachTransport(makeStreamableHttpClientTransport())` | `dispatchSubscriptionListen()` throws `requires stateless protocol mode`; nothing on the wire (R6) | `listen()` throws the same | the same | the same |
| same, header state set to 2026-07-28 | as `connectHttp` | as `connectHttp` | as `connectHttp` | as `connectHttp` |
| transport of the application forwarding to the above | future ends; `notifications/cancelled` with `requestId` on the wire; listen connection stays open; active 1 (R5) | `isActive=0`; same wire | stall, B1 | `stop()` 0..1 ms: `notifications/cancelled`, then the stream is closed by `stop()`; with the answer withheld: B1 |

On 2025-11-25 (`[mc-cancel-legacy]`, every wiring, `kLegacy`, `initialize` success): `listen()` and
`dispatchSubscriptionListen()` throw `... requires stateless protocol mode (2026-07-28 and later)`, no listen request
and no `notifications/cancelled` reach the wire, `stop()` 0 ms.

## Step 4: the endpoint GET of the legacy fallback

[reproduced] 3/3 per build: peer holds `GET /events`; `Client::stop()` from another thread on a 1/1/1 runtime
(`[mc-legacy-hold-thread]`): `returned after 0 ms (peer released before=0); initialize then: error(Client stopped before
response was received.); blocking executor runs new work=1`. Manual runtime polled by another thread
(`[mc-legacy-hold-manual]`): `returned after 0 ms`, `poll() returns in the next 300 ms=209..222`.
Another send's GET [read-only]: `beginLegacyFallback()` (`client.cpp:1305-1334`) runs inside the legacy turn of the
send whose lease cancellation it carries, and only while `legacyState` is empty; a later send that begins the
fallback does so with its own cancellation in its own turn. A lease's cancellation is cancelled only by
`closeLiveStreams()` (all of them) or by `closeRequestStream(id)`, which returns before touching anything unless
2026-07-28 was negotiated (`client.cpp:1817-1829`), never the case in legacy mode. So it cannot end another send's GET.

## Step 5: do the tests fail without their change?

Each mutant: 3 runs per build; controls (unmutated relink) 3/3 pass in every build for every case.

| Test | Mutant (what is taken out) | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| "reconnectDelay is asked on the blocking executor ..." | `rd-on-io` (posted to the I/O executor) | 3/3 fail `:854` | 3/3 | 3/3 |
| same | `rd-never-asked` (`if (true)`: the code before `7f922a5`) | 3/3 fail `:853` | 3/3 | 3/3 |
| "the listen loop pauses as long as reconnectDelay says ..." | `rd-ignored` (answer ignored) | 3/3 fail `:877` | 3/3 | 3/3 |
| same | `rd-uncapped` (clamp to the limit removed) | 3/3 fail `:895` | 3/3 | 3/3 |
| "the pause that reconnectDelay chose keeps no thread ..." | `rd-pause-blocks` (pause slept on the blocking thread) | 3/3 abandon `:926` (rc 86) | 3/3 | 3/3 (rc 66) |
| "stop called inside reconnectDelay returns" | `rd-under-lock` (hook called under `mutex_`) | 3/3 `CM-ABANDON` (rc 86) | 3/3 | 3/3 (rc 66) |
| "what reconnectDelay throws is reported and ends the listen loop" | `rd-throw-continues` | 3/3 fail `:1016` | 3/3 | 3/3 |
| the five above | `rd-never-asked` | all five fail 3/3 (`:853`, `:877`, `:922`, abandon, `:1011`) | same | same |
| the five above | `rd-no-frame` (hook called outside the frame `stop()` waits for) | 3/3 pass, all five | 3/3 pass | 3/3 pass (R1) |
| "stop returns while the peer holds the first GET of the legacy HTTP+SSE fallback" | `endpoint-cancel-out` (`client.cpp:1318`) | 3/3 fail `:153` | 3/3 | 3/3 |
| `[F1-P-615]`, `[F1-N-613]` | `close-stream-always` (every transport treated as one that ends the stream) | 3/3 fail `:2188` / `:2240` | 3/3 | 3/3 |
| same | `follow-up-out` (`client_dispatch.cpp:1374`, the claim of the commit message) | 3/3 fail `:2188` / `:2240` | 3/3 | 3/3 |
| `[F1-N-614]`, `[F1-P-895]` | `close-stream-always`, `close-stream-never`, `follow-up-out` | 3/3 pass under all three | same | same (R2) |
| the four `ebcb4e3` tests | `close-stream-never` (SDK transport not recognised: `notifications/cancelled`) | 3/3 pass | 3/3 pass | 3/3 pass (R2) |
| `[F1-P-008]` (existing, not rewritten) | `close-stream-never` | 3/3 fail `:868` | 3/3 | 3/3 |
| `[CM-P-103]`, `[CM-N-109]`, `[CM-P-102]`, "the pause that reconnectDelay chose keeps no thread ...", "stop called inside reconnectDelay returns" | `loop-run-check-out` (`if (false && !isCurrentRun(run))`) | 3/3 pass | 3/3 pass | 3/3 pass (R3) |

Reproducers against mutants: `mc-rd-no-frame` -> `[mc-rd-stop-during-hook]` 3/3 per build `hook calls in progress when
it returned=1` (fails `m3_close.cpp:781`). `mc-close-stream-never` -> `[mc-cancel-http]` 3/3 per build: after
`cancelSubscription()`/`cancel()`/timeout `notifications/cancelled=1`, the listen connection stays open, active 1.
`mc-loop-run-check-out` -> `[mc-loop-stop-hold]`, `[mc-loop-restart-hold]`, `[mc-loop-restart-mix]`,
`[mc-loop-stop-race]` 3/3 per build unchanged (no report or GET while stopped).

Result: every test `7f922a5` added fails without its part of the change. Of the `ebcb4e3` tests, F1-P-615 and
F1-N-613 fail without the follow-up cancel (as the commit message says) and when every transport is treated as one
that ends the stream; F1-N-614 and F1-P-895 fail under none of the three mutants; the new `dynamic_pointer_cast` is
guarded by the existing F1-P-008, not by the rewritten tests; the removal of the counter is guarded by none.

## Step 6: the changed statements

- `client.hpp:426-434` (`stop()` waits for `reconnectDelay`; from inside it does not wait for another thread's stop):
  as stated (`[mc-rd-stop-during-hook]`, `[mc-rd-stop-inside-concurrent]`). Not stated: a call that is only queued is
  not waited for and does not run afterwards (`[mc-rd-busy-blocking]`). [reproduced]
- `runtime.hpp:72-77` (`shutdown()` joins a thread inside a hook when it has returned): as stated
  (`[mc-rd-shutdown-during-hook]`: returned 695..702 ms in, after the 800 ms hook). [reproduced]
- `streamable_http_client_options.hpp:34-37` (`defaultRetryMilliseconds`: zero = 1 s, capped): matches
  `listenRetryDelayOf()` and `client.cpp:921-929`. `:38-42` (`waitBeforeReconnect`): matches the poll/resume backoff;
  not called for the failure pause of the loop. `:44-52` (`reconnectDelay`): attempt numbering, cap, blocking
  executor / `poll()`, `stop()` waits and may be called inside, throw ends the loop, `StreamableHttpClient` never calls
  it (`reconnectDelay_` is only used by the transport): as stated (`[mc-rd-attempts]`, `[mc-rd-max-limited]`,
  `[mc-rd-manual-*]`, the test "what reconnectDelay throws ..."). Not stated: negative answers mean 0, and with `maxRetryDelayMilliseconds = 0` the cap is
  `UINT32_MAX` ms (R8). [reproduced]
- `http_client_options.hpp` (`reconnectDelay`: "See StreamableHttpClientOptions::reconnectDelay"; runtime paragraph):
  wording, R7. [read-only]
- `streamable_http_client_transport.hpp:28-32`: as stated (`[mc-loop-fail]`: one report per failure,
  `maxRetryAttempts` retries; `[mc-rd-attempts]`). [reproduced]
- `CHANGELOG.md:26-28` (Added `reconnectDelay`): as stated, wording R7. `:75-78`: as stated (`[mc-loop-restart-*]`:
  every round opened its GET). `:153-158`: as `client.hpp`. [reproduced]
- `CHANGELOG.md:122-125` (Removed `Transport::closeStreams()`/`closeRequestStream()`): "a transport is stopped with
  `stop()`, which ends its response streams" and "a transport written by an application gets
  `notifications/cancelled`, as before" match the code (`[mc-cancel-app]`). "Only the SDK's own Streamable HTTP
  transport cancels a `subscriptions/listen` by ending its response stream": true for `connectHttp` (both overloads);
  for that transport given to `attachTransport()` only if the application sets the header state to 2026-07-28 itself
  (R6). The entry does not say that an application transport that sends through the SDK's HTTP transport now has no
  way to end the stream, and B1 follows from that. [reproduced]

## Remarks

- R1 (untested promise). With the frame removed (`rd-no-frame`), all five new `reconnectDelay` tests pass 3/3 per
  build, so "stop() waits for a call that is in progress" has no test; `[mc-rd-stop-during-hook]` catches it 3/3 per
  build. [reproduced]
- R2 (what the rewritten tests guard). F1-N-614 and F1-P-895 pass under `close-stream-always`, `close-stream-never`
  and `follow-up-out`; none of the four rewritten tests fails when the SDK's transport is not recognised and
  `notifications/cancelled` replaces the end of the stream; F1-P-008 does. [reproduced]
- R3 (dead-looking check). `isCurrentRun()` in the error branch (`:529`) changes nothing observable in any test or
  reproducer: an error of a run `stop()` has taken is also dropped by `reportLater()`'s `tryEnter()` and by the retry
  timer's `tryEnter()` once the scope is closed. It only matters between `run_ = nullptr` and `deliveries.close()`.
  Harmless; untested. [reproduced]
- R4 (pre-existing, spurious report). After `stop()`/`start()` of a transport whose last GET ended normally and whose
  DELETE did not succeed (405, no session, manual runtime, timeout), the new run's first poll fails with `SSE stream
  terminated ...`, which is reported and costs one retry pause: `closeLiveStreams()` bumps the close generation but
  leaves `listenState` (`client.cpp:1782-1815`, `2914-2919`). `[mc-loop-restart-close-nodelete]` 24..29 per 30 rounds,
  every build. At `5214888` the new run's counter snapshot was taken after the old run's stop, so it was reported
  too [read-only].
- R5 (server side, out of scope). Over a transport of the application, `notifications/cancelled` for a stateless
  listen sent on another POST is ignored by the SDK's own server: the stream and the server's subscription stay open
  until `Client::stop()` (active 1 after 1.5 s, 3/3 per build), while `client.hpp:310-312` says the server then closes
  the stream. Each cancel-and-listen-again leaves one more open stream. [reproduced]
- R6 (pre-existing). `attachTransport(makeStreamableHttpClientTransport(...))` with default options: the client's
  `server/discover` probe falls back to `kLegacy`, so `listen()` is unavailable; the client writes the negotiated
  version only into the header state of `connectHttp()` (`client_core.cpp:498`). Presetting
  `options.headerState->setProtocolVersion("2026-07-28")` makes it work; that is not documented. [reproduced]
- R7 (wording). `HttpClientOptions::reconnectDelay` refers to `StreamableHttpClientOptions::reconnectDelay`, whose
  "Unset: `defaultRetryMilliseconds`" has no counterpart in `HttpClientOptions`: through `connectHttp(HttpClientOptions)`
  the pause is 1 s (`kDefaultRetryMilliseconds`). `CHANGELOG.md:27` says the same. The hook runs on the blocking
  executor of the client's runtime (`config.runtime = runtime_`, `client_core.cpp:507`), also when
  `HttpClientOptions::runtime` names another runtime. [read-only]
- R8 (no cap at 0). With `limits.maxRetryDelayMilliseconds = 0` the answer is capped at `UINT32_MAX` ms (49.7 days,
  `:340-344`); `stop()` does not cancel a pending pause timer, which then holds the `Run` until it fires or the
  runtime is destroyed. `[mc-rd-max-nolimit]`: no effect on `stop()`, `shutdown()` or `~Runtime` (0 ms). [reproduced]
- R9 (CHANGELOG). The Removed entry calls the two virtuals "Unreleased" while the `[0.3.0] - 2026-12-05` section still
  lists `Transport::closeRequestStream()` as added (`CHANGELOG.md:334`); the same style as the existing
  `Client::waitForDeferredDeletions()` entries (`:120-121`, `:329-331`). [read-only]
- R10 (`F1-N-645` section 2 deleted). The transport-level variant (stop/start clears early-cancelled ids) is no longer
  reachable through the public API (the virtual is gone); `stop()` still calls `closeLiveStreams()` (`:167`), which
  section 1 tests. [read-only]

## What I did not look at

- Windows, `build/linux-ci`, `build/cm-authoff`; full test suites (only the named cases, through relinks).
- The code before the commits was not built: every "before `ebcb4e3`" statement is [read-only].
- The server side, including why the SDK's server ignores `notifications/cancelled` for a stateless listen (R5).
- `reconnectDelay` together with a token provider, `dnsResolver` or `addressFilter` on a one-thread blocking executor;
  `waitBeforeReconnect`; TLS; several clients sharing one transport; a session ended by 404 while a GET is held.
- Whether B1 also occurs with an application transport that does not wrap the SDK's HTTP transport (it depends on
  what that transport's `send()` waits for).
