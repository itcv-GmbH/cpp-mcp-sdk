Verdict: MATCH

# Gate M3: narrow check of one commit (`38c5116`)

Reviewer: M3LastCheck (independent; wrote neither the code nor the earlier reports). Date: 2026-12-09.
Code under review: worktree `.worktrees/rt`, branch `rt/work`, HEAD `5214888`, product commit `38c5116`
(`git diff 38c5116 HEAD -- src include tests CHANGELOG.md` is empty; working tree clean). Builds used, not rebuilt:
`build/cm` (Release), `build/cm-asan` (ASan+UBSan), `build/cm-tsan` (TSan). Their `libmcp_sdk.a` were written
09:40:06 / 09:40:53 / 09:40:59, after `src/transport/http/client.cpp` (09:39:05); the objects of `client_core.cpp`,
`streamable_http_client_transport.cpp` and `http_client_model_test.cpp` are newer than their sources too.

Scratch directory `S` = `/Users/ben/Development/ordis/mcp/tmp/m3-last/` (nothing else written):

- `S/run_m3.py`: the runner of `tmp/m3-turns-final-after` with `DIR` changed (timeout per run; a stalled run is
  sampled before it is killed).
- `S/m3_last.cpp` (binaries `ml_*`): new reproducers, public headers + Catch2 + Boost.Asio (`MiniPeer` of
  `m3_turnsfinal.cpp`, a controllable variant of it, and a TLS peer on Boost.Asio SSL with
  `tests/fixtures/tls-localhost-*.pem`). `S/m3_last2.cpp` (`ml2_*`) = the same plus `[ml2-cancel-race]`.
  `S/m3_turnsfinal.cpp` (`tf_*`): the earlier F1/F2 reproducers, only the sample path changed.
- `S/mutate.py`: `tmp/m3-turns-final/mutate.py` with a new mutant list. A text-edited copy of a product source is
  compiled with the exact compile command of the build and linked before the archives, into a relink of the existing
  test objects (with an unmutated relink as control) or into a link of `ml_<build>.o`.
- Logs: `S/run_ml.log`, `S/run_tf.log`, `S/run_ml2.log`, `S/mutate_{release,asan,tsan}.log`,
  `S/mutate_ml_{release,asan,tsan}.log`; per run `S/logs/*`, `S/mutants/*`; stack samples `S/logs/sample_*.txt`.
  No ASan/UBSan report in any log. TSan reports only in the step-4 mutant runs that abandon (`thread leak` of
  `ScriptedPeer` threads at `_Exit`, `S/mutants/fix-out*__tsan__mutant__*`), none in a run of the code under review.

Commands (all from `S`):
- `M3_SRC=m3_last.cpp M3_BIN=ml MCP_SDK_ALLOW_MACOS_CRASH_REPORTER=1 python3 run_m3.py --runs 3 --timeout 120 <every [ml-*] tag>` -> `run_ml.log`
- `M3_SRC=m3_turnsfinal.cpp M3_BIN=tf ... python3 run_m3.py --runs 3 --timeout 120 "[tf-legacy-filter]" "[tf-legacy-filter-two-threads]" "[tf-legacy-nofilter]" "[tf-modern-filter]" "[tf-legacy-filter-two-clients]" "[tf-legacy-filter-one-client]" "[tf-legacy-filter-t1]" "[tf-legacy-filter-t1-alone]" "[tf-manual-legacy]" "[tf-manual-modern]"` -> `run_tf.log`
- `M3_SRC=m3_last2.cpp M3_BIN=ml2 ... python3 run_m3.py --runs 3 --timeout 150 "[ml2-cancel-race]"` -> `run_ml2.log`
- `BUILD_KEY=<release|asan|tsan> RUNS=3 python3 mutate.py fix-out fix-out-core` -> `mutate_<build>.log`
- `BUILD_KEY=<release|asan|tsan> RUNS=3 python3 mutate.py ml-fix-out ml-q3-out` -> `mutate_ml_<build>.log`

Mutants: `fix-out` = the new branch of `executeOnce()` disabled (`if (false && impl->requestExecutor && ...)`,
`client.cpp:2206`); `fix-out-core` = `client_core.cpp:445` (`config.requestExecutor = ...`) removed; `ml-fix-out` =
`fix-out` linked into the reproducer ("before" for the new path); `ml-q3-out` = `client.cpp:1318`
(`endpointRequest.cancellation = cancellation;`) removed.

## F1, F2 and Q1..Q5

| ID | Result | Evidence |
|---|---|---|
| F1 | closed | `executeOnce()` (`client.cpp:2202-2211`): with the SDK's executor (`client_core.cpp:442-445`, plumbed by `makeClient()` `streamable_http_client_transport.cpp:347-355`) an operation whose driver has a thread and whose request has no `streamResponse` calls `callBlockingExecutor()` on that thread -> `HttpClientRuntime::execute()` -> `executeOnCallingThread()` (`http_client_runtime.cpp:1381-1400`: own `io_context`, resolver and filter inline). The exchanges of a legacy send are `executeBlocking()` (`client.cpp:1141-1149`, a `CallerDriver` on the send's thread), so all three (`:1319`, `:1440`, `:1494`) take that branch. [reproduced] 3/3 per build pass: `[tf-legacy-filter]` `initialize within 10 s: success; address filter calls=4`, `[tf-legacy-filter-t1]` `the worker's synchronous send returned, ping success`, `[tf-legacy-filter-two-clients]` `success 2, pending 0`, controls pass (`run_tf.log`). The trigger the earlier check did not run, `dnsResolver`: `[ml-legacy-resolver]` 3/3 per build `initialize within 10 s: success; hook calls=4`; before (`ml-fix-out`) 3/3 per build `initialize within 10 s: pending; hook calls=1; peer saw: [POST /mcp initialize]`. Token provider: `[ml-legacy-token]` 3/3 per build `success`. |
| F2 | closed | Same branch; on `Runtime::manual()` the legacy send runs inside `poll()` and its exchange on that thread's own context. [reproduced] `[tf-manual-legacy]` 3/3 per build `success; poll() calls that returned in the next 500 ms=347..359`; `[ml-manual-legacy-resolver]`, `[ml-manual-legacy-token]` 3/3 per build `success`; before (`ml-fix-out`) `[ml-manual-legacy-resolver]` 3/3 per build `initialize within 10 s: pending`. |
| Q1 | closed | `SendOperation::sendLegacy()` (`client.cpp:2422-2442`) calls `fail()` inside the `TurnWork`; the turn is the by-value parameter of `std::function<void(Turn)>::operator()` (`runInTurn()` `:2009`) and lives until that call returns. No new stall from delivering the failure inside the turn: the client's completion of a failed send reaches the application only through queued callbacks (`onOutboundSendCompleted()` `client_dispatch.cpp:1395-1451` -> `router_.failOutboundRequest()` or `reportError()`, whose reporter is queued by `Core::report()` `client_core.cpp:266-290`). [read-only] |
| Q2 | closed (no path through `Client`) | The property remains (the legacy turn is held while a send's outcome is delivered, now for failures too), but no SDK path makes a synchronous send from there: the only synchronous send made from a send completion is the follow-up cancel of a `subscriptions/listen` (`client_dispatch.cpp:1368-1382`), and a listen needs kStateless mode (`client_subscriptions.cpp:369-372`) while the legacy fallback starts only from an `initialize` answered 404/405 (`client.cpp:1336-1339`), which kStateless does not send (a failed probe switches to kLegacy first, `client_protocol_mode.cpp:756-782`). The synchronous `Session::handleInitializeResponse(response)` reached from `handleResponse()` (`client_dispatch.cpp:1185-1188`) is for error answers only, and `acceptInitializeResponse()` throws for those before it sends (`session.cpp:807-819`). [read-only] |
| Q3 | closed | `beginLegacyFallback()` sets the send's cancellation on the endpoint GET (`client.cpp:1317-1319`). [reproduced] `[ml-q3-endpoint-hold]` (peer holds `GET /events`, then `Client::stop()`) 3/3 per build `stop() returned after 0 ms; initialize then: error(Client stopped before response was received.); blocking executor runs new work within 3 s=1`; `[ml-q3-endpoint-hold-manual]` 3/3 per build `... poll() calls that returned in the next 500 ms=347..367`. With the line taken out (`ml-q3-out`) both 3/3 per build `Client::stop() did not return within 30000 ms` (sample: `Client::Core::stop` -> `StreamableHttpClientTransport::stop` -> `AsyncScope::join`; the blocking thread in `beginLegacyFallback` -> `executeOnCallingThread` -> `kevent`), see remark M1. |
| Q4 | documented as stated | `streamable_http_client_options.hpp:53-56` matches `TurnTaking` (`client.cpp:485-689`): one call at a time, no SDK lock held while it runs. The R7 sentence (`:40-42`) matches `terminateSession()` (`streamable_http_client_transport.cpp:601-637`: `join(sessionTerminationTimeout)`, then `cancel()`; the queued DELETE later fails in `throwIfCancelled()` `client.cpp:2246` and is never sent). [read-only] |
| Q5 | closed | It was a remark on run counts. `[tf-legacy-filter-two-clients]` now passes 3/3 in every build (`run_tf.log`). [reproduced] |

## Blocking defects

None found.

## Step 1: other paths on which a legacy send or a synchronous call waits for a runtime thread

[read-only unless named]
- `streamResponse`: set only by `SendOperation::start()` for a `subscriptions/listen` request under 2026-07-28
  (`client.cpp:1889-1892`, `:2412`). The legacy code never sets it. `Client::sendNotification()` reaches the transport
  through `Session::sendNotification()` -> `Transport::send()` (`session.cpp:625-631`), notifications only; it is the
  only synchronous transport send in `src/` (grep). So no synchronous call or legacy send of a `Client` makes a
  streamed request.
- Token provider: `exchange()` runs it through `driver->user()` (`client.cpp:2109`), the waiting thread for a
  `CallerDriver`; `[ml-legacy-token]` / `[ml-manual-legacy-token]` pass 3/3 per build.
- `waitBeforeReconnect`: not copied by `Client::Core::connectHttp(HttpClientOptions)` (`client_core.cpp:429-441`), so
  the SDK executor never has one; the legacy retry waits with `cancellation->waitFor()` on the send's thread
  (`client.cpp:1176-1202`).
- Live reading, `resumeResponseStream()`: only with `streamResponse` / not called by the transport (its `send()` and
  `asyncSend()` are the only users of the client, `streamable_http_client_transport.cpp:211-273`).
- Listen operations and `terminateSession()`: the transport starts them runtime-driven (`asyncOpenListenStream`,
  `asyncPollListenStream`, `asyncTerminateSession`), so they never take the new branch; unchanged by the commit.

## Step 2: the new path for a synchronous call that is not legacy

All [reproduced], 3/3 per build pass unless named (`run_ml.log`, `run_ml2.log`):

| Probe | Observed (Release run 1; ASan/TSan the same unless named) |
|---|---|
| `Client::stop()` while the peer holds the call (`[ml-sync-stop-hold]`, `-manual`, legacy variants) | `stop() returned after 0 ms; synchronous call ended within 5 s after stop() returned=1 (0 ms after it)`: `threw(SSE stream terminated ...)`, legacy `threw(Operation canceled [system:89])` |
| request deadline 300 ms (`[ml-sync-request-timeout]`, legacy) | `ended after 301 ms: threw(The socket was closed due to a timeout [boost.beast:1])` |
| connect deadline 500 ms, resolver gives `10.255.255.1` (`[ml-sync-connect-timeout]`) | `resolver calls on the calling thread=1; the call ended after 501 ms: threw(... timeout ...)` |
| TLS: peer holds after the handshake, then `stop()`; handshake stalls with `connectTimeout` 600 ms; handshake stalls, then `stop()` (`[ml-tls-*]`) | `ended=1 after 166 ms`, `ended=1 after 602 ms: threw(... timeout ...)`, `ended=1 after 153 ms`; `stop() returned after 0 ms` |
| filter throws / rejects on the calling thread (`[ml-sync-filter-throws]`, `-rejects`, legacy) | `first call: threw(ml filter refuses)` / `threw(Connection refused by address policy ...)`; `second call (filter allows): returned` |
| `stop()` from inside the calling thread's filter, alone / while another thread's `stop()` runs (`[ml-filter-stop-inside]`, `-concurrent`) | `returned after 0 ms`; the main thread's `stop()` `returned after 300..310 ms` (the filter's sleep) |
| 8 threads x 40 calls next to 40 runtime-driven pings, runtime 1/1/1, filter (`[ml-sync-threads]`; legacy 4 x 20) | `synchronous calls ended 320 of 320 (threw 0), pings answered 40 of 40 (success 40)` |
| call made on the runtime's only I/O / handler / blocking thread, filter set (`[ml-sync-on-*]`, legacy) | `ended within 10 s=1: returned`. Before (`ml-fix-out`): on the I/O thread 3/3 per build `ended within 10 s=0: pending` |
| call made from a notification handler, peer holds it, `stop()` (`[ml-sync-in-handler-stop]`, legacy) | `stop() returned after 0 ms; the handler's synchronous call ended=1` |
| `stop()` racing a calling-thread loop, 40 rounds, client dropped right after (`[ml-stop-race]`, legacy) | `rounds=40, calling thread ended after stop() in 40`; no sanitizer report |
| `HttpClientRuntime::cancelInFlight()` every 0.3 ms against 4 x 150 `execute()` (`[ml2-cancel-race]`) | `returned 192, threw 408`, TSan `returned 58, threw 542`; no sanitizer report |

The calling-thread exchange is registered with the shared `ExchangeRegistry` and the request's cancellation; both
are released on the exchange's strand before `own` can be destroyed (`finish()` -> `releaseRegistration()`
`http_client_runtime.cpp:1221-1252`; `clearHook()` waits for a hook running on another thread). A synchronous call
from the thread that polls a manual runtime is forbidden (`runtime.hpp:22-24`) and was not run.

## Step 3: `guardExecutor()` and the stopped transport

[read-only] The blocking form cannot reach the peer after `stop()`. `stop()` stores `running_ = false` under its
mutex before `closeStreams()` (`streamable_http_client_transport.cpp:150-164`). A send whose lease is registered after
`closeLiveStreams()` (both under `Impl::mutex`, `client.cpp:1721-1815`) sees `running == false` in the guard
(`:70-81`) and throws. A send registered before has its cancellation cancelled: `callBlockingExecutor()` checks it
before the executor (`client.cpp:2246`), and `Exchange::start()` runs the hook at once when it was cancelled
(`http_client_runtime.cpp:788-792`) -> `begin()` fails. An exchange already in flight is a hook call
(`client.cpp:2245`), which `stop()` waits for (`waitForHookCalls`, `:175`) after cancelling it. The DELETE goes only
through `asyncTerminateSession()` (the asynchronous form, runtime-driven); `TerminateOperation` is not a hook call
(`client.cpp:2994`). `[ml-stop-race]` supports this: every calling thread ended with the termination error after
`stop()`, 120 rounds per build.

## Step 4: do the two new tests fail without the fix?

Control = the same relink without the mutant object. 3/3 pass in every row.

| Test | Mutant | Release | ASan+UBSan | TSan |
|---|---|---|---|---|
| `... needs no second blocking thread for the address filter` | `fix-out` | 3/3 fail `rc=86 CM-ABANDON: a legacy send waited on the blocking executor for work it had handed to the blocking executor` | 3/3, same | 3/3, same (`rc=66`) |
| same | `fix-out-core` | 3/3, same | 3/3, same | 3/3, same |
| `... completes on a manual runtime that another thread polls` | `fix-out` | 3/3 fail `rc=86 CM-ABANDON: a legacy send inside poll() waited for an exchange that only poll() could run` | 3/3, same | 3/3, same (`rc=66`) |
| same | `fix-out-core` | 3/3, same | 3/3, same | 3/3, same |

Both tests fail without the fix, and without either half of it (the branch or the plumbing). Q1 and Q3 have no test
in the commit (remark M1).

## Step 5: the changed statements

- `http_client_options.hpp:89-97`: matches the code for the exchange (`execute()`, `executeOnRuntime()` and the new
  branch). Wording, see M3. [read-only]
- `streamable_http_client_options.hpp:37-43` (R7) and `:53-56` (Q4): as stated (table, Q4 row). [read-only]
- `CHANGELOG.md:159-164` (turns): as stated; a runtime-driven legacy send keeps its blocking thread from taking the
  turn until it has ended and its outcome is delivered (`client.cpp:2422-2442`). [read-only]
- `CHANGELOG.md:165-168` (`Client::connectHttp(HttpClientOptions)`): as stated for the exchange
  (`[ml-sync-on-*]`, `[ml-sync-threads]`, F1/F2 rows); "no thread of the runtime takes part" does not cover the
  protocol-mode probe that `sendNotification()` may wait for first (M3).

## Remarks

- M1 (Q3 is load-bearing and untested). With the new path every calling-thread exchange is a hook call
  (`callBlockingExecutor()` `enterHookCall()`, `client.cpp:2245`), and the transport's `stop()` waits for hook calls.
  An exchange whose request carries no closeStreams-cancellable cancellation would therefore hang `Client::stop()`
  itself, not only the thread: `ml-q3-out` shows it 3/3 per build (`Client::stop() did not return within 30000 ms`).
  Every exchange the `Client` can make on a calling thread carries the lease's cancellation now (`client.cpp:1318`,
  `:1436`, `:1493`, `:2413`), but no test guards it; `[ml-q3-endpoint-hold]` is a ready shape. [reproduced]
- M2 (`stop()` now waits for the resolver and filter of a calling-thread exchange). The `dnsResolver` and
  `addressFilter` of a synchronous call or legacy send now run inside the hook call, so `Client::stop()` waits for them:
  `[ml-filter-blocks-stop]` (filter sleeps 2000 ms, `stop()` 200 ms into it) 3/3 per build `stop() ... returned after
  1792..1808 ms`. Before, that filter ran on the blocking executor and `stop()` did not wait (`ml-fix-out`: the filter
  never ran on the calling thread, `REQUIRE` at `m3_last.cpp:948` fails 3/3 per build). Bounded by application code,
  and `stop()` from inside such a filter is exempt (`[ml-filter-stop-*]`), but `client.hpp:430-432` names only the
  token provider, `waitBeforeReconnect` and a RequestExecutor as hooks that `stop()` waits for. By reading, the same
  holds for a system DNS lookup of a calling-thread exchange (Asio cannot interrupt `getaddrinfo`; not run).
- M3 (wording). `http_client_options.hpp:94-96` and `CHANGELOG.md:165-168` say "a call of a Client that waits on the
  calling thread (`sendNotification()`)". The typed synchronous calls (`listTools()`, `callTool()`, ...) also wait on the
  calling thread, but their requests go through `asyncSend()` and the runtime. And `sendNotification()` in kStateless
  mode first waits for the `server/discover` probe, which is runtime-driven and bounded by `kDiscoverProbeTimeout`
  (`client_dispatch.cpp:897-901`, `client_protocol_mode.cpp:630-663`, documented in `client.hpp:412-415`). [read-only]
- M4 (pre-existing, improved). `Runtime::shutdown()` while a runtime-driven legacy send waits for a silent peer does not
  return until `Client::stop()`: `[ml-shutdown-legacy-inflight]` 3/3 per build `Runtime::shutdown() returned within
  5 s=0; Client::stop() then returned after 0 ms; shutdown() returned within 5 s after that=1` (sample:
  `WorkerGroup::joinAll()`, the blocking thread in `executeOnCallingThread` -> `kevent`). Before the commit
  (`ml-fix-out`) it is worse: 3/3 per build `... after that=0`. This follows from documented behaviour (a legacy send
  keeps its blocking thread until it has ended, `CHANGELOG.md:163-164`; `shutdown()` joins owned threads,
  `runtime.hpp:72-74`). [reproduced]
- M5 (improvement). A synchronous call made on the runtime's only I/O thread now completes; before, 3/3 per build
  stalled (step 2 table).

## What I did not look at

- Windows, `build/linux-ci`, `build/cm-authoff`; full test suites (only the two new cases, through relinks).
- A system DNS lookup that hangs inside a calling-thread exchange (M2, read only); a `dnsResolver` that throws.
- A synchronous call from the thread that polls a manual runtime (forbidden, `runtime.hpp:22-24`).
- The public `StreamableHttpClient` with an application `RequestExecutor` (its path is unchanged by the commit), and the
  synchronous `resumeResponseStream()`, listen and `terminateSession()` methods, which the transport does not call.
- `TurnTaking` itself, client core beyond the Q1/Q2 traces and the probe (M3), stdio, server, auth, tasks.
- The step-4 mutants for Q1 and Q3 in the test suite (there are no tests for them); Q1 was not run.
