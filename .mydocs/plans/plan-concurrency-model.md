# Plan: one concurrency and lifetime model for cpp-mcp-sdk

Status: adopted by the owner on 2026-12-06; on 2026-12-06 the owner clarified that adoption authorises implementing the packages, not T0 alone. T0 was carried out on branch `feat/concurrency-model` (created from `refactor/split-large-sources`; record in Appendix D, state **partial**). Package H0 is implemented on branch `fix/concurrency-h0` (created from `feat/concurrency-model` at `dea87dd`; record in Appendix E). Gates M0 and M1 are not declared: declaring gates, pushing, merging, tagging and publishing remain with the owner (section 14). Baseline: `refactor/split-large-sources` at `f9ef667` (two commits ahead of `main` at `ecd9423`). Every `file:line` anchor in sections 1 to 17 and in rows G-01 to G-73 refers to that commit; T0 item 7 has since moved the contents of `src/transport/http/runtime.cpp` to `http_client_runtime.cpp` and `http_server_runtime.cpp`.

This file is committed (owner decision of 2026-12-06, D10), not pushed. The audit reports it rests on are saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/`.

Adoption authorises package T0. Starting any later package, pushing, merging, tagging and publishing stay with the owner. Those powers are listed in section 14.

## 1. Scope

### 1.1 The finding this plan answers

From the review of the extensions work:

> Concurrency and lifetime design. This is the weakest area. The client and HTTP layers mix mutexes, blocking futures, thread pools and objects that keep themselves alive. Client teardown produced new findings in all four review rounds, and the router and the session DELETE handling had real defects that predated this work.

The inspection of 2026-12-06 confirms the finding and locates its cause in the design, not in individual bugs (section 5). Eight teardown fixes landed on 3 and 4 December (`c0a3ea8`, `7ec6647`, `0d95bd3`, `e2ebf4f`, `0f46e69`, `4e167f5`, `db2dc92`, `48e800c`). Each one reorders or extends a hand-sequenced shutdown. The same inspection still found 34 suspected gaps (Appendix A).

### 1.2 In scope

1. One execution model for the whole SDK: who owns threads, where protocol state lives, where user code runs.
2. One ownership model: what keeps an object alive while work is pending, and what `stop()` and a destructor guarantee.
3. One cancellation model that reaches every pending operation.
4. One session registry on the HTTP server, with a defined answer to "session ends while a request is in flight".
5. A machine check that keeps the model from eroding (section 6.9).
6. A deterministic teardown test matrix (section 9.2).
7. The independent defects of Appendix A that do not need the new model (package H0).

### 1.3 Out of scope, with the unlock path

- **C++20 coroutines.** The build pins C++17. Unlock: an owner decision to raise the language floor.
- **HTTP connection reuse (keep-alive pooling) on the client.** Exchanges stay one connection each, as today. Unlock: a follow-up plan after HCL; the async exchange interface of HCL is what such a pool would plug into.
- **HTTP/2 or WebSocket transports.**
- **Wire behaviour.** No protocol message, header or status code changes, except the rows in section 8 that name one (they close defects where today's behaviour is undefined).
- **Auth helper internals** (`src/auth/jwt_jwks_cache.cpp`, `src/auth/loopback_receiver.cpp`, the OAuth clients). They contain threads, a `detach()` and mutexes (Appendix B) but were not audited on 2026-12-06. T0 audits them; package AUX is sized from that audit.

## 2. Normative inputs

| Input | Source | State |
|---|---|---|
| Review finding | Section 1.1, quoted by the owner on 2026-12-06 | given |
| First review of the extensions branch | `REVIEW_FEAT_EXTENSIONS.md` (uncommitted), blocking finding 2 (`Client::stop()` deadlock, pool starvation) and finding 6 (transport and stdio concurrency) | read |
| Independent gap inventory | Three read-only audits of 2026-12-06 (HTTP client and transport; HTTP server and runners; router, session, server core, tasks), plus the plan author's own reading of the client teardown path. Condensed in Appendix A | Saved in `.docs/requirements/concurrency-audit-2026-12-06/` (uncommitted): `http-client-transport.md`, `http-server-runners.md`, `router-session-server-tasks.md`. T0 requalifies every row |
| Existing contracts | Thread-safety sections of `include/mcp/client/client.hpp:74-171`, `include/mcp/jsonrpc/router.hpp:40-118`, `include/mcp/jsonrpc/handler_types.hpp`, `include/mcp/transport/transport.hpp:14-50`; `docs/api_overview.md`; `CHANGELOG.md` | read; several are stale (row G-31) |
| Existing tests that pin behaviour | `tests/concurrency/*.cpp`, `tests/transport_threading_test.cpp`, `tests/ext_framework_defects_test.cpp` (teardown scenarios F1-P-611, F1-N-890, F1-P-891, F1-P-973 and neighbours in `tests/extensions/registry/`) | located, not all read |
| Asio per-operation cancellation | <https://www.boost.org/doc/libs/latest/doc/html/boost_asio/overview/core/cancellation.html> (available since Boost 1.78; the SDK pins 1.90.0, `docs/dependencies.md:21`) | read |
| Asio completion tokens and `use_future` | <https://think-async.com/Asio/boost_asio_1_30_2/doc/html/boost_asio/overview/composition/futures.html> | read |
| Scope model | P3149 `async_scope` / `counting_scope`, <https://isocpp.org/files/papers/P3149R6.html> ("`join()` needs to be called before the owning object is destroyed") | read; used as a model, not as a dependency |
| Reference SDK behaviour on close | TypeScript SDK: `client.close()` closes the transport and rejects pending requests with "Connection closed" (<https://github.com/modelcontextprotocol/typescript-sdk/issues/794>) | read |

Rule: where this plan and the code disagree about what the code does today, the code wins and the plan is corrected. Where an existing doc comment and the code disagree, the code wins and the comment is a G-31 item.

## 3. State vocabulary and inherited claims

Every requirement row, every gap row and every package carries exactly one of these states:

1. **missing**: no artifact.
2. **partial**: some clauses landed, the outstanding ones are named.
3. **source-connected**: wired into real product paths, unproven.
4. **locally exercised**: passed real local checks.
5. **acceptance-verified**: the named evidence exists for the accepted commit.

States 1 to 4 are implementation-state claims, never acceptance.

Claims demoted at adoption:

- "Client teardown is safe from every client-owned thread" (`e2ebf4f`), "nothing calls into the client after `stop()` returns" (`0f46e69`), and the matching rows F1-10 of the extensions plan become **locally exercised** for the scenarios their tests cover and **missing** for every cell of the teardown matrix (section 9.2) they do not cover.
- "The Client class provides thread-safe access to all its public methods" (`include/mcp/client/client.hpp:80-81`) becomes **partial**: row G-15 names an accessor that returns a reference into guarded state.
- "`stop()` - Thread-safe, idempotent" for the client (`client.hpp:100`) becomes **partial**: `Client::stop()` throws `std::logic_error` on five thread roles (`src/client/client.cpp:407-426`).
- Every row of Appendix A starts as **suspected**. A suspected row is not a defect until T0 records a failing test, and not refuted until T0 records the test that refutes it. Appendix D holds the result for each row.

## 4. Evidence contract (frozen in T0)

The contract of the extensions plan (its section 4) is reused. Additions specific to this plan:

- **Registry.** Scenarios live in `tests/extensions/registry/cm_*.json` with `"package": "CM"`, in the existing shape (`id`, `polarity`, `rows`, `lane`, `test`, `case`). IDs look like `CM-P-014` and `CM-N-031`; gap regressions are `G-P-…`/`G-N-…` bound to their Appendix A row. T0 verifies that `tools/checks/check_extension_scenarios.py` accepts a non-extension package, and extends it if not. The CTest name of each test stays a literal in `tests/CMakeLists.txt` (the gate cannot see generated names).
- **Evidence record.** Unchanged: one JSON per lane run, produced by `tools/extensions/collect_ci_evidence.py`, keyed by commit, never edited.
- **Policy record.** `tools/checks/check_concurrency_policy.py --json` writes the count of every banned pattern per file for the commit (section 6.9). It is an evidence record like any other.
- **Thread-budget record.** A test helper reads the process thread count (Linux: `/proc/self/task`; other platforms report "not measured" and do not gate). Rows CM-15 close on Linux records only.
- **Benchmark record.** `mcp_sdk_bench_roundtrip` (new, behind `MCP_SDK_BENCHMARKS`) writes throughput and latency percentiles with the commit, compiler and host. T0 records the baseline at `f9ef667`.
- **Polarity rule.** A refusal never closes a positive row. "`stop()` returned" closes nothing by itself: the named effects are (a) every future obtained before the stop is ready, (b) the callback counter does not move after the stop returns, (c) the scope count is zero.
- **Falsification.** Every CM positive scenario that corresponds to an Appendix A row must have a recorded failing run on `f9ef667` (or on the last commit before its package). A scenario that passes on the baseline does not prove the fix; it is recorded as a characterisation test instead.
- **What does not count,** in addition to the extensions plan's list:
  - a sleep-based test presented as proof of an interleaving
  - a sanitizer-clean run of a test that never reaches the interleaving
  - a teardown test that only asserts "did not crash" or "did not hang"
  - an allow-list entry added or raised to make the policy check pass (only the owner may approve one, section 14)
  - a matrix cell marked not-applicable without the reason in the registry
  - a threaded-runtime pass presented for a row that names the manual runtime, or the reverse

## 5. Diagnosis

### 5.1 Root causes

Anchors marked R were read by the plan author. Anchors marked A1, A2, A3 come from the audits (HTTP client, HTTP server, router and session) and are requalified in T0.

**C1. `std::future` is the internal currency, so every composition parks a thread.** `std::future` has no continuation; the only way to act on its result is to block.

| Where | What blocks | Src |
|---|---|---|
| `src/jsonrpc/router.cpp:658-698` | The inbound handler runs inline on the caller, then `handlerFuture.get()` is posted to a 4-worker completion pool (`kInboundCompletionWorkerCount`, `:57`) | R |
| `src/client/client_dispatch.cpp:406`, `:449` | `dispatchModernRequest` holds an async-pool worker on the first response and again on the retry | R |
| `src/client/client_dispatch.cpp:599-640` | `sendRequestAsync` holds one of four workers per outstanding request and polls `wait_for(10 ms)` | R |
| `src/server/streamable_http_runner.cpp:826`, `:847`, `:902`, `:1015` | An HTTP I/O worker blocks on `handleRequest(...).get()` | R |
| `src/server/stdio_runner.cpp:371`, `src/transport/stdio.cpp:227`, `src/client/client_dispatch.cpp:827` | The only thread that reads the wire blocks on the handler's future | A2, A3; `:827` R |
| `src/server/server.cpp:566-590` | `decorateModernHandlerResponse` posts a second blocking wait to the same pool, so one async modern request holds two of four workers | A3 |

**C2. Five threading models coexist.**

| Layer | Model | Src |
|---|---|---|
| Router outbound | `sendRequest` arms the timeout, then runs the whole transport send on the caller (`router.cpp:991-993`); timeouts fire on a separate 1-thread pool | R |
| Client | Callback pool (1) and async pool (4), created per client (`client.cpp:210-211`, `client_internal.hpp:59-60`); one `std::thread` per subscription (`client_subscriptions.cpp:424`); a process-wide reaper thread | R |
| HTTP client | A private `io_context` per exchange, run on the calling thread (`runtime.cpp:476-553`); a reader thread per live stream (`:705`); a listen thread (`streamable_http_client_transport.cpp:222-237`); a global `requestExecutorMutex` across the whole exchange, on by default (`http/client.cpp:695`, `streamable_http_client_options.hpp:48`) | mutex R; rest A1 |
| HTTP server | One `io_context`, 1+N threads, a strand per connection, but the request handler runs inline on the strand (`runtime.cpp:1560-1672`) | A2 |
| Server | One `std::thread` per task (`server_internal.hpp:180`); a detached thread per async modern request when no pool is set (`server.cpp:594`) | A3 |

An idle HTTP client owns 5 threads at construction, and up to 11 once a listen loop, a timed request and one inbound request have happened, plus one per subscription and one per live stream. The header `client.hpp:110` still describes a `SessionOptions::threading` option that does not exist (`include/mcp/lifecycle/session/session_options.hpp` has two fields).

**C3. Memory safety depends on "the destructor joins".** Deferred callables capture raw `this`: `client.cpp:220`, `:359`; `client_lifetime.cpp:378`, `:433`; `client_subscriptions.cpp:424`; the runner's transport and runtime lambdas (`streamable_http_runner.cpp:1195-1244`). A join can be a self-join, so thread identity has to be tracked:

- `ClientOwnedThreadGuard` with five roles and a thread-local frame list (`client_internal.hpp:72-108`), five `throw std::logic_error` branches and a `try_to_lock` branch in `Client::stop()` (`client.cpp:405-529`). R
- `DeferredClientReaper`, a process-wide singleton with a static exit guard, used when the last `shared_ptr<Client>` is dropped on a client-owned thread (`client_lifetime.cpp:64-308`, `:345`). R
- The router destroys its pools on detached threads and leaks them when a thread cannot be created (`router.cpp:66-127`). R
- `SseStreamChannel` and `RequestCancellation` decide re-entrancy by comparing thread ids (`sse_stream_channel.cpp:108-121`, `:191-205`; `request_cancellation.hpp:163-205`). A1
- `~Server` detaches its own worker thread (`server.cpp:313`). A3

Five separate enter/close/wait gates exist for the same job: `TimeoutHandlerGate` (`router.cpp:303-337`), `TransportHandle` and `SessionOutboundGate` (`streamable_http_runner.cpp:69-132`), `LiveTailCloseRelay` (`streamable_http_server_impl.hpp:151-189`), `TaskWorkerState` (`server_internal.hpp:29-218`).

**C4. There is no cancellation tree.** The HTTP client path alone has eight independent stop signals (transport `running_`, `listenLoopRunning_`, `InboundLoop::running_`, `listenCloseGeneration`, `LiveStreamEntry::closeRequested`, `RequestCancellation::cancelled_`, `InFlightCancelState::cancelled_`, `SseStreamChannel::closed_`; A1). `Client::stop()` is a ten-step sequence whose order is load-bearing (`client.cpp:484-528`, R). Context that must follow a request travels in thread-local slots (`SendAuthContextCapture::currentSlot`, `ActiveListenCancelScope::currentSlot`, `client_internal.hpp:113-303`, R), which only works because the send is synchronous.

**C5. The HTTP server has two session registries and no session-ended event.** The transport owns `sessions` (`streamable_http_server_impl.hpp:394`), the runner owns `sessionServers` (`streamable_http_runner.cpp:220`). A DELETE is handled by the transport; the runner learns of it by asking `sessionState()` after the response (`streamable_http_runner.cpp:1199-1226`, R; this is the `051d212` fix). One transport mutex is held for the whole request and passed as `std::unique_lock<std::mutex> &` into six unlock/relock sites around callbacks (`streamable_http_server_post.cpp:486-555`, `:763-823`, A2).

### 5.2 Why patching does not converge

Each fix adds an ordering rule or a thread-identity check. The number of orderings grows with (pending states) × (stop origins) × (threads that can drop the last reference). Section 9.2 enumerates that product; no test in the repository does. A design in which no operation waits for another thread, and no callable outlives what it captured, makes most of those cells the same cell.

## 6. Target model

C++17 and the pinned Boost 1.90.0. No new third-party dependency.

This section describes the model the code has on `m5/work` (rewritten for M5, decision D29). The first version of this section put protocol state on one strand per session; the router, the client, the server core and the runner keep it behind leaf mutexes instead, with completion-based internals. Where the code differs from a rule as first written, the rule names the deviation of section 11 that covers it. `docs/concurrency.md` is the user-facing statement of this model.

### 6.1 Rules

| # | Rule | State in the code |
|---|---|---|
| M1 | **Threads belong to a `Runtime`.** No other SDK class creates, joins or detaches a thread | Holds with two listed exceptions: the reader of a stdio child (`runtime::detail::ReaderThread`, under `src/runtime/`, created and joined by the stdio client transport, DEV-7) and, on Windows, the stderr reader of a captured child (`src/transport/stdio.cpp`, an allow-list entry labelled `keep`). A runtime that owns threads also owns four lookup threads for host name lookups. Policy record: 5 `thread` matches, in `src/runtime/` and `src/transport/stdio.cpp` only |
| M2 | **Protocol state is guarded so that no user code, completion or wait runs under its guard.** (First version: "protocol state lives on one strand per session".) | Holds as rewritten. The router and the client keep their state behind one leaf mutex each (DEV-4); the server core, the runner registry, the HTTP server transport and the HTTP client transport follow the same model (DEV-4 left SRV the choice; DEV-7 for the HTTP client transport). Strands remain only to serialize I/O (6.4) |
| M3 | **Completion handlers inside, futures only at the public edge.** Every internal operation is `asyncX(args, completion)`; a public future is a promise set by that completion | Holds, with DEV-2 (a legacy handler's pending future is waited for on the blocking executor) and the allow-listed waits: the public blocking wrappers, the task-input wait, `AsyncScope::join`, the waits of the auth helpers on the caller's own thread, and the runner's stateless creation (a handler thread waits while the application's factory builds the stateless server; N.8, consequence 3) |
| M4 | **User code runs on the handler executor**, never on an I/O thread, never under an SDK lock | Holds, with the exceptions the headers state: the stdio server runs notification handlers on the thread inside `run()` (a thread of the application); a synchronous send runs the HTTP client transport's hooks on the calling thread, and hooks that may block run on the blocking executor; `HttpClientRuntime::asyncExecute()` completes on the I/O executor; a standalone `HttpServerRuntime` without a hop runs a deferred continuation on the connection strand; `CombinedServerRunner` calls its factory under its factory lock |
| M5 | **Handle and core.** A public object is a handle over a `shared_ptr` core. A deferred callable captures the core (shared or weak), never raw `this` | Holds for `Client`, `Server`, `Router`, the three runners, `HttpServerRuntime`, `StreamableHttpServer`, `LoopbackRedirectReceiver` and `JwksCache`. The remaining `[this` captures are lambdas invoked before the enclosing call returns (policy record) |
| M6 | **One scope, one cancellation tree.** Every pending operation is registered in its owner's `AsyncScope` and holds a cancellation slot. Stopping is: close the scope, cancel, wait until it is empty | Holds for the router and the client core. The HTTP client transport keeps three scopes and its flags; the HTTP server and the runner end their work by closing scopes and settling deferred waits, not through a `CancelSource` tree: DEV-6 |
| M7 | **Fulfilling a future never needs the handler executor.** (First version: "promises are fulfilled on the protocol strand".) | Holds in substance (DEV-4): the router and the client fulfil a future on the thread that completes the operation (an I/O thread for a timeout, the reading or handler thread for a response), outside their lock. A handler may block on a future of its own request on every transport (CM-10) |
| M8 | **Context travels with the request**, as an explicit object | Holds: `RequestContext`, and the private `HttpClientTransport` interface for the token provider and the headers of a message (DEV-7). The one `thread_local` left is the `AsyncScope` frame chain, which records frames, not context |

### 6.2 Runtime (public)

```cpp
namespace mcp::runtime
{
struct RuntimeOptions            // include/mcp/runtime/runtime_options.hpp
{
  std::size_t ioThreads = 2;         // sockets, connection strands, timers
  std::size_t handlerThreads = 0;    // 0: max(4, hardware_concurrency)
  std::size_t blockingThreads = 8;   // upper bound; work that may block
  ErrorReporter errorReporter;
};

class Runtime                    // include/mcp/runtime/runtime.hpp
{
public:
  static auto create(RuntimeOptions options = {}) -> std::shared_ptr<Runtime>;
  static auto shared() -> std::shared_ptr<Runtime>;   // process default, created on first use
  static auto manual() -> std::shared_ptr<Runtime>;   // no threads; the caller drives it
  static auto adopt(boost::asio::any_io_executor io, boost::asio::any_io_executor handlers, boost::asio::any_io_executor blocking) -> std::shared_ptr<Runtime>;

  auto ioExecutor() const -> boost::asio::any_io_executor;
  auto handlerExecutor() const -> boost::asio::any_io_executor;
  auto blockingExecutor() const -> boost::asio::any_io_executor;
  auto isManual() const noexcept -> bool;
  auto isShutdown() const noexcept -> bool;

  auto poll() -> std::size_t;      // manual runtime: run everything that is ready
  auto runOne() -> std::size_t;    // manual runtime: run at most one ready callable
  auto shutdown() noexcept -> void;
  auto reportError(std::string_view component, std::string_view detail) const noexcept -> void;
};
}
```

- The defaults were kept after the benchmark records of HSV and STD (H.3, I.3).
- `SessionOptions`, `ServerConfiguration`, `RouterOptions`, `HttpClientOptions`, `HttpServerOptions`, `StreamableHttpServerRunnerOptions`, `JwksCacheOptions` and `LoopbackReceiverOptions` carry `std::shared_ptr<runtime::Runtime> runtime`; empty means `Runtime::shared()`. `StdioServerRunnerOptions::runtime` and `CombinedServerRunnerOptions::runtime` exist and are not used: the stdio runner reads on the thread that calls `run()`, and its server runs on the runtime of its own configuration.
- `HttpServerOptions::workerThreadCount`: when it is greater than zero and no runtime is given, the runner creates a private runtime with that many I/O threads; zero means `Runtime::shared()`. A standalone `HttpServerRuntime` does not read it.
- **The blocking executor** serves the wait for a legacy handler's pending future (DEV-2); the HTTP client transport's hooks for its asynchronous sends and its listen loop (`RequestExecutor`, `AccessTokenProvider`, `waitBeforeReconnect`, `reconnectDelay`); `dnsResolver` and `addressFilter` of `HttpClientRuntime::asyncExecute()`; the sends of the legacy HTTP+SSE fallback; the retrievals of `JwksCache::resolveAsync()`; and stdio writes a child does not take at once. A synchronous `Transport::send()` of an application transport runs on the caller's thread (DEV-7); no token verifier runs here. Exhausting it delays those hooks only.
- **Lookup threads.** A runtime that owns threads starts four lookup threads with its first host name lookup for an authorization or discovery request. When none is idle, and on a manual, adopted or shut-down runtime, the lookup runs on the calling thread, bounded by the system resolver.
- **The self-join problem is confined to this class.** A runtime shut down or destroyed on one of its own threads hands its worker group to a retired registry instead of joining (`executor.running_in_this_thread()` decides; no role lists); CM-P-011 pins it.
- **The process default** is held by holders that are never destroyed; a `std::atexit` handler shuts it down. Afterwards `shared()` returns the shut-down runtime, never an empty pointer, and work posted to it is destroyed unrun with its completion reporting the drop (D29). `Runtime::create()` constructs the schema library's statics first, so a runtime that a static constructed before it holds is joined after them, and a schema compile its work starts then is refused with a diagnostic (G-71).
- **`Runtime::manual()`** is the test instrument: its three executors are one queue that `poll()` and `runOne()` run on the calling thread, so "stop after step k" is exact (section 9.2). Blocking public calls (`future.get()`, the typed synchronous client methods) cannot be used on a manual runtime from the driving thread; the header says so.

### 6.3 Primitives (installed under `include/mcp/detail/`, namespace `mcp::detail`, no stability promise)

They are installed, not private, because tests must not include private headers and these need direct unit tests.

**`AsyncScope`** (`async_scope.hpp`). The one gate.

- `tryEnter() -> std::optional<Invocation>`: fails once the scope is closed. `Invocation` is an RAII token; it also links a frame into a thread-local chain while a callable runs. `tryAcquire() -> std::optional<Lease>` takes a hold without a frame, for work that crosses threads; `transferToLease()` turns a frame's hold into a lease that outlives the frame.
- `close()`: no later `tryEnter()` succeeds. Idempotent, any thread, never blocks.
- `join()`: blocks until every remaining invocation is on the stack of a thread that is itself inside `join()` of this scope. From outside, that means "until empty". From inside a callback, it does not wait for the caller's own frames. Two callbacks that stop concurrently do not wait for each other. A lease cannot be excluded this way: a thread that holds one and joins waits for itself (the frame-hold family, H.5; DEV-5).
- `join(timeout)`, `joinUntil(deadline)`, `onEmpty(callback)` and `onIdle(callback)` for callers that must not block; `isCurrentThreadActive()` tells whether the calling thread is inside the scope.
- `createChild()`: closing a parent closes its children.

**`Completion<T>`** (`completion.hpp`). A move-only, exactly-once handler with a bound executor. Invoking it twice is a logic error caught in debug builds. Destroying it uninvoked completes it with a "dropped" error, so no promise is ever left unset.

**`CancelSource` / `CancelToken`** (`cancel_source.hpp`). The C++17 stand-in for `std::stop_token`. It offers two registrations. A posted registration (`subscribe`) names a strand; its callback is posted there, and the rule "never run on the requesting thread" holds for it. An inline registration (`subscribeInline`) exists for the SDK's own leaf callbacks only, such as offering the stop to a caller that waits for a lookup or aborting a built-in auth exchange: its callback runs on the cancelling thread inside `cancel()`, after the source's lock is released, or at once on the registering thread when the source is cancelled already. Such a callback must not block, must not call application code, and must not take a lock that is held while `cancel()` can be called, so stop delivery needs no free thread of the runtime (D29). Leaf I/O operations bridge to an Asio `cancellation_signal` owned by the operation and emitted on its strand.

### 6.4 Execution contexts

| Context | Executor | What runs there | Ordering |
|---|---|---|---|
| I/O | `ioExecutor()`, with a strand per HTTP server connection and accept chain, per HTTP client exchange and live SSE read, and per stdio child for line delivery | Socket I/O and parsing, timers, request timeouts, cancellation delivery on strands | per strand |
| Ordered callback queue | `handlerExecutor()`, one queue per router (client, server, bare router) | Client notification handlers, progress and response callbacks, `sendRequestAsync` callbacks, the client's error reports; request handlers under `kSerial` | arrival order, one at a time |
| Request handlers | `handlerExecutor()` | Request handlers, task work, the HTTP server's request handling and token verification, the HTTP runner's notification handlers | concurrent by default; `HandlerConcurrency::kSerial` moves request handlers into the ordered queue (decision D5) |
| Blocking | `blockingExecutor()` | The work listed in 6.2 | none |
| Calling thread | the application's | `Server::handleRequest()` and `Router::dispatchRequest()` handlers; `Router::dispatchNotification()` handlers, so the stdio server's notification handlers on the thread inside `run()`; synchronous sends of the HTTP client transport and their hooks; `StreamableHttpServer::handleRequest()` | the caller's |

Consequences that are part of the contract:

- A handler may block on `sendRequest(...).get()` on every transport. The reply is read and routed by a thread the handler does not occupy, and the future is set outside the handler executor (M7). This is the pattern of `examples/bidirectional_sampling_elicitation/main.cpp`; CM-P-230 (stdio) and GAP-P-517 (HTTP) pin it.
- A future can become ready before a progress callback for the same request has run. `sendRequestAsync` callbacks are ordered after earlier progress callbacks.
- With `kSerial`, a handler that blocks holds back that session's notifications and callbacks. The default avoids this.
- The ordered callback queue has no bound (DEV-8).

### 6.5 Lifetime, `stop()` and destruction

- `Client`, `Server`, `Router`, the runners, `HttpServerRuntime` and `StreamableHttpServer` are handles over a core held by `shared_ptr`. Pending operations hold the core, so no callable can outlive what it captures. Memory safety does not depend on a join.
- `stop()`:
  1. Close: no new operation, handler or callback starts.
  2. Cancel: every pending operation completes with a "stopped" error; every outbound future becomes ready; every inbound request whose handler has not started is answered with an error, and its handler never runs. A request whose handler runs is answered by that handler.
  3. Join as defined in 6.3.
- **Guarantee:** when `stop()` returns, no handler or callback of that object starts afterwards, and none is running except frames on a stack that is itself inside `stop()`. `StdioServerRunner::stop()` does not wait for `run()` to return; its destructor waits at most 1 s for a `run()` on another thread, and a drop on the thread inside `run()` returns at once.
- **Several stops (D29 b).** For `Client`, `StreamableHttpServerRunner` and `HttpServerRuntime`, a `stop()` called from outside the object's work returns only when the run has ended; a second outside caller waits for the first. A `stop()` called from inside a handler or task frame of the object's work returns at once while another `stop()` is in progress; the other one waits for that frame.
- **Duration:** SDK operations are cancellable and contribute a bounded wait. A user callback that is running is waited for, as before (`tests/concurrency/destructor_safety_test.cpp` pins this and its handler captures stack references). `Client::stop(std::chrono::milliseconds) -> bool` bounds that wait (D21); on `false` the scope stays closed, late completions are dropped, and the core stays alive until they finish. The server and the runners have no timed `stop()`.
- **Answering handler (D28, DEV-5).** A `stop()` or the release of the last runner handle from inside the handler that is to answer a pending HTTP request returns only when `deferredRequestTimeout` has answered that request.
- `stop()` is legal on every thread, including every handler and callback. No thread-role checks, no `std::logic_error` for the caller's thread.
- A destructor is `stop()`. Dropping the last handle inside one of the object's own callbacks is the "from inside" case of `join()`. There is no reaper and no deferred deletion.

### 6.6 Router

- `Router::Core` keeps its state behind one mutex (decision D16, deviation DEV-4; the first version put it on the protocol strand, see Appendix F.5). No user code, no completion and no wait runs under the mutex; the only calls made under it are the scope's own lock and arming or cancelling a timeout timer. The core waits in one place, on one `AsyncScope`. Response and progress callbacks run from one ordered queue that the core owns; the queue has no bound (DEV-8). Internal API: `asyncSendRequest(context, request, options, Completion<Response>)`, `sendNotification`, `dispatchInbound`.
- Outbound: the timer is a `steady_timer` on the I/O executor. A timeout cancels the operation through its slot, then sends `notifications/cancelled` as a separate asynchronous send. It never queues behind the request it cancels (row G-03).
- A request registered after `close()` is refused before anything is written (row G-19).
- Inbound: `AsyncRequestHandler = std::function<void(const RequestContext &, const Request &, Responder)>`; `Responder` is move-only and exactly-once. The existing `RequestHandler` (returns `std::future<Response>`) stays and is adapted: a ready future completes at once; a pending one is waited for on the blocking executor. On a manual runtime that executor is the thread that polls, so `poll()` waits for the future there (DEV-2). All SDK-registered handlers use the async form.
- An inbound `notifications/cancelled` marks the request's entry, so no further progress is sent for it; it does not signal a running handler, and the handler's answer is still sent.
- Public surface kept: `sendRequest` and `dispatchRequest` returning futures. Added: `sendRequest(context, request, options, callback)`.
- Removed: completion pool, timeout pool, detached deleter threads, `TimeoutHandlerGate`, the timeout thread-local frame stack.

### 6.7 Client

- `ClientCore` keeps its state behind `Client::mutex_`, like the simplified router (decision D17; the first version of this plan put it on the protocol strand). The lock is never held while user code runs or a completion is delivered. The core waits in one place, on one `AsyncScope`. `Client` is a handle over the shared core.
- Synchronous accessors that return references or views (`negotiatedParameters()`, `negotiatedProtocolVersion()`) read an immutable snapshot that is published once per negotiation and kept for the lifetime of the core (row G-15).
- The version-mismatch retry, the MRTR rounds and the `server/discover` probe gate are completion chains. Requests issued while the probe runs are queued in the core.
- The typed synchronous methods keep blocking their caller. That is always safe (M7) except on the driving thread of a manual runtime.
- Subscriptions are operations in the scope. No thread per subscription.
- `Transport::asyncSend(Message, Completion<void>)` is what the SDK sends with. Its default calls `send()` on the calling thread and completes before it returns, so application transports keep working; the token provider and the per-message headers travel through the private `HttpClientTransport` interface (DEV-7).
- Removed: both pools, `SubscriptionWorker`, `DeferredClientReaper`, `ClientOwnedThreadGuard` and the roles, `stopMutex_`, the 10 ms polling loop, `Client::waitForDeferredDeletions()`.

### 6.8 HTTP client, HTTP server, server core, stdio

**HTTP client (HCL).**
- `HttpClientRuntime::asyncExecute(request, Completion<ServerResponse>)` runs on the runtime's I/O executor; `request.cancellation` and `cancelInFlight()` end an exchange. `execute()` stays as a blocking wrapper; a response read whole is exchanged on the calling thread with a private context (DEV-7).
- `StreamableHttpClient` keeps its listen state and the operations in flight behind one leaf mutex; `listenEpoch` and `listenCloseGeneration` remain. The two mutexes that were held across exchanges are gone (DEV-7).
- POST, GET listen and the cancel notification run concurrently (row CM-11). `serializeExecutorCalls` applies only to a user-supplied `RequestExecutor`, as turn-taking (decision D9, DEV-7).
- The live SSE reader is an asynchronous read chain on a strand. No reader thread.
- The GET listen loop is a restartable chain with a timer for backoff; `reconnectDelay(attempt)` and `waitBeforeReconnect` run on the blocking executor.
- The session DELETE on stop is asynchronous, cancellable and bounded by `sessionTerminationTimeout` (default 2 s); on a manual runtime no DELETE is sent.
- The legacy HTTP+SSE fallback is blocking code that holds a blocking-executor thread while it runs (DEV-7).
- The transport keeps three scopes and its stop flags (DEV-6).

**Server core and tasks (SRV).**
- `Server::Core`: `asyncHandleRequest(context, request, Completion<Response>)` for the runners; `handleRequest` returning a future stays and runs the handler on the calling thread.
- The tool, resource, prompt and utility tables are behind one leaf mutex each; handlers are copied out and called with no lock held. The core handlers are registered after the core is shared and hold it weakly; a handler that drops the last `Server` handle is answered with its own result and the core is freed when it returns.
- Task work runs as scope-tracked work on the handler executor, in task epochs, with a cancellation state. No thread per task. `ToolTaskContext` calls that wait by design keep blocking the handler thread they run on; cancellation wakes them.
- `tasks/result` waits for the terminal state through a completion registered with the task store (`TaskStore::onTaskTerminal`), not a wait on the dispatch thread.
- Task status notifications are queued in mutation order and delivered outside every lock (row G-22).
- `stop()`: close the task epochs, cancel the tasks, fail the outbound requests, close the subscriptions, join the epochs, fail the inbound requests whose handler has not started, wait for the router's callbacks, stop the session. `Core::asyncStop` does the same without a wait on the calling thread (built on `AsyncScope::onIdle`); the runner uses it for closed sessions.

**HTTP server and runner (HSV).**
- One registry, owned by the runner: entries in the states `Creating → Active → Closing → Gone`, each with a scope, its `Server` and its outbound gate, behind the registry's leaf mutex. The transport reaches it through `SessionDirectory::admit()` (public); without a runner it uses a built-in default.
- Admission of a request is an `AsyncScope` lease of the entry; failure is 404.
- DELETE, a 404 and eviction set `Closing`, close the outbound gate, drop the session's transport state, and remove the entry when its scope is empty; then the `Server` stops asynchronously, and the runner's `stop()` waits for servers that are still stopping. No stream or queue state is created for a `Closing` session.
- Eviction considers only entries with no request in flight. `lastActivity` is refreshed when a request finds its session. A session being created is in the registry as `Creating`, counts against `maxSessionCount` and cannot be evicted (row G-07).
- The request path never blocks a thread on an answer: connection strand → handler executor (`HttpServerRuntime` posts every handler there, the synchronous form included) → authorization → admission → `Server::Core::asyncHandleRequest` → `Responder` → resume → connection strand. A deferred verification parks the request; its second pass runs through the runner's guarded hop on the handler executor. The runner installs the frame-holding form, so `stop()` waits for a deferred answer (D28, DEV-5).
- Notifications are answered 202 once routed; the handler runs afterwards on the handler executor.
- The stateless server is created once (single flight); requests that arrive meanwhile are deferred and re-entered at publication; a notification or response that needs it waits on the creating thread's publication (N.8, consequence 3).
- `runner.stop()` follows 6.5 (D29 b): it cancels the tasks and outbound requests of every server, closes the registry, stops the HTTP runtime (no new connection, idle connections ended, handlers joined) and stops the servers. No join of I/O threads; they belong to the runtime. The runner's state is shared; every registered callback holds it weakly and the request frame holds it for its duration.
- `SseStreamChannel` keeps its public interface; availability callbacks run outside its lock.

**stdio (STD).**
- Server: `run()` reads on the thread that calls it. POSIX: `poll()` on the descriptor plus a wake pipe, so `stop()` interrupts the read. Windows: a blocking `getline`, abandoned at stop (DEV-1, invoked). Requests are dispatched off the reader through `asyncHandleRequest`; notifications and responses are handled on the reader thread. One output channel serializes every write. `stop()` cancels the server's tasks and fails its outbound requests. The runner is a handle over a shared core.
- Client: the stdio client transport reads each child on one `runtime::detail::ReaderThread`, which hands each line to a strand on the I/O executor and runs no handler. A send writes on the calling thread what the child takes at once; the rest goes to a strand on the blocking executor. On POSIX a wake pipe interrupts reads and writes at stop; on Windows they end only when the child ends (DEV-1, DEV-9).
- `detail::InboundLoop` is deleted.

### 6.9 Enforcement: the policy check

`tools/checks/check_concurrency_policy.py`, added to `CHECK_SCRIPTS` in `tools/checks/run_checks.py`, with `tools/checks/concurrency_allowlist.json` and its own unit test.

- It scans `src/` for the patterns of Appendix B.
- The allow-list has one entry per (file, pattern): the allowed count, a one-line justification, and the package that removes it.
- **Ratchet.** A count above its entry fails. A count below its entry fails until the entry is lowered in the same commit. An entry may be lowered by the implementer and raised or added only with owner approval (section 14).
- T0 generates the allow-list from the baseline, so the check passes on day one and can only tighten.
- The patterns are regular expressions and therefore heuristic. The check prints every match with file and line; a reviewer can read the full list in minutes. A semantic clang-tidy check is not planned.

## 7. Invariants

These hold in every package and are encoded in shared test fixtures (the teardown-matrix fixture and the scenario base class), not only in prose.

1. **No blocking on SDK executors.** No SDK code waits on a future, a condition variable or a join on an I/O thread or a strand.
2. **No user code on I/O threads or under an SDK lock.**
3. **No deferred callable captures raw `this`** of an object it can outlive.
4. **Exactly-once completion.** Every outbound request and every admitted inbound request gets exactly one completion on every path: response, error, timeout, cancellation, send failure, stop, destruction, dropped handler.
5. **`stop()` is total.** It is legal on every thread, returns under the duration rule of 6.5, and afterwards nothing of that object starts.
6. **Any mutex that remains is a leaf.** It is never held across a callback, a send, an allocation of user types, or another lock that is not documented below it.
7. **Wire behaviour is unchanged** except where a row names the change. The interop and conformance lanes stay green at every milestone.
8. **Public signatures that existed in 0.2.5 keep compiling** until the owner decides their removal (decision D7).
9. **Existing gates hold.** Coverage thresholds, `run_checks.py`, clang-tidy and clang-format; no new warnings.
10. **Every remaining exception to M1–M8 is an allow-list entry** with a justification and an owner approval.

## 8. Requirement rows and packages

### 8.1 Model rows

| Row | Requirement | Proved by (named effect) |
|---|---|---|
| CM-01 | Only `src/runtime/` creates, joins or detaches a thread | Policy record: zero matches elsewhere. Thread-budget record: constructing and destroying 100 clients and 100 server sessions changes the process thread count by zero |
| CM-02 | No SDK wait on a future, condition variable or thread outside the blocking executor and the public blocking wrappers | Policy record; each remaining wrapper is an allow-list entry "blocks the caller's own thread" |
| CM-03 | User code never runs on an I/O thread or the protocol strand | Every user-callable hook asserts in a fixture that it is on the handler executor or the blocking executor; an I/O-thread watchdog test keeps answering `ping` while 2×`handlerThreads` handlers block |
| CM-04 | Protocol state is strand-confined; remaining mutexes are leaves | Policy record for `std::unique_lock<std::mutex> &` parameters and `.unlock()` (zero in `src/transport/`, `src/jsonrpc/`, `src/client/`); TSan lane |
| CM-05 | No deferred callable captures raw `this` | Policy record; ASan run of the teardown matrix |
| CM-06 | Exactly-once completion on every path | Matrix effect (a): every future ready; a counting `Responder` fixture sees exactly one completion per request across all cells |
| CM-07 | `stop()` from any thread, including every callback; nothing starts afterwards | Matrix effects (b) and (c) for every stop origin; no `std::logic_error` for a thread role |
| CM-08 | Dropping the last handle on any thread neither hangs, terminates nor defers | Matrix "drop" origins under ASan; `exit()` from a handler ends the process with status 0 |
| CM-09 | One cancellation reaches everything; a cancel never waits behind its victim | A timed-out request against a peer that never answers: the future is ready and the cancel is on the wire within the timeout plus a bound, while the original exchange is still open (row G-03 inverted) |
| CM-10 | A handler may block on a request to the peer on every transport | `tools/call` handler that awaits `sampling/createMessage`, stdio and HTTP, legacy and stateless: the tool result arrives |
| CM-11 | HTTP client exchanges are concurrent by default | Two POSTs against a server that answers the second first: the second future is ready first. A GET stream held open by the server does not delay a POST |
| CM-12 | One session registry with a state machine | DELETE during an in-flight POST: the POST completes, no stream or queue state exists for the id afterwards, the next request gets 404. `maxSessionCount = 1` with two concurrent `initialize`: exactly one session, the other request refused, no orphan in either layer. A request longer than `idleSessionTimeout` is not evicted |
| CM-13 | Session accessors are safe during `initialize` | TSan: concurrent `initialize` and accessor reads on client and server |
| CM-14 | Injected and manual runtimes | The whole matrix runs on `Runtime::manual()`; an `adopt()`-ed user `io_context` serves a client and a server |
| CM-15 | Thread budget | Linux record: an idle client and an idle server session add zero threads to a running runtime |
| CM-16 | Compatibility | Examples build and pass unchanged in source, except those that used removed 0.3.0-only APIs; legacy `RequestHandler` handlers work; interop and conformance lanes green |
| CM-17 | No performance regression | Benchmark record at the final commit within the threshold of decision D12 against the T0 baseline |
| CM-18 | The policy ratchet ends at the target allow-list of Appendix B | Policy record at the final commit |

### 8.2 Packages

| ID | Deliverable | Depends on | State |
|---|---|---|---|
| T0 | Truthing: registry, policy check and baseline, matrix harness, benchmark baseline, requalified gap rows, audit of the unaudited areas | none | partial (Appendix D.10); merged to `main` with `rt/work` (Appendix N.1) |
| H0 | The gap rows that need no new model, each with a falsifying regression | T0 | locally exercised (Appendix E); merged to `main` with `rt/work`; full-suite CI record in N.1 |
| RT | `Runtime`, `AsyncScope`, `Completion`, `CancelSource`; two existing gates moved onto `AsyncScope` | T0 | locally exercised (Appendix F); merged to `main`; full-suite CI record in N.1 |
| RTR | Router core on a strand with completions | RT | locally exercised (Appendix F); merged to `main`; full-suite CI record in N.1 |
| CLI | Client core, session snapshots, `Transport::asyncSend` | RTR | locally exercised (Appendix G). Gate M3 declared by the owner (Appendix L); merged to `main`; full-suite CI record in N.1 |
| HCL | Asynchronous HTTP client transport | CLI | as CLI (Appendix G) |
| SRV | Server core, tasks, status-notification queue | RTR | implemented on `rt/work` without an appendix of its own (commits up to `59ab3c2d`); merged to `main`. The audit of 2026-12-18 found work the package left undone and one defect (Appendix N.6) |
| HSV | HTTP server runtime, transport and runner with one registry | SRV | implemented and recorded (Appendix H); merged to `main`. The audit of 2026-12-18 found work the package left undone and one defect (Appendix N.6) |
| STD | stdio server runner, attach-mode transport, subprocess client transport | CLI, SRV | client half: Appendix G, POSIX only. Server half: Appendix I. Merged to `main`. Windows: compiled and run by the Windows lane; deviation DEV-1 invoked |
| AUX | Auth helpers and the other areas T0's audit added (section 8.11) | RT | implemented (Appendix N), merged to `main` as `34626cd5`; full-suite CI record in N.8 (pipeline 33033) |
| REL | Docs, changelog, examples, API cleanup, release readiness | all | docs, migration note, header sections, changelog and the plan's model text written on `m5/work` (Appendix P); no release (D26) |

CLI/HCL and SRV/HSV are two tracks with disjoint files once `src/transport/http/runtime.cpp` is split (T0 item 7).

### 8.3 T0: truthing

Deliverables:

1. `tests/extensions/registry/cm_*.json` with every CM row's scenarios and one regression scenario per Appendix A row; the gate script accepts the package.
2. `tools/checks/check_concurrency_policy.py`, its unit test, and `concurrency_allowlist.json` generated from the baseline; wired into `run_checks.py`.
3. The teardown-matrix fixture (`tests/concurrency/teardown_matrix_test.cpp`, CTest `mcp_sdk_test_concurrency_teardown_matrix`) against today's public API on threads. Cells that fail or hang today are recorded as the pre-fix evidence and kept out of the gating label until their package.
4. `mcp_sdk_bench_roundtrip` behind `MCP_SDK_BENCHMARKS`: stdio and loopback HTTP, `ping` and a small `tools/call`, 1 and 64 concurrent requests; baseline record at `f9ef667`.
5. Every Appendix A row turned into a failing test, or recorded as refuted with the test that refutes it.
6. A read-only audit, in the format of the 2026-12-06 audits, of what those did not cover: `src/auth/jwt_jwks_cache.cpp`, `src/auth/loopback_receiver.cpp`, `src/auth/oauth_client.cpp`, `src/auth/resource_authorization_session.cpp`, `src/auth/enterprise_managed_authorization_provider.cpp`, `src/mrtr/`, `src/server/subscription.cpp`, `src/client/stdio_client_transport.cpp`, `src/transport/stdio.cpp`, `src/ext/`. New rows extend Appendix A and size AUX.
7. `src/transport/http/runtime.cpp` (2864 lines) split into client, server and shared sources as a pure move. Proof: the same test results before and after, and a diff that `git diff --color-moved` shows as moves only.
8. A list of every test and registry scenario bound to an API or behaviour this plan removes, each mapped to the CM scenario that replaces it.
9. Lane check: every lane of section 9.1 produces an evidence record on GitLab CI, or is listed as a blocker.

Acceptance: the policy check fails on a deliberately added `std::thread` and on a deliberately raised allow-list entry; the gate script fails on a deliberately broken `cm_*.json`; every Appendix A row has a recorded result; the benchmark baseline exists; the split of item 7 is merged-ready with identical test results.

Forbidden shortcut: requalifying a row by re-reading the code. A row closes on a test result only.

### 8.4 H0: independent fixes

Each fix is small, needs no new primitive, and ships with a regression that fails on `f9ef667`.

| Row | Fix |
|---|---|
| G-01 | `verifyBlocking`: own the `packaged_task` in a `shared_ptr` captured by the closure, so a dropped task breaks the promise and a retained one stays valid |
| G-02 | `StreamableHttpServerRunner::stop()`: stop outbound requests of every server before joining the I/O threads |
| G-09 | `StreamableHttpClientTransport`: do not read `options_` after moving it |
| G-11 | `InboundLoop`: serialise `start()` and `join()`; refuse a self-join instead of terminating |
| G-13 (part) | `HttpServerRuntime`: null-check after move; stop guard on the accept chain; join the local worker vector on a throw |
| G-14 | Runner: closures capture `Impl`, not the outer object; destructor tolerates a moved-from runner |
| G-16 | `Router::dispatchResponse`: guard the empty error reporter |
| G-17 | `Router::sendRequest`: remove the in-flight entry when arming the timeout throws |
| G-21 | `TaskWorkerState::spawn`: join reaped threads before anything that can throw |
| G-31 (part) | Correct the comments that describe behaviour the code does not have |

Acceptance: each of the nine code fixes has a regression that fails before and passes after, both runs recorded (the G-31 comment corrections need none); L1, L6 and L7 green on the H0 commit. H0 changes no public signature.

### 8.5 RT: runtime and primitives

Files: `include/mcp/runtime/runtime.hpp`, `runtime_options.hpp`, `src/runtime/runtime.cpp`; `include/mcp/detail/async_scope.hpp`, `completion.hpp`, `cancel_source.hpp` and their sources; `tests/runtime_test.cpp`, `tests/detail_async_scope_test.cpp`, `tests/detail_completion_test.cpp`, `tests/detail_cancel_source_test.cpp`; `CMakeLists.txt`.

Vertical slice (so RT is not closed on an interface): `TimeoutHandlerGate` and the runner's `TransportHandle`/`SessionOutboundGate` are reimplemented on `AsyncScope` with no behaviour change.

Acceptance, positive:
- `AsyncScope::join()`: from outside it returns only after the last invocation ends; from inside a callback it returns at once; two callbacks joining concurrently both return; a nested enter on the joining thread is not waited for.
- `Completion`: invoked once delivers once; dropped delivers "dropped".
- `Runtime::manual()`: `runOne()` runs exactly one callable; a scripted sequence is reproducible across 1000 runs.
- `Runtime::shared()`: destroyed at process exit with work pending; `exit()` from a handler thread; both end with status 0 under ASan.
- Dropping the last reference to a private runtime on one of its own threads.

Acceptance, negative: `tryEnter()` after `close()` fails; a callable posted after `shutdown()` is destroyed unrun and its `Completion` reports "dropped"; `Completion` invoked twice aborts in a debug build.

Forbidden shortcuts: a thread-role enum; a detached thread outside `src/runtime/`; `join()` that returns early on a timeout it was not given.

### 8.6 RTR: router

Files: `include/mcp/jsonrpc/router.hpp`, `router_options.hpp`, new `async_request_handler.hpp`, `responder.hpp`; `src/jsonrpc/router.cpp`; call sites in `src/server/server.cpp` (`decorateModernHandlerResponse`), `src/server/server_core_handlers.cpp`, `src/client/client_dispatch.cpp`, `src/client/client_inbound_handlers.cpp`.

Closes: G-05, G-18, G-19, G-20, G-30, G-33; CM-06 and CM-09 for the router alone.

Acceptance, positive:
- 1000 concurrent inbound requests with async handlers complete with no thread beyond the runtime's.
- Eight legacy handlers with pending futures do not delay a ninth request that uses an async handler (`ping` answers while they are pending).
- A timeout completes the future and sends the cancel while the send of the original request is still in progress.
- Every future from `sendRequest` is ready after `stop()`, in every matrix cell that involves a bare router.

Acceptance, negative: a request sent after `stop()` writes nothing to the sender and its future holds the stop error; a response for an unknown id completes nothing; a `Responder` used twice is refused.

Removed in this package: the completion pool, the timeout pool, `deleteThreadPoolWithReporter`, `destroyThreadPoolsOffThread`, `TimeoutHandlerGate`, `stopTimeoutWorker()`, `isCurrentThreadTimeoutWorker()`, `isCurrentThreadAnyTimeoutWorker()`. `applySharedPools()` and the pool fields of `RouterOptions` follow decision D7.

### 8.7 CLI: client core

Files: `include/mcp/client/client.hpp`; all of `src/client/` except `stdio_client_transport.cpp`; `include/mcp/lifecycle/session.hpp`, `src/lifecycle/session.cpp`; `include/mcp/transport/transport.hpp`.

Closes: G-15 (client side), G-23; CM-07, CM-08 for the client on a scripted transport.

Acceptance, positive: the client cells of stop and drop on `Runtime::manual()` with a scripted transport, step by step (CM-P-060; changed at M3, Appendix G.4: a table in `client_model_test.cpp`, not a fourth object of the matrix binary); `sendRequestAsync` with 1000 outstanding requests uses no thread per request; an MRTR round completes on a manual runtime that another thread polls (CM-P-063; changed at M3: the typed methods block their caller by design, section 6.7, so "without a blocking call" had no caller); a request issued during the `server/discover` probe is sent after it, once. The version-mismatch retry on a manual runtime (CM-P-062) stays `planned`: the retry is a completion chain, but it runs only when a `-32022` names another stateless revision the client supports, and the SDK knows one.

Acceptance, negative: `stop()` from each callback kind throws nothing; after it, the callback counter stays fixed while the runtime is drained; a user-written `Transport` that only implements `send()` still works and its blocking send never occupies an I/O thread (CM-P-066; changed at M3: the send runs on the caller's thread or on a handler thread, where application code runs anyway, not on the blocking executor).

Removed: the list in 6.7.

### 8.8 HCL: HTTP client transport

Files: `src/transport/http/client.cpp`, the client half of the split runtime, `src/transport/streamable_http_client_transport.cpp`, `include/mcp/transport/http/streamable_http_client.hpp`, `streamable_http_client_options.hpp`, `http_client_options.hpp`, `request_cancellation.hpp`.

Closes: G-03, G-10, G-12, G-29, G-32 (client side); CM-09, CM-11.

Acceptance, positive: rows CM-09 and CM-11 against a scripted HTTP peer; the GET listen loop restarts after an error, after a 404 followed by re-initialisation, and after `stop()`/`start()`; `stop()` against a peer that accepts the DELETE and never answers returns within `sessionTerminationTimeout` plus a bound; a live SSE stream of 10 000 events with a slow consumer stays within the configured buffer limit.

Acceptance, negative: after cancelling a request no bytes of its late response reach a handler; with a user `RequestExecutor` and `serializeExecutorCalls = true`, calls do not overlap.

### 8.9 SRV: server core and tasks

Files: `include/mcp/server/server.hpp`; `src/server/server*.cpp`, `server_internal.hpp`, `server_task_workers.cpp`, `tool_task_context.cpp`; `src/util/tasks.cpp` and the task receiver headers; `src/server/subscription.cpp`.

Closes: G-15 (server side), G-22; CM-10 for the server core.

Acceptance, positive: 500 concurrent task-augmented `tools/call` requests run with no thread beyond the runtime's; `tasks/result` for a running task occupies no thread while it waits; status notifications for one task arrive in mutation order under concurrent mutation; `stop()` with tasks running, awaiting input and cancelling, from outside and from a task's own work function.

Acceptance, negative: a task started after `stop()` is refused and reported cancelled; a status observer that blocks does not delay `tasks/cancel`.

### 8.10 HSV: HTTP server and runner

Files: the server half of the split runtime; `src/transport/http/server.cpp`, `streamable_http_server_impl.hpp`, `streamable_http_server_post.cpp`, `_legacy.cpp`, `_streams.cpp`, `_authorization.cpp`, `sse_stream_channel.cpp`; `src/server/streamable_http_runner.cpp`, `combined_runner.cpp`; `include/mcp/transport/http/streamable_http_server.hpp`, `http_server_runtime.hpp`, `http_server_options.hpp`, `include/mcp/server/streamable_http_server_runner_options.hpp`.

Closes: G-06, G-07, G-08, G-13 (rest), G-24, G-25, G-26, G-27, G-32 (server side), G-34; CM-12; CM-03 and CM-10 over HTTP.

Acceptance, positive: the three effects of row CM-12; the I/O watchdog of CM-03; `runner.stop()` while a handler awaits a client reply with no timeout returns and the handler's future holds the stop error; a runner stopped and started again answers 404 for a session id of the first run; token verification through the executor path with the task dropped refuses the request.

Acceptance, negative: no request handler, resolver, verifier or stream callback is entered while a transport lock is held (fixture assertion); a POST for a `Closing` session creates no stream; a session-less legacy GET receives nothing addressed to another server.

Named behaviour changes: a request for a session that is `Closing` gets 404; after a restart, old session ids get 404 instead of the JSON-RPC "Session not initialized" error.

### 8.11 STD, AUX, REL

**STD.** Files: `src/server/stdio_runner.cpp`, `src/transport/stdio.cpp`, `src/client/stdio_client_transport.cpp`, `src/detail/inbound_loop.cpp` and its header (deleted). Closes G-04, G-11 (rest), G-28; CM-10 on stdio. Acceptance: the CM-10 scenario over a real subprocess; `StdioServerRunner::stop()` returns while the peer keeps its end open and sends nothing (POSIX gating; Windows per DEV-1); `CombinedServerRunner::stop()` stops both transports.

**AUX.** Written in T0 from its audits (`.docs/requirements/concurrency-audit-2026-12-06/auth-helpers.md`, `mrtr-subscriptions.md`, `stdio-ext-residue.md`). The scope below is the implementer's proposal; the owner approves it when AUX starts. **Approved by the owner on 2026-12-12 (D22); AUX starts on the post-M4 branch (D25).**

- `src/auth/jwt_jwks_cache.cpp`, its header and its options: the `Worker` threads go and retrievals run on the runtime; waiters become completions with a cancellation slot; a retrieval gets its own deadline; the clock and the wait hook leave the cache mutex; the two helpers that take a lock by reference go. Closes G-48, G-49, G-50, G-51 and the auth half of G-47.
- `src/auth/loopback_receiver.cpp`: handle and core, so destruction is a `stop()`; `stop()` completes the waiter; one promise per wait. Closes G-46, G-55.
- `src/auth/resource_authorization_session.cpp`, `src/auth/oauth_token_endpoint.cpp`, `src/auth/enterprise_managed_authorization_provider.cpp`: stored closures capture a core; the single-flight waits become completion lists with cancellation. Closes G-52 and the auth half of G-53.
- `src/auth/protected_resource_metadata.cpp`, `src/auth/oauth_client.cpp`, `src/auth/client_registration.cpp`: the DNS preflight and the HTTP exchange run with a deadline on the blocking executor or on the asynchronous HTTP client of HCL; one registration per issuer at a time. Closes G-54, G-57.
- `src/schema/validator.cpp`: the compiled-schema cache outlives every thread that can use it. Closes G-71.
- Header comments of the auth classes rewritten from the evidence (G-56), together with REL.
- Stays as documented leaf-mutex code: the in-memory token storage and client credentials store, the sync-hook registry, the grant mutex of the enterprise provider, the mutexes of `CachingAccessTokenProvider` and `ResourceAuthorizationSession`, and the mutexes of the loopback receiver and the JWKS cache once they are no longer held across I/O.
- Public API: every auth class except `LoopbackRedirectReceiver`, `OAuthTokenVerifier` and `OAuthServerAuthorizationOptions::tokenVerificationExecutor` appeared after `v0.2.5` and can change without a deprecation step. A `runtime` field on `JwksCacheOptions`, `LoopbackReceiverOptions` and `OAuthResourceAuthorizationOptions` is an addition that Appendix C does not list yet.
- Not in AUX: the rows T0 added for subscriptions and MRTR close with CLI (G-36, G-37, G-41, G-43, G-45, G-60, G-69, G-70, G-80, G-81, G-82) and SRV (G-35, G-38, G-39, G-40, G-42); the stdio rows close with STD (G-58, G-59, G-61 to G-68, G-72, G-73, G-77).

Acceptance: every scenario of the rows above passes; the allow-list entries with `removed_by` AUX (19 at T0) are gone or are listed leaf mutexes; no JWKS retrieval, token request or discovery request can outlast its deadline or a `stop()`.

**REL.** Thread-safety sections of every touched public header rewritten from the evidence; `docs/api_overview.md`, `docs/quickstart_client.md`, a new `docs/concurrency.md` describing section 6 in user terms and a migration note for handler threading; `CHANGELOG.md`; examples updated only where they used removed APIs; the API cleanup of decision D7; the final allow-list. Acceptance: every statement in `docs/concurrency.md` cites a CM scenario; `check_version_consistency.py` passes for the version the owner chooses.

## 9. Test lanes

### 9.1 Lanes

| Lane | What runs | Gating |
|---|---|---|
| L1 | Unit and in-process tests, legacy and stateless modes, Linux, macOS, Windows MSVC. Includes the matrix on the manual runtime | yes |
| L2 | Auth-off build | yes |
| L3–L5 | Python interop, TypeScript interop, conformance suite, as defined by the extensions plan | yes (invariant 7) |
| L6 | AddressSanitizer with UBSan, and ThreadSanitizer, on the full suite (`.gitlab-ci.yml:296-357`) | yes |
| L7 | Coverage gate, `run_checks.py` (now including the policy check), clang-tidy, clang-format | yes |
| L8 | Soak: `ctest -L concurrency --repeat until-fail:200` under ThreadSanitizer, threaded runtime | at milestone gates |
| L9 | Benchmark: `mcp_sdk_bench_roundtrip`, fixed runner | at M2, M3, M4 and final (row CM-17) |

A lane that does not exist is a blocker for the rows that need it. T0 item 9 establishes the state of each.

### 9.2 The teardown matrix

A cell is (object, pending state, stop origin).

- **Objects:** client over stdio; client over HTTP, stateless; client over HTTP, legacy; server over stdio; runner, stateful; runner, stateless; bare router.
- **Pending states:** idle; request in flight to a silent peer; the same with a timeout armed; subscription open; live SSE stream open; GET listen in backoff; discover probe pending; deferred token verification pending; task running; task awaiting input; legacy handler future pending.
- **Stop origins:** another thread; a request handler; a notification handler; a progress callback; a response callback; a subscription event or stream-end callback; a token provider or verifier; a task work function; two origins at once; and, for each of these, dropping the last handle instead of calling `stop()`.

Per cell, three effects are asserted:

- (a) every future obtained before the stop is ready, with a value or an exception;
- (b) the stop returns within the bound when no user callback is running;
- (c) after the stop returns the runtime is drained and the callback counter has not moved; the scope count is zero.

On the manual runtime each cell is run once to count its steps N, then replayed N+1 times with the stop issued after step k, for k = 0…N. On the threaded runtime each cell runs under ASan and TSan, and on Linux the thread count before and after is equal.

Cells that cannot exist (a token provider on stdio) are listed as not-applicable in the registry with the reason. Cells where user code blocks run on the threaded runtime only and say so.

## 10. Joint closing gates

Dependencies unlock starting a package, never completing it.

- **RT closes with RTR.** The primitives are done only when the router runs on them.
- **CLI closes with HCL and the client half of STD.** Between them, HTTP sends go through the blocking-executor adapter, which caps concurrency; that state is never released.
- **SRV closes with HSV and the server half of STD.**
- **The legacy-handler adapter closes with CM-16.** It is done only when the unmodified examples pass.
- **Every package that removes a test or a registry scenario closes with its replacement** from T0 item 8, in the same commit.
- **No release is cut between M2 and M4** unless both tracks are at the same gate.

## 11. Recorded deviations

A deviation is not an approved reduction in scope. Each one names its unlock path.

| ID | What | Why | Rows | Unlock |
|---|---|---|---|---|
| DEV-1 (pre-registered; invoked at STD-1, Appendix I.4) | On Windows, a stdin read that cannot be interrupted is abandoned at stop: `StdioServerRunner::stop()` only sets the stop flag, `run()` returns when the next line or the end of the input arrives, and `~StdioServerRunner` stops waiting for it after 1 s and leaves the core to `run()`, which holds it. The stdio client's reads and writes end only when the child ends | No verified way to cancel a synchronous console or pipe read from another thread; no unverified `CancelIoEx`/`CancelSynchronousIo` code shipped | CM-01 and CM-07 for the stdio server and the stdio client on Windows | Establish on the Windows runner whether `CancelIoEx`/`CancelSynchronousIo` (or overlapped reads) interrupt the read; if one does, use it and close DEV-1 |
| DEV-2 | A legacy `RequestHandler` whose future is not ready holds one blocking-executor thread. That work holds the router core and its runtime until the future is fulfilled. On a manual runtime the blocking executor is the thread that polls: `poll()` waits there until the future is ready, like for every other blocking hook on a manual runtime | `std::future` has no continuation; the signature is public since before 0.2.5. A runtime destroyed while a thread is parked would wait for the user's future in its destructor. A timer that looked at the future again on a manual runtime was tried and withdrawn (Appendix F.6) | CM-02 for user-supplied legacy handlers only | The owner removes the future-returning handler type (decision D7) |
| DEV-3 | The policy check is pattern-based | A semantic check needs a clang plugin | CM-01, CM-02, CM-04, CM-05, CM-18 are proved by the pattern record plus sanitizer lanes, not by a proof | A clang-tidy check, if the owner wants one |
| DEV-4 | The router keeps its protocol state behind one mutex instead of on a strand, and so does the client (decision D17). Rule M7 holds in substance: fulfilling a future never needs the handler executor | Eleven spot-check rounds ended in MISMATCH, and from round 5 on most findings were teardown defects in the router. Its synchronous public methods had to wait for the strand from every thread, and each case needed a gate of its own (Appendix F.5). The client's public methods are synchronous too | CM-04 and M7 for `src/jsonrpc/` and `src/client/` | None planned. The policy record (`mutex: 1`, no `lock_ref_param`, no `manual_unlock`) shows that the router's lock is taken in one scope at a time and never handed on; the TSan lane and the round-12 review (Appendix F.6) found no user code under it. SRV decides in its own package whether it follows this model |
| DEV-5 | A `stop()` or the release of the last runner handle made from inside the request handler that is to answer a pending HTTP request returns only when `HttpServerOptions::deferredRequestTimeout` answers that request with `503` (30 s by default; never when the timeout is not positive) | The runner's request path keeps the handler's frame as a lease across a deferral, so `stop()` waits for the deferred answer (D28); a lease cannot exclude its own holder, unlike a frame (the frame-hold family, H.5; N.8 consequence 1) | CM-07 for the runner's request-handler stop and drop origins (22 matrix cells; the rig sets 1 s and widens bound (b), D29 c) | The inline-start design after M5: in concurrent mode the router starts the handler inline on the pass's thread, so the handler runs as a frame `join()` already excludes |
| DEV-6 | Rule M6 holds up to the router and the client core. The HTTP client transport keeps three scopes (application code, hook calls, deliveries) and its stop flags; the HTTP server transport, `HttpServerRuntime` and the runner end their work by closing scopes and settling deferred waits, not through a `CancelSource` tree | The one-scope merge of the HTTP client transport is not a clean lift (decision (a) of G.6, three read-only surveys); the server side was built on scopes in HSV and stayed so | CM-07 and CM-09 for the HTTP client transport, the HTTP server and the runner; CM-04 there | Extend `CancelSource` through the transports and the server: one scope per transport run that every call into the application enters, and a cancel token per operation |
| DEV-7 | The differences of Appendix G.5 not covered by D17: `Transport::asyncSend(message, completion)` has no `SendContext` and its default calls `send()` on the calling thread; `HttpClientRuntime::asyncExecute(request, completion)` has no cancel-token parameter (`request.cancellation` and `cancelInFlight()` end an exchange); `StreamableHttpClient` keeps its state behind one leaf mutex with `listenEpoch` and `listenCloseGeneration`; `serializeExecutorCalls` is turn-taking, not a queue on the blocking executor; the legacy HTTP+SSE fallback is blocking code that holds a blocking-executor thread; an operation whose thread waits makes its exchange on that thread with a private context; on `Runtime::manual()` the transport's `stop()` sends no session DELETE; the reader of a stdio child is `runtime::detail::ReaderThread`, created and joined by the transport, not `Runtime::spawnReader()` | Built this way in CLI and HCL (Appendix G); each keeps the observable contract (exchanges concurrent, no SDK wait on an I/O thread). Gate M3 was declared with them (Appendix L) | CM-02 and CM-04 for `src/transport/` and the stdio client transport; CM-14 for the session DELETE on a manual runtime | The HTTP client transport follow-up of DEV-6, and a `Runtime::spawnReader()` interface; none planned |
| DEV-8 | The ordered callback queue (`Router::enqueueCallback`) has no bound: a peer that floods notifications, progress or responses while a callback blocks grows the client's memory without limit | Flow control deferred past M5 (D20, D23, ledger L-1; D29) | none of CM-01 to CM-18 (remark M3-R4) | A bound in `RouterOptions` with an overflow policy, and read backpressure in the SSE, stdio and HTTP readers |
| DEV-9 | Windows-only behaviours are not executed: the lookup threads, the exit-time schema guard that does not join compiles in progress on Windows, and the regression tests that start a child process (the stdio server stop cases GAP-P-404, P-405, P-412, P-413, the exit-time cases of `gap_server_subscriptions` and `gap_auth_flow`), which skip there | No Windows run of them; the Windows lane runs the rest of the suite (pipeline 33033) | CM-01, CM-07 and CM-08 on Windows; G-71 on Windows | One targeted run on the Windows runner before any release (D29) |

Rows under a deviation can reach **locally exercised** at most until the unlock.

## 12. Milestone gates

| Gate | Packages | What an outside reviewer can observe |
|---|---|---|
| M0 | T0 | The policy check and the gate script each fail on a planted violation. Every Appendix A row has a recorded test result. The benchmark baseline and the matrix pre-fix record exist |
| M1 | H0 | Nine regressions that fail on `f9ef667` and pass on the H0 commit; no public signature changed |
| M2 | RT, RTR | A bare router handles 1000 concurrent inbound requests on a two-thread runtime. `src/jsonrpc/` contains no `thread_pool`, no `std::thread`, no `.detach()` |
| M3 | CLI, HCL, STD (client half) | 100 clients created and destroyed change the thread count by zero. The client rows of the matrix pass on the manual runtime, stepwise. A timed-out HTTP request is cancelled while its exchange is still open |
| M4 | SRV, HSV, STD (server half) | The CM-12 effects. `ping` keeps answering while every handler thread is blocked. A tool that awaits sampling works over stdio |
| M5 | AUX, REL | One commit with passing records for every lane and every non-deviated row; the policy record equals the target allow-list; the benchmark is within the threshold; the docs cite scenarios |

## 13. Verification loops

- **Self-audit before a claim.** Before a package is reported as locally exercised: run the falsification test for every closed gap row against the pre-package commit, review the diff against section 6, and record verbatim any check dropped for harness reasons.
- **Independent spot-check at every gate.** A reviewer agent that has not seen the implementation session samples at least five rows of the gate. For each it reads the row, reads the test, runs it, and tries one stop origin or interleaving the registry does not list. Its report goes to the owner unedited. One mismatch reopens the affected rows and demotes every unsampled row of that package to partial.
- **Adversarial round per track.** At M3 and M4 a second reviewer is asked only to break teardown. This is the review that found new defects four times; it stays in the loop until one round finds nothing.
- **Lessons become gates.** A defect found during execution adds a matrix axis value, a registry scenario or a policy pattern, not only a fix.

Forbidden outcomes, by name: self-graded acceptance; a filtered run reported as a lane; a sleep presented as an interleaving; a refusal test closing a positive row; a package closed on its interface; an allow-list entry raised to pass; a thread-identity check added "temporarily"; a new ordering comment in `stop()` instead of a scenario; "teardown is safe" without the matrix record; debug code left in the accepted commit.

## 14. Separated powers

The implementer never does these alone:

| Action | Authorised by |
|---|---|
| Adopting this plan; starting any package | owner |
| Committing this file | owner (granted on 2026-12-06, D10) |
| Pushing a branch | owner |
| Editing `.gitlab-ci.yml` | implementer (standing grant of 2026-12-02) |
| Editing `.github/workflows/` | owner, after seeing the diff |
| Merging to `main`; pushing `main` to either remote | owner |
| Version bump, tag, package publish | owner. 0.3.0 was withdrawn on 2026-12-06 and is not re-tagged without a new instruction |
| Adding or raising an allow-list entry | owner |
| Removing or deprecating a public API that existed in 0.2.5 | owner (D7) |
| Changing a documented default or callback threading contract | owner (D4, D5, D8, D9) |
| A third-party dependency | owner. None is planned |
| Accepting, invoking or extending a deviation | owner |
| Declaring a milestone gate passed | owner, after the reviewer's report |

## 15. Decisions

D1 to D15 were decided by the owner on 2026-12-06: every recommendation below was accepted as written. T0 raised fourteen further questions (Q1 to Q14, Appendix D.9); they are open.

| # | Question | Decision |
|---|---|---|
| D1 | Adopt the plan | Yes, starting with T0 only |
| D2 | Release shape | H0 goes into the next release (0.3.0 when the owner re-releases it). The model is the following minor |
| D3 | Branching | H0 on its own branch and merge request. The model on `feat/concurrency-model`, merged per milestone gate (M2, M3, M4, M5), because each gate leaves `main` consistent and a single merge request would exceed what a review can read |
| D4 | Handlers leave the I/O thread | Yes. Without it rows CM-03 and CM-10 cannot close and G-04, G-05 stay |
| D5 | Default for request handlers of one session | Concurrent, with `HandlerConcurrency::kSerial` as opt-in. Today the behaviour depends on the transport (serial on stdio, concurrent on HTTP) |
| D6 | Default runtime | One shared process-wide runtime, with injection. A runtime per object brings the self-join problem back per object |
| D7 | Removed APIs | Delete what only the withdrawn 0.3.0 had (`Client::waitForDeferredDeletions`, `Router::stopTimeoutWorker`, `isCurrentThreadTimeoutWorker`, `isCurrentThreadAnyTimeoutWorker`, `Transport::closeStreams`, `closeRequestStream`). Keep what 0.2.5 had as deprecated no-ops for one minor (`Router::applySharedPools`, `RouterOptions::timeoutPool`/`completionPool`, the runner's `sharedCompletionPool`/`sharedTimeoutPool`), then remove. Appendix C |
| D8 | What `stop()` waits for | A running user callback, without limit, as today; `stop(timeout)` for callers who want a bound |
| D9 | `serializeExecutorCalls` | Applies to a user `RequestExecutor` only. The built-in HTTP path is concurrent |
| D10 | This file and the audit reports | **Decided by the owner on 2026-12-06:** the plan is committed; the three audit reports are saved under `.docs/requirements/concurrency-audit-2026-12-06/`, uncommitted, like the earlier research reports. The recommendation was to commit on the T0 branch; no such branch exists yet, so the commit is on `refactor/split-large-sources` |
| D11 | Language floor | Stays C++17 |
| D12 | Benchmark threshold | At most 10 % lower throughput and 10 % higher median latency than the T0 baseline at 64 concurrent requests; no threshold on thread count other than CM-15 |
| D13 | Independent spot-check | A separate reviewer agent reporting to the owner, as in the extensions plan |
| D14 | Consumer dry-run before the tag | Recommended this time: the handler threading contract changes. The earlier decision (none) was made for an additive release |
| D15 | `boost::asio::any_io_executor` in the public `Runtime` API | Accept. Public headers already expose `boost::asio::thread_pool` |
| D16 | The router after eleven failed M2 spot-checks | **Decided by the owner on 2026-12-08:** simplify the router instead of running a twelfth round on the strand-confined core. One state lock, one activity gate, one ordered callback queue (deviation DEV-4, Appendix F.5) |
| D17 | Where the client keeps its state (package CLI) | **Decided by the owner on 2026-12-08:** like the simplified router: one lock that is never held while user code runs, one place that waits, a handle over a shared core. Not on a strand (DEV-4 extended to `src/client/`) |
| D18 | Review of the round-12 fixes | **Decided by the owner on 2026-12-08:** one bounded check, limited to the round-12 fixes and their records, while CLI starts. A crash, race or deadlock it finds is fixed; remarks on wording go to REL (Appendix F.6) |
| D19 | Questions Q1, Q3, Q4, Q5, Q6, Q7, Q9 and Q12 of Appendix D.9 | **Decided by the owner on 2026-12-08:** the recommendation in every case. Q1: no second GET after a 405. Q3: replacing an availability callback and `clearHook` keep waiting for a running call. Q4: `ClientSubscription::cancel()` and `unregisterSubscriptionHandler` do not wait for a running handler; only `Client::stop()` does. Q5: dropping the last `ClientSubscription` leaves the subscription open. Q6: each attempt of a multi-round-trip request has its timeout; no deadline for the round. Q7: a bounded tail of a stdio child's stderr is kept. Q9: after an `initialize` that timed out the session is failed for good. Q12: `stop()` calls a pending `sendRequestAsync` callback once with an error before it returns |
| D20 | Flow control for the messages a server sends to a client (remark M3-R4 of the first M3 check: the live SSE read chain hands every message to the router's ordered callback queue, which has no bound) | **Decided by the owner on 2026-12-09:** in M4, for the client and the server together. M3 closes without it |
| D21 | When `Client::stop(std::chrono::milliseconds)` and `HandlerConcurrency` are built | **Decided by the owner on 2026-12-09:** the client parts in M3 (`165f453`); the server and runner parts follow in SRV and HSV |
| D22 | Close-out round 1: the AUX scope and the four open AUX questions | **Decided by the owner on 2026-12-12 (ratification form):** the AUX scope of section 8.11 is approved as written. Q10: yes - a lookup is bounded by `fetchTimeout` even when a custom fetcher misbehaves (GAP-P-905 stands), no - no second retrieval starts against an overrunning one (GAP-P-907 is deleted). Q11: the two verification executors do not share a thread until AUX removes the question (GAP-P-909 is deleted; GAP-P-910 keeps the no-hang check). Q13: yes - one registration per issuer, every caller ends on the stored client (GAP-N-953 stands). Q14: the question disappears with section 6.2; the documented behaviour stands and GAP-N-901 is deleted. AUX executes the scenario fates when it starts (D25). |
| D23 | D20 revisited (flow control for the messages a server sends to a client) | **Decided by the owner on 2026-12-12:** deferred to the residual ledger (Appendix M, L-1) with an unlock path; D20's "in M4" placement is superseded. M4 and M5 close without it. |
| D24 | Residual disposition for the close-out | **Decided by the owner on 2026-12-12:** the residual ledger of Appendix M governs. The stale runner-cell reasons are rewritten to ledger pointers now; the 107-cell diagnosis moves to the post-merge backlog; the CM-P-702 ratchet is retired (exhaustive coverage is backlog, not a done criterion); the K.3 open items are accepted with records and unlock paths. |
| D25 | Close-out topology | **Decided by the owner on 2026-12-12:** Path A. One full-lane CI record on the rt/work tip; the owner declares M4; rt/work merges to main. AUX and REL then run on a fresh branch; a second full-lane record closes M5; the second merge lands it. D3's per-gate merging returns as two merges. |
| D26 | Version and release shape at close | **Decided by the owner on 2026-12-12:** the version stays 0.3.0 and D2 is amended - the model ships in 0.3.0, not in a following minor. **No release is created:** no tag, no Conan publish, no GitHub release until the owner separately authorizes one; merging to main is not a release. D14's consumer dry-run stays recommended before any future tag. |
| D27 | Order of the M4 close-out after the CI record was re-read (K.5) | **Decided by the owner on 2026-12-18:** the evidence gate is fixed first and checked by a local replay; `rt/work` then merges to `main` before the M4 declaration; the pipeline of that merge is the first full-suite record on every lane, and the owner declares M4 on it. D25's order (declaration, then merge) is reversed for this merge only. A full pipeline that includes the coverage lane may take about 90 minutes; per-job fail-fast applies. Pipelines confirm, they do not iterate: everything that can run locally is green locally before a push, and small changes are batched instead of pushed one by one. |
| D28 | The open questions of N.5 and the audit of N.6 | **Decided by the owner on 2026-12-19** ("looks good, get this done", on the recommendations given that day): gate M4 is declared on pipeline 32968 (Appendix O); the five allow-list entries of N.5 are approved and the stale entries of N.6 are relabelled `keep`; GAP-P-910 is deleted and the restriction it probed stays documented; `stop()` of the HTTP server waits for a handler that deferred its answer; the audit findings of N.6 are fixed on `aux/work` in one batch together with the session stop reaching the token host DNS check, the single-use rule of a resume function and the rework of GAP-P-901 to P-904; the two findings outside the concurrency work (schema validator crash, teardown-matrix crash) are fixed in the same batch; one review round, one push, one pipeline. `Runtime::shared()` after static destruction and REL follow on the next branch. |
| D29 | The road to gate M5 after the second merge | **Decided by the owner on 2026-12-19** ("approve all of them as you recommended", on the analysis of that day, Appendix P): (a) the coverage lane is shortened by fixing its `lcov` capture and by one job per protocol mode; (b) the runner and `HttpServerRuntime` follow the `Client` rule - every `stop()` from outside returns when the run has ended, a `stop()` from inside the runner's work returns at once while another one waits, and the matrix keeps judging every return; (c) a stop or drop from inside the handler that answers the request waits for `deferredRequestTimeout` (D28) - recorded as DEV-5, unlocked by the inline-start design after M5; the matrix rig sets one second; (d) lanes L8 and L9 run locally on the M5 commit and their records are attached; section 17 is amended for these two lanes; (e) the removal of `StdioServerRunner::startAsync()` is approved and listed in the changelog; (f) the fourteen pending allow-list entries are approved as `keep`; (g) the GitHub mirror is fast-forwarded to `main`. Accepted with them, as recommended in the same analysis: stop delivery to a built-in exchange gets an inline leaf registration; flow control (L-1) stays deferred past M5 and the documentation says the callback queue has no bound; the differences of G.5, rule M6 for the HTTP client transport and DEV-1 (invoked) become recorded deviations and section 6 is rewritten to the model the code has; a planned CM scenario that a GAP witness proves is re-pointed to it, the rest are written or retired with a reason; GAP-N-902 is deleted; the Windows-only behaviours are a recorded limitation with one targeted run before any release. |
| D30 | Gate M5 and the third merge | **Decided by the owner on 2026-12-20** ("I declare M5. Merge m5/work to main."): gate M5 is declared on pipeline 33083 (Appendix Q), with the soak shortfall of two binaries and the open items of P.7 known; `m5/work` merges to `main`. No release: D26 stands - no tag, no Conan publish, no GitHub release without a separate authorisation. |

Set by the implementer unless the owner objects:

| Question | Default |
|---|---|
| Where the primitives live | `include/mcp/detail/`, installed, no stability promise, so tests can include them |
| `sessionTerminationTimeout` | 2 s |
| Initial `RuntimeOptions` | 2 I/O threads, `max(4, hardware_concurrency)` handler threads, 8 blocking threads; revisited in HSV from the benchmark |

## 16. Risks

Written as "this failed, why".

| # | Failure | Guard in this plan |
|---|---|---|
| R1 | **Most likely.** Old and new models coexisted for weeks and produced races neither had alone | Two file-disjoint tracks; joint gates in section 10; no release between M2 and M4; the ratchet makes the remaining old sites visible per commit |
| R2 | **Most damaging.** A consumer relied on handlers running inline, in order, on one thread (thread-local state, unsynchronised handler state) and broke silently | D5 opt-in serial mode; a migration note in REL; the consumer dry-run of D14; a debug assertion mode that reports handlers touching SDK objects from unexpected executors |
| R3 | Strand hops cost throughput on small requests | Row CM-17 and lane L9 at three gates, not only at the end; `dispatch` instead of `post` when already on the strand |
| R4 | The test suite (135 files) asserted today's threading in many places; rewriting it hid regressions | T0 item 8 maps every removed test to its replacement before any is removed; section 10 forbids removing without replacing |
| R5 | The blocking executor filled with legacy handlers and synchronous hooks, and looked like the old pool starvation | It never serves SDK-registered handlers; saturation is reported through the error reporter; DEV-2 names the unlock |
| R6 | The shared runtime outlived or predeceased something at process exit | Rows in RT for exit with pending work and `exit()` from a handler; `Runtime::shutdown()` for applications that want explicit control |
| R7 | Windows behaved differently (self-join waits forever instead of failing; stdin cannot be interrupted) | Windows MSVC is in L1 for every RT and STD row; DEV-1 is pre-registered instead of discovered |
| R8 | The change was too large to review, and review rounds again found teardown defects | Per-gate merges (D3); the matrix replaces "read `stop()` and think"; the adversarial round of section 13 runs until it finds nothing |
| R9 | **Hidden assumption.** That all protocol state could be strand-confined although `Session`, `Router` and `StreamableHttpServer` are public classes that users drive directly from their own threads. The risk came true: on the router the synchronous public methods had to wait for the strand from every thread, and eleven spot-check rounds failed (Appendix F.5) | The model changed (D16, D17, DEV-4): each object keeps its state behind a leaf lock that is never held while user code runs or a completion is delivered, so every public method may be called from any thread, callbacks included; synchronous getters read immutable snapshots (G-15). The TSan lane and the teardown matrix guard it |
| R10 | The manual runtime gave false confidence because blocking paths cannot run on it | Section 9.2 runs every cell on threads under both sanitizers as well; lane L8 soaks them |

## 17. Definition of done

The work is done when, for one named commit: every row CM-01 to CM-18 that is not under a recorded deviation is acceptance-verified by an evidence record from that commit; every Appendix A row, including those T0 adds, is closed by a regression that failed before its fix, or is recorded as refuted; every lane of section 9.1 has a passing record for that commit on GitLab CI; the policy record equals the target allow-list of Appendix B; the benchmark record is within the threshold of D12; the thread-safety sections of the public headers and `docs/concurrency.md` describe only behaviour that has evidence; every deviation is listed with its unlock path; and the owner has declared gate M5 passed. Merging, version, tag and publishing are recorded separately and are not part of this definition.

Amendment (D29 d): lanes L8 (soak) and L9 (benchmark) have no GitLab job. Their records for the named commit are taken locally and attached (Appendix P); the requirement of a GitLab record applies to lanes L1 to L7.

## Appendix A: gap inventory of 2026-12-06

Rows G-01 to G-34 were written from code reading before anything was built or run. Rows G-35 to G-82 were added during T0; row G-83 was added during H0. Every row is a hypothesis; what T0's tests found for each one, including corrections to the text below, is in Appendix D, and what H0 fixed is in Appendix E; where those differ from the text below, Appendices D and E govern. In the registry a row G-nn is `GAP-nn`.

Source: R = read by the plan author; A1, A2, A3 = audits before the plan (HTTP client; HTTP server and runners; router, session, server, tasks); A4, A5, A6 = audits of T0 item 6 (MRTR and subscriptions; auth helpers; stdio, extensions and the rest); B = the benchmark run; M = the teardown matrix; T = a T0 test author; H = an H0 implementer. "Kind": D = defect with a described failure, P = plausible under a named condition, S = stale contract.

| Row | Suspected gap | Where | Src | Kind | Closed by |
|---|---|---|---|---|---|
| G-01 | `verifyBlocking` waits forever when the executor drops the task (`task` stays on the stack, the promise never breaks); a retained closure dangles after an executor throw. Runs under the transport mutex | `src/transport/http/streamable_http_server_authorization.cpp:469-493`; lock at `src/transport/http/server.cpp:386` | R; lock A2 | D | H0 |
| G-02 | `runner.stop()` joins the I/O threads before any server's outbound requests are aborted; a handler blocked on `sendRequest().get()` with timeout 0 is never woken | `src/server/streamable_http_runner.cpp:1273-1287`; `src/server/server.cpp:386-391` | order R; hang inferred | D | H0, HSV |
| G-03 | `requestExecutorMutex` spans a whole exchange and is on by default: the timeout thread's cancel waits behind its victim; a GET poll and a reply POST wait behind a long POST; a server that keeps the GET open blocks every POST; the stop DELETE waits too | `src/transport/http/client.cpp:695`; `src/jsonrpc/router.cpp:991-993`, `:920-968` | lock and order R; interleavings A1 | D | HCL |
| G-04 | A handler that awaits a reply from the peer deadlocks on a single-reader transport; `tasks/result` parks the reader in `waitForTaskTerminal` | `src/server/stdio_runner.cpp:371`; `src/transport/stdio.cpp:227`; `src/client/client_dispatch.cpp:827`; `src/util/tasks.cpp:1595` | A2, A3; `:827` R | D | SRV, STD |
| G-05 | Four completion workers shared by all HTTP sessions; an async modern request holds two; four pending handler futures stall every request | `src/jsonrpc/router.cpp:57`, `:698`; `src/server/server.cpp:566-590`; `src/server/streamable_http_runner.cpp:175` | R; `server.cpp` A3 | D | RTR |
| G-06 | A request in flight is not protected from DELETE, idle expiry or LRU eviction; a POST spanning a DELETE re-creates stream and queue state for the dead session | `src/server/streamable_http_runner.cpp:576`, `:1202`; `src/transport/http/streamable_http_server_post.cpp:858-905`; `streamable_http_server_legacy.cpp:171-254` | A2 | D | HSV |
| G-07 | Session creation commits in the runner before the transport; an eviction in between leaves a transport session with no server | `src/server/streamable_http_runner.cpp:938` vs `streamable_http_server_post.cpp:858/905` | A2 | P | HSV |
| G-08 | Transport session state survives `runner.stop()` and a restart; old ids validate and then fail with an application error | `src/server/streamable_http_runner.cpp:1150-1287`, `:853-858` | A2 | D | HSV |
| G-09 | `options_` is read after being moved into the client; the listen loop's error reporter can be empty | `src/transport/streamable_http_client_transport.cpp:44-47`, `:235`, `:304` | A1 | D | H0 |
| G-10 | The GET listen loop ends for good on the first exception, a 404/405 or a `closeStreams()`; it is not restarted | `src/transport/streamable_http_client_transport.cpp:222-308` | A1 | D | HCL |
| G-11 | `InboundLoop::start()` is check-then-act; concurrent `join()` races; a self-join in the destructor terminates | `src/detail/inbound_loop.cpp:26-43`, `:80-84` | A1, A3 | D | H0, STD |
| G-12 | Transport `stop()` has unbounded waits: a DELETE without cancellation or timeout; a join of the listen thread | `src/transport/http/client.cpp:624-633`, `:2158`; `streamable_http_client_transport.cpp:109` | A1 | D | HCL |
| G-13 | `HttpServerRuntime`: `stop()` from an I/O thread terminates or deadlocks; the accept chain has no stop guard; a throw while spawning workers terminates; a moved-from object is dereferenced | `src/transport/http/runtime.cpp:2143-2152`, `:2308-2366`, `:2250-2267`, `:2799-2804` | A1 | P | H0, HSV |
| G-14 | Runner closures capture the outer object; moves are defaulted; the destructor dereferences a moved-from `impl_` | `src/server/streamable_http_runner.cpp:1137-1148`, `:1195-1244` | A2; lambdas R | D | H0 |
| G-15 | Session accessors return a `string_view` and a reference into guarded state; readers run unlocked during `initialize` | `src/lifecycle/session.cpp:633-652`; readers `src/server/server.cpp:473`, `:771-785`, `src/client/client.cpp:247` | A3 | D | CLI, SRV |
| G-16 | `dispatchResponse` calls an error reporter that may be empty | `src/jsonrpc/router.cpp:1086` | A3 | D | H0 |
| G-17 | A throw while arming the timeout leaves the request registered with no future returned | `src/jsonrpc/router.cpp:984-991` | A3; order R | D | H0 |
| G-18 | A timer can outlive its pool, or a request can lose its timeout, when `stopTimeoutWorker` races `sendRequest` | `src/jsonrpc/router.cpp:1170-1190`, `:873-892` | A3 | P | RTR |
| G-19 | `sendRequest` writes the request after a concurrent stop has already completed its future | `src/jsonrpc/router.cpp:984-993` | A3 | D | RTR |
| G-20 | An injected pool whose last owner is the router can be destroyed on its own worker | `src/jsonrpc/router.cpp:451-466`, `:504-505` | A3 | P | RTR |
| G-21 | `TaskWorkerState::spawn` can unwind with joinable threads in a local vector | `src/server/server_internal.hpp:168-218` | A3 | P | H0 |
| G-22 | The task status observer runs under a recursive lock; a blocked sink stalls every task mutation and `Server::stop` | `src/util/tasks.cpp:1987-2036` | A3 | P | SRV |
| G-23 | The session stays `kInitializing` after an `initialize` that timed out or was aborted | `src/lifecycle/session.cpp:502-520` | A3 | P | CLI |
| G-24 | `sessionMutex` is held across the user's server factory and `Server::start()` | `src/server/streamable_http_runner.cpp:604-636` | A2 | D | HSV |
| G-25 | Messages of stateless and single servers go to a queue keyed `""` that any session-less legacy GET drains | `src/server/streamable_http_runner.cpp:617-631`, `:978-984`; `streamable_http_server_streams.cpp:383-395`, `:502` | A2 | D | HSV |
| G-26 | Callbacks run under the transport mutex (`streamOpenedHandler`, `requiredScopesResolver`, verifiers, SSE availability callbacks); one that re-enters deadlocks itself | `streamable_http_server_post.cpp:627`; `streamable_http_server_authorization.cpp:449-527`; `streamable_http_server_streams.cpp:228-282` | A2 | P | HSV |
| G-27 | The 409 return and a throwing `streamOpenedHandler` skip the not-opened report; registry and activation entries leak | `streamable_http_server_post.cpp:588-627`; `streamable_http_runner.cpp:721` | A2 | P | HSV |
| G-28 | `StdioServerRunner::stop()` cannot interrupt the read; `CombinedServerRunner::stop()` does not stop stdio | `src/server/stdio_runner.cpp:300`, `:467-475`; `src/server/combined_runner.cpp:121-133` | A2 | D | STD |
| G-29 | Legacy mode holds `Impl::mutex` across network I/O; the 404 branch resets listen state without bumping the epoch | `src/transport/http/client.cpp:1806-1831`, `:1849-1850` | A1 | D | HCL |
| G-30 | Unbounded tables: `seenRequestIdsBySender_`, `seenOutboundRequestIds_`, `ignoredResponseIds_` | `src/jsonrpc/router.cpp:616`, `:830`, `:855` | A3 | D (not concurrency) | RTR |
| G-31 | Stale contracts: `client.hpp:110` names a nonexistent `SessionOptions::threading`; the runner option documents `hardware_concurrency` completion workers, the code uses 4; `router.hpp:56-64` documents a lock order the code never takes; `router.hpp:98-107` promises boundaries through `threadPoolWork`, which has no caller; `authorization.cpp:481-483` claims a dropped task throws | as listed; `streamable_http_server_runner_options.hpp:28-31` | first and last R; rest A2, A3 | S | H0, REL |
| G-32 | `SseStreamChannel` and `RequestCancellation` decide re-entrancy by thread id; a callback that hands work to a second thread and waits for it can deadlock | `src/transport/http/sse_stream_channel.cpp:108-125`, `:191-205`; `include/mcp/transport/http/request_cancellation.hpp:163-205` | A1 | P | HCL, HSV |
| G-33 | `Server::stop()` completes no inbound promise; only `~Router` does, so a transport thread parked on a handler future is released only by destruction | `src/jsonrpc/router.cpp:425-436`; `src/server/server.cpp:350-398` | A3 | D | RTR |
| G-34 | A deferred-response resume function holds the `io_context` strongly; its last reference can be dropped on a foreign thread after `stop()` | `src/transport/http/runtime.cpp:1352-1362` | A1, A2 | P | HSV |
| G-35 | A server never passes `notifications/cancelled` to its router: `Server::handleNotification` sends every one to the subscription registry and returns, so user handlers for the method never run and the router's inbound cancel mark is never set | `src/server/server.cpp:606-610`; `src/jsonrpc/router.cpp:753-791` | A4 | D | SRV |
| G-36 | On a client built with the public constructor (not owned by a `shared_ptr`) `ClientSubscription::cancel()` does nothing; a `listen()` that times out leaves the subscription registered, its handler live and a `maxConcurrentSubscriptions` slot taken | `src/client/client_subscriptions.cpp:723-745`, `:756-760`, `:311`; `include/mcp/client/client.hpp:188` | A4 | D | CLI |
| G-37 | `cancelSubscription` marks the subscription cancelled and then sends `notifications/cancelled` outside any try: a throwing send skips the router abort and the end report, and every later cancel returns early; the timeout path has the same hole | `src/client/client_subscriptions.cpp:525-528`, `:581-588`, `:396-416` | A4 | P | CLI |
| G-38 | `Server::stop()` runs `closeAll` first, which writes to sinks synchronously; a sink whose peer stopped reading stalls the stop before tasks are cancelled and outbound requests aborted | `src/server/server.cpp:362-390`; `src/server/subscription.cpp:750-757`, `:786-801` | A4 | P | SRV |
| G-39 | The subscription registry has no stopped state: a listen opened during or after `Server::stop()` stays open with no final response, and a registry destroyed with open entries never runs their completions | `src/server/subscription.cpp:825-836`; `src/server/server_subscriptions.cpp:73-148` | A4 | P | SRV |
| G-40 | `close()` is not ordered against deliveries a notifier has already snapshotted, nor against the pending acknowledgment: a notification can follow the final response, and the final response can precede the acknowledgment | `src/server/subscription.cpp:619-668`, `:720-805`; `src/server/stdio_runner.cpp:136-150` | A4 | P | SRV |
| G-41 | The client's per-subscription handler is copied under the lock and called unlocked; `cancel()` and `unregisterSubscriptionHandler` do not wait for an invocation in progress | `src/client/client_dispatch.cpp:739-749`; `src/client/client_subscriptions.cpp:602-614`, `:741-744` | A4 | P | CLI |
| G-42 | `SubscriptionRegistry` decides drain re-entrancy by thread id; a sink that hands its write to a second thread which closes or activates the same key deadlocks (the pattern of G-32) | `src/server/subscription.cpp:370-378`, `:539-543`, `:731-757` | A4 | P | SRV |
| G-43 | Dropping the last `ClientSubscription` does not cancel the subscription (defaulted destructor): stream, handler and slot stay until the server ends the stream or the client stops | `include/mcp/client/client_subscription.hpp:33` | A4 | P | CLI |
| G-44 | Stale contracts: `client.hpp` says `cancelSubscription` does not unregister the handler (it does); the `SubscriptionRegistry` class comment lost text and ends in a fragment | `include/mcp/client/client.hpp:313-315`; `include/mcp/server/subscription_registry.hpp:42-44` | A4 | S | CLI, SRV |
| G-45 | A synchronous MRTR round has no overall deadline (per-attempt timeouts only, plus the time of the user's input fetcher, for up to 5 attempts), and `MrtrRoundTrip::cancel()` has no caller | `src/client/client_dispatch.cpp:319-355`; `src/mrtr/round.cpp:299-305` | A4 | P | CLI |
| G-46 | Destroying a running `LoopbackRedirectReceiver` without `stop()` destroys its state before the HTTP runtime's threads are joined; a callback in flight uses destroyed members | `src/auth/loopback_receiver.cpp:236`, `:505-515`, `:534` | A5 | D | AUX |
| G-47 | JWT verification blocks under the HTTP transport mutex: a synchronous `handleRequest` and a second pass that verifies again run or await the JWKS retrieval while holding it, so every request of that server waits (extends G-01 and G-26) | `src/transport/http/server.cpp:386`; `streamable_http_server_authorization.cpp:590-596`, `:474-478`; `src/auth/jwt_jwks_cache.cpp:517-545` | A5 | D | HSV, AUX |
| G-48 | A JWKS retrieval has no deadline of its own: while one never ends, no new retrieval starts, and waiters accumulate, cannot be cancelled and keep their HTTP completions alive | `src/auth/jwt_jwks_cache.cpp:147-149`, `:336-343`, `:451-476` | A5 | P | AUX |
| G-49 | JWKS workers join each other: a callback on one retrieval thread releases the last cache owner while a second retrieval thread joins the first | `src/auth/jwt_jwks_cache.cpp:381-416`, `:230`, `:270-280` | A5 | P | AUX |
| G-50 | `~JwksCache` destroys the refresh executor on the releasing thread; a pool shared by the token verification and refresh executors is then destroyed on its own worker (the auth counterpart of G-20) | `include/mcp/auth/jwt/jwks_cache.hpp:39-40`, `:86-88`; `streamable_http_server_authorization.cpp:527-541` | A5 | P | AUX |
| G-51 | `JwksCache::resolve` on a refresh-executor thread waits for a retrieval queued on that same executor: the lookup stalls for `fetchTimeout` and is refused, or waits forever when the timeout is unbounded | `src/auth/jwt_jwks_cache.cpp:171-180`, `:517-526`, `:548` | A5 | P | AUX |
| G-52 | Token-provider single-flight waits are untimed and cannot be cancelled; waiters include the stop DELETE and the router's cancel send; a leader that re-enters its provider waits on itself | `src/auth/oauth_token_endpoint.cpp:976-990`; `src/auth/resource_authorization_session.cpp:254-261`, `:395-403`; `src/transport/http/client.cpp:722-745` | A5 | P | AUX, HCL |
| G-53 | Authorization I/O on a transport send cannot be cancelled: the built-in token executor and discovery fetcher use a private HTTP client with no cancel hook, so a transport stop waits for it (extends G-12) | `src/transport/http/client.cpp:714-753`, `:2158`; `src/auth/resource_authorization_session.cpp:86-87` | A5 | P | HCL, AUX |
| G-54 | The DNS preflight of discovery, token and registration requests runs with no deadline, outside the request timeouts | `src/auth/protected_resource_metadata.cpp:564-570`, `:715-730`; `src/auth/oauth_client.cpp:848-854`; `src/auth/client_registration.cpp:274-279` | A5 | P | AUX |
| G-55 | `LoopbackRedirectReceiver`: `stop()` does not wake `waitForAuthorizationCode`; `start()` after `stop()` replaces the promise a waiter is using; two waiters can share one future | `src/auth/loopback_receiver.cpp:226-227`, `:249-261`, `:296-361` | A5 | P | AUX |
| G-56 | Stale contracts in the auth headers: where JWKS retrievals run, that HTTP verification holds no I/O worker, and that no failure path leaves the cache waiting | `include/mcp/auth/jwt/jwks_cache.hpp:20-23`; `include/mcp/auth/jwt/access_token_verifier.hpp:33-35`; `include/mcp/auth/oauth_server_authorization_options.hpp:22-24`; `src/auth/jwt_jwks_cache.cpp:147-149` | A5 | S | AUX, REL |
| G-57 | Two concurrent dynamic client registrations for one issuer both register; the last save wins and one caller uses a client the store does not hold | `src/auth/client_registration.cpp:619-646` | A5 | P | AUX |
| G-58 | The stdio client transport's `stop()` takes the write lock before it closes stdin or signals the child, so a send blocked on a full pipe keeps `stop()` waiting; writes from the reader thread on both sides can form a cross-process pipe cycle | `src/client/stdio_client_transport.cpp:141-178`, `:203-211`; `src/transport/stdio.cpp:547-548` | A6 | D | STD |
| G-59 | The stdio reader and stderr threads end only at pipe end-of-file; the pipe ends are inherited by later children and grandchildren, which then withhold end-of-file from the joins, `waitForExit` and `shutdown` | `src/transport/stdio.cpp:418`, `:450-476`, `:499-503`, `:595-682`, `:799-815` | A6 | P | STD |
| G-60 | `Client::stop()` joins the stdio reader before it aborts in-flight requests, so a reader parked on a router future is never woken | `src/client/client.cpp:492` vs `:498`; `src/client/stdio_client_transport.cpp:190` | A6 | D | CLI |
| G-61 | No SIGPIPE protection: a send to a child that closed its stdin kills the host process | `src/transport/stdio.cpp:547-548`; `src/client/stdio_client_transport.cpp:201-212` | A6 | P | STD |
| G-62 | `StdioSubprocess::Impl` can be destroyed with a joinable stderr thread (`std::terminate`): move-assignment over a live subprocess, a client restart after an early exit | `src/transport/stdio.cpp:427-504`, `:513-523`, `:649-663`; `src/client/stdio_client_transport.cpp:92` | A6 | D | STD |
| G-63 | Attach mode writes frames from the reader and from the router's sender with no lock: interleaved output | `src/transport/stdio.cpp:195-213`, `:235`, `:283`, `:309`, `:767-774` | A6 | D | STD |
| G-64 | The attach-mode sender stays installed in the router after `run()`/`attach()` returned and refers to the caller's stream | `src/transport/stdio.cpp:767`, `:774-775` | A6 | P | STD |
| G-65 | An oversize inbound stdio line is dropped with no report, so the matching request waits forever when it has no timeout | `src/client/stdio_client_transport.cpp:296`, `:316-319`; `src/transport/stdio.cpp:562` | A6 | D | STD |
| G-66 | `subprocess_` is written by `start()` under one lock and read by `stop()` and `send()` under others or none; a restart after a stop on the reader thread would run two readers | `src/client/stdio_client_transport.cpp:77-111`, `:121-136`, `:164-178`, `:203-204`, `:288-296` | A6 | P | STD |
| G-67 | Stale contracts: `StdioSubprocess` query methods and `StdioTransport` static methods are documented as thread-safe | `include/mcp/transport/stdio_subprocess.hpp:22-24`; `include/mcp/transport/stdio_transport.hpp:29-33` | A6 | S | STD |
| G-68 | The child's stderr is always captured, grows without bound, and nothing reads it (not a concurrency defect) | `src/client/stdio_client_transport.cpp:89`; `src/transport/stdio.cpp:456-461` | A6 | D | STD |
| G-69 | `sendRequestAsync` drops its callback silently on `stop()`, when the task cannot be posted, and when the response future holds an exception | `src/client/client_dispatch.cpp:605-629`; `src/client/client.cpp:463`, `:498`, `:518` | A6 | D | CLI |
| G-70 | The protocol-probe gate waits untimed on another thread's probe and decides re-entrancy by thread id (the pattern of G-32) | `src/client/client_protocol_mode.cpp:481-511` | A6 | P | CLI |
| G-71 | The process-wide compiled-schema cache is a function-local static that is destroyed at exit while task worker threads may still validate | `src/schema/validator.cpp:554-558` | A6 | P | AUX |
| G-72 | `CombinedServerRunner` gives one factory to both runners (concurrent `SimpleServer::build`), leaves HTTP running when the stdio half throws, and is destroyed under a running stdio loop | `src/server/combined_runner.cpp:38-45`, `:60-75`, `:135-164`; `src/server/simple_server.cpp:116`, `:358` | A6 | P | STD |
| G-73 | An attach-mode response that fails framing validation is answered with a parse error for an unknown id; the request never gets its reply | `src/transport/stdio.cpp:227-235`, `:300-317` | A6 | P | STD |
| G-74 | `HttpServerRuntime::stop()` takes about 2 s in most runs even when idle: the posted `sessions_.cancelAll()` handler is not drained and the stop path waits out its 2 s bound | `src/transport/http/runtime.cpp:2124-2134` | B, T | D | HSV |
| G-75 | `Router::dispatchRequest` keeps using the router after its request handler returned; a handler that releases the last owner leaves it reading freed memory | `src/jsonrpc/router.cpp:658-660`, `:528` | M | D | RTR |
| G-76 | `HttpServerRuntime` creates its `io_context` with a concurrency hint of `workerThreadCount` while 1 + N threads run it; with one worker a second connection's handler does not run while one handler is blocked (the cause is inferred) | `src/transport/http/runtime.cpp:2169-2192` | T | D | HSV |
| G-77 | `~StdioServerRunner` neither stops nor waits for a `run()` that is still reading on another thread; the loop then uses the destroyed runner | `src/server/stdio_runner.cpp:187`, `:300`, `:329` | M | D | STD |
| G-78 | Two concurrent stops race in `Router::stopOutboundRequests`: it empties the in-flight table under the lock and completes the promises after releasing it, so the second stop returns while the first is still completing | `src/jsonrpc/router.cpp:1023-1047` | M | P | RTR |
| G-79 | A token-verification task that the executor kept still calls the user's verifier after the runner's `stop()` returned | `src/transport/http/streamable_http_server_authorization.cpp:527-541` | M | D | HSV |
| G-80 | The client's token-provider wrapper calls the provider's `authorizationContext()` after `accessToken()` returned, even when that call stopped or dropped the client: a user callback starts after the stop | `src/client/client.cpp:107-108` | M | D | CLI |
| G-81 | `Client::stop()` on the callback worker returns at once (`try_to_lock`) while another `stop()` is still running, so its guarantees do not hold when it returns (the mechanism is inferred) | `src/client/client.cpp:449-455` | M | P | CLI |
| G-82 | `~Client`, direct or deferred to the reaper, can free the client while an application thread is still inside a blocking HTTP send on it (the inbound lambda captures raw `this`) | `src/client/client.cpp:357-370`; `src/client/client_lifetime.cpp:343-347` | M | D | CLI |
| G-83 | `TaskReceiver::createTask` copies the created `Task` after the store inserted it; an allocation failure in that copy makes the caller answer `-32602` ("Task creation rejected") while the task stays `working` in the store with no worker | `src/util/tasks.cpp:1655-1657` | H | D | H0 |

Checked by the audits with no finding: lock-order inversion in the HTTP client and in the runner; lost wakeup in `SseStreamChannel`; double completion of outbound promises in the router (an exclusive pop under the lock guards every path).

## Appendix B: policy patterns and baseline

The first measurement was taken by the plan author on 2026-12-06 over the 87 tracked files under `src/` at `f9ef667`. T0 fixed the expressions in `tools/checks/check_concurrency_policy.py` (comments, string literals and `#include` names are blanked before matching) and regenerated the numbers after the split of item 7. The baseline column holds the check's numbers: 303 enforced matches in 119 allow-list entries (`tools/checks/concurrency_allowlist.json`; by closing package: CLI 29, HSV 23, SRV 21, AUX 19, STD 11, RTR 8, HCL 8). Where the first measurement differed it is given in brackets.

| Pattern | Expression (sketch) | Baseline | Largest contributors | Target at M5 |
|---|---|---|---|---|
| Thread objects | `\bstd::thread\b` (not `::id`) | 29 [30] | `server_internal.hpp` 5, `client_lifetime.cpp` 4, `http_server_runtime.cpp` 4, `jwt_jwks_cache.cpp` 3 | only under `src/runtime/` |
| Detach | `\.detach\(\)` | 6 | `router.cpp` 2, `server.cpp` 2, `jwt_jwks_cache.cpp` 1, `client_lifetime.cpp` 1 | 0 (1 if DEV-1 is invoked) |
| Thread pools | `\bthread_pool\b` | 26 [33] | `router.cpp` 12, `streamable_http_runner.cpp` 7, `client.cpp` 4, `server.cpp` 3 | only under `src/runtime/` |
| Mutex types | `\bstd::(recursive_\|shared_\|timed_)?mutex\b` | 70 | `streamable_http_server_impl.hpp` 7, `jwt_jwks_cache.cpp` 6, `streamable_http_runner.cpp` 6, `tasks.cpp` 6 | each remaining one listed as a leaf with what it guards |
| Condition variables | `\bstd::condition_variable` | 7 | `tasks.cpp` 2 | `AsyncScope`, the task-input wait, and what AUX justifies |
| Thread-local state | `\bthread_local\b` | 6 [7] | `client_lifetime.cpp` 2 | 1 (`AsyncScope` frame chain) |
| Thread identity | `this_thread::get_id\(\)` | 13 | `subscription.cpp` 3, `sse_stream_channel.cpp` 3, `client_protocol_mode.cpp` 2 | 0 |
| Waiting on a future | `[Ff]uture…(get\|wait\|wait_for\|wait_until)\(` | 19 | `client_dispatch.cpp` 6, `server.cpp` 3 | only the public blocking wrappers and the legacy-handler adapter, each listed |
| Lock passed by reference | `std::unique_lock<std::mutex>\s*&` | 13 | `streamable_http_server_impl.hpp` 5 | 0 outside `src/auth/` pending AUX |
| Manual unlock | `\w*[lL]ock\w*\.unlock\(\)` | 19 | `client.cpp` 6, `streamable_http_server_post.cpp` 6 | 0 in `src/client/`, `src/jsonrpc/`, `src/transport/`, `src/server/` |
| `[this` capture | `\[\s*this\b` | 95 | `server_core_handlers.cpp` 20, `client_inbound_handlers.cpp` 9, `streamable_http_runner.cpp` 9, `http_server_runtime.cpp` 9 | only lambdas invoked before the enclosing call returns, each file listed |

`std::promise` (25 sites) is not banned: a promise set by a completion is the public edge of M3. The check reports it for information.

## Appendix C: public API changes

"0.2.5" means the symbol exists in a public header at tag `v0.2.5`. "0.3.0 only" means it appeared after that tag; 0.3.0 was withdrawn.

| Symbol | Since | Change | Package |
|---|---|---|---|
| `mcp::runtime::Runtime`, `RuntimeOptions` | new | added | RT |
| `runtime` field on `SessionOptions`, `ServerConfiguration`, `RouterOptions`, `HttpClientOptions`, `HttpServerOptions`, runner options | new | added; `StdioServerRunnerOptions::runtime` and `CombinedServerRunnerOptions::runtime` are not used | RT onwards |
| `jsonrpc::AsyncRequestHandler`, `jsonrpc::Responder` | new | added | RTR |
| `Router::sendRequest(…, callback)` | new | added | RTR |
| `Transport::asyncSend` with a default implementation | new | added | CLI |
| `stop(std::chrono::milliseconds) -> bool` | new | added on `Client` only, in M3 (D21); the server and the runners have no timed `stop()` | CLI |
| `HandlerConcurrency` option | new | added (D5); `SessionOptions` and `RouterOptions` in M3 (D21) | SRV, CLI |
| `reconnectDelay`, `sessionTerminationTimeout` | new | added | HCL |
| `HttpClientRuntime::asyncExecute(request, completion)` | new | added | HCL |
| `Router::sendRequestInline`, `failOutboundRequest`, `queueCallback`, `queueNotification`, `stopInboundRequests`, `waitForActiveCallbacks(timeout)` | new | added | CLI |
| `Session::handleInitializeResponse(response, onInitializedSent)` | new | added | CLI |
| `Server::registerAsyncRequestHandler()`, `Server::registerRequestHandler(method, AsyncRequestHandler)`, `TaskStore::onTaskTerminal()`, `TaskReceiver::handleTasksResultRequestAsync()` | new | added | SRV |
| `HttpServerRuntime::setFrameHoldingDeferrableRequestHandler()`, `setGuardedSecondPassHop()`, `effectiveRuntime()`; `StreamableHttpServer::setDeferrableRequestHandler()`, `setSessionDirectory()`; `SessionDirectory`, `SessionAdmission` | new | added | HSV |
| `JwksCacheOptions::runtime`, `LoopbackReceiverOptions::runtime` | new | added (N.2) | AUX |
| `CachingAccessTokenProvider::stop()`, `CachingAccessTokenProvider(options, std::chrono::milliseconds acquisitionWaitTimeout)` | new | added (N.2) | AUX |
| `StdioServerRunner::startAsync()` (returned a `std::thread`) | 0.2.5 | removed (D29 e); the application runs `run()` on its own thread and `stop()` makes it return | STD |
| `Server::applySharedThreadPools()` | 0.2.5 | deprecated no-op (`[[deprecated]]`), then removed (D7); still refuses exactly one pool with `std::invalid_argument` | SRV, REL |
| `Client::waitForDeferredDeletions()` | 0.3.0 only | removed | CLI |
| `Router::stopTimeoutWorker()`, `isCurrentThreadTimeoutWorker()`, `isCurrentThreadAnyTimeoutWorker()` | 0.3.0 only | removed | RTR |
| `Transport::closeStreams()`, `closeRequestStream()` | 0.3.0 only | removed; `stop()` ends the response streams, and the SDK's HTTP transport cancels a listen through a private interface. `StreamableHttpClient::closeLiveStreams()` and `closeRequestStream()` stay | CLI, HCL |
| `Router::applySharedPools()`, `RouterOptions::timeoutPool`, `completionPool` | 0.2.5 | deprecated no-op, then removed (D7) | RTR |
| Runner `sharedCompletionPool`, `sharedTimeoutPool` | 0.2.5 | deprecated no-op, then removed (D7) | HSV |
| `StreamableHttpClientOptions::serializeExecutorCalls` | 0.2.5 | kept; applies to user executors only (D9) | HCL |
| `StreamableHttpClientOptions::waitBeforeReconnect` | 0.2.5 | kept; runs on the blocking executor; `reconnectDelay` preferred | HCL |
| `HttpServerOptions::workerThreadCount` | 0.2.5 | kept; when greater than zero and no runtime is given, the runner creates a private runtime with that many I/O threads; 0 means `Runtime::shared()` instead of `hardware_concurrency` threads | HSV |
| `OAuthServerAuthorizationOptions::tokenVerificationExecutor` | 0.2.5 | kept; fixed in H0 | H0 |
| `mcp::detail::InboundLoop` (installed header) | 0.2.5 | removed | STD |
| `jsonrpc::RequestHandler` (returns `std::future<Response>`) | 0.2.5 | kept; adapted (DEV-2) | RTR |
| `Client::sendRequest`, `sendRequestAsync`, typed client methods; `Server::handleRequest`, `sendRequest` | 0.2.5 | kept, same signatures | all |

Contract changes without a signature change:

| Contract | Today | After |
|---|---|---|
| Where request handlers run | "router/I/O thread" (`handler_types.hpp:26-27`); in fact the transport's reading thread | handler executor |
| Whether request handlers of one session overlap | serial on stdio, concurrent on HTTP | concurrent by default, serial by option (D5) |
| Blocking on the peer inside a handler | deadlocks on stdio; holds an I/O worker on HTTP | supported |
| `Client::stop()` on an SDK-owned thread | `std::logic_error` on five thread roles | legal everywhere |
| Dropping the last `shared_ptr<Client>` inside a callback | deferred to a reaper thread | immediate |
| Threads owned by a client | 5 at construction, more on use | none |
| A `sendRequestAsync` callback that is pending at `Client::stop()` (Q12) | dropped without a call | called once with an error response before `stop()` returns |
| An `initialize` that ended without an answer from the server (Q9) | session stays initializing; later requests fail with the "only ping" lifecycle error | every later request fails at once with a `LifecycleError` naming the reason; a late answer is ignored |
| What `Session::negotiatedParameters()` and `negotiatedProtocolVersion()` refer to (G-15) | the session's one mutable value, written during `initialize` | an immutable value per negotiation, kept for the life of the session |
| Where HTTP server request handlers and token verification run | an I/O worker of `HttpServerRuntime` | the handler executor; continuations of a standalone runtime without a hop run on the connection strand |
| A second concurrent `stop()` of `StreamableHttpServerRunner` or `HttpServerRuntime` from outside its work | returned at once, without the guarantee (after N.8) | waits until the first `stop()` has ended the run; a `stop()` from inside the server's work returns at once while another is in progress (D29 b) |
| HTTP server `stop()` and a request whose handler answers later | answered `503` at once, the answer dropped | waited for, up to `deferredRequestTimeout`; from inside the answering handler `stop()` returns only when that timeout answers the request (D28, DEV-5) |
| `StdioServerRunner::stop()` | did not interrupt the read, nor end the server's work (G-28) | interrupts the read on POSIX (Windows: DEV-1) and cancels the server's tasks and outbound requests |
| The `202` of an HTTP notification | after the handler | after routing; the handler runs afterwards on the handler executor |
| A session id of an earlier run after a runner restart | JSON-RPC "Session not initialized" | `404` |
| `Runtime::shared()` during process exit | destroyed with a function-local holder; undefined behaviour afterwards | never destroyed; shut down by a `std::atexit` handler; returns the shut-down runtime (D29) |
| Stop delivery to a built-in auth exchange | needed a free I/O thread of the runtime | delivered inline on the stopping thread (D29) |

## Appendix D: T0 record (2026-12-06)

State of T0: see D.8 and D.10. Nothing here is acceptance: the branch is not pushed, so no CI record exists for any lane, and gate M0 is the owner's to declare after reading the reviewers' reports under `.mydocs/plans/concurrency-model/`.

The first version of this appendix (commit `ed1d518`) recorded what T0 claimed before review. The review contradicted it. This version records the corrected tests; D.8 says what was wrong and what was done.

### D.1 Commits (branch `feat/concurrency-model`, not pushed)

| Commit | Content |
|---|---|
| `6910516` | Item 7: `runtime.cpp` split into `http_client_runtime.cpp`, `http_server_runtime.cpp` and `runtime_internal.hpp`. Pure move: the line comparison finds no line added or lost; 106 of 106 tests pass before and after |
| `69bf20e` | Item 2: the policy check, its unit test and the allow-list; wired into `run_checks.py` and the lint job |
| `5a761cd` | Items 1 and 9 (tooling): scenario states `prefix` and `planned` in the gate script, lanes L8 and L9 in the evidence tools, `tools/extensions/run_isolated_scenarios.py` |
| `d3119df` | Items 1, 3, 4, 5: registry files `cm_*.json` and `gap_*.json`, 11 regression suites under `tests/concurrency/`, the teardown matrix, the benchmark, CMake options `MCP_SDK_CM_PREFIX_TESTS` and `MCP_SDK_BENCHMARKS` |
| `fb9d80f` | Corrections after the review (D.8): 4 scenarios deleted, 7 reworded, 2 turned into active controls, 3 active cases stopped from pinning a defect, the HTTP client matrix cells re-run without executor serialisation, three tooling gaps closed |
| `ed1d518` | The first version of this appendix and the reviewers' reports, unedited |
| `748933e` | The record after round 1 and the sweep; one matrix cell marked `intermittent` |
| the commit of this text | Corrections after round 2 and the clause sweep (D.8, D.10, D.11): two more tooling gaps closed; results and notes of 26 rows corrected in this appendix |

No file under `src/` or `include/` changed apart from the move of item 7.

Edits that section 14 reserves for the owner, made inside these commits and reported here for approval or reversal:

- `6910516` changes one comment line in `.github/workflows/ci.yml` (the file name `runtime.cpp` became `http_server_runtime.cpp`).
- The allow-list was generated after the split, so the entries of `runtime.cpp` appear under the two new file names (116 entries before the split, 119 after; 303 matches both times). No count was raised; the reviewer re-derived the totals from `8218cb1` and found them equal.

### D.2 How a pre-fix test is kept

- A scenario with `"state": "prefix"` asserts the behaviour the closing package delivers, and fails today. Its Catch2 case carries the tag `[cm-prefix]`. It is not part of any gating run: `ctest` runs it only when `MCP_SDK_CM_PREFIX_TESTS=ON`, under the label `cm_prefix`. The closing package removes the state and the tag in the commit that makes it pass.
- A scenario with no state is active: it passes today and gates on every lane. Active scenarios are controls of a prefix scenario or the refutation of a row.
- A scenario with `"state": "planned"` reserves an id for a test that a later package writes (all CM rows except CM-06 to CM-08).
- `run_isolated_scenarios.py` runs one case per process with a timeout and records `pass`, `fail` or `crash` per scenario, so a hang or a crash in one case does not hide the others. With `--verify` it exits 1 when an active scenario fails or a prefix scenario passes.
- A matrix cell has the status `pass`, `prefix`, `na` (with the reason) or `unimplemented`. A prefix cell may be marked `sanitizer` (only that sanitizer shows the defect) or `intermittent` (today's code decides the result by timing; such a cell is kept out of the gating run even when it passes most of the time, and its text says how often it failed, including "0 of N").
- **Grounding rule (added after the review).** Every assertion that fails today must rest on one of: memory safety; no hang while a test-held gate is closed; a documented public contract; a rule of section 6 or an invariant of section 7; the MCP specification. A case that fails only because it demands something else is not evidence of a defect. Where only an owner decision could ground a case, the case is listed in D.9 and its row is "open" in D.4.

### D.3 Records

Taken on `ed1d518` with a clean tree: macOS 27.0.1 arm64 (Apple M3 Max, 16 cores), AppleClang 21, Release, plus an AddressSanitizer build and a ThreadSanitizer build. The Linux rows come from the same commit in an `ubuntu:24.04` container on that machine (arm64, GCC 14.2, Release, no sanitizer build). The files are saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-ed1d518/`; the records of the first pass are in `evidence-d3119df/`.

| Record | Result |
|---|---|
| Full suite at `f9ef667` (before T0) | 106 of 106 pass, 167 s |
| Full suite at `fb9d80f`, without the `cm_prefix` and `benchmark` labels | 118 of 118 pass, 119 s |
| Label `concurrency` under ASan, under TSan, and in the auth-off build | 18 of 18, 18 of 18, 16 of 16 pass |
| `run_checks.py` | 7 of 7 checks pass |
| Tooling unit tests (after the round 2 changes) | gate script 70, policy check 41, evidence writer 32, collector 10, isolated runner 34: all pass |
| Registry scenarios, lane L1, one process each | 156 run: the 25 active pass; of the 131 prefix, 116 fail and 15 crash |
| Registry scenarios, lane L6 | 5 prefix: 1 crashes under ASan (GAP-P-302), 4 abort under TSan (GAP-N-402, GAP-N-403, GAP-N-951, GAP-P-013) |
| Teardown matrix, plain build | 556 cells run: 168 pass, 225 fail, 100 time out, 63 crash; no cell contradicts its table entry |
| Teardown matrix, ASan build | 556 cells: 173 pass, 207 fail, 101 time out, 75 crash; one contradiction: `client-http-stateless/legacy-handler-future-pending/external-thread/drop`, marked `sanitizer: address`, passed. It crashed in 33 of 35 single runs afterwards and is now also marked `intermittent` |
| Teardown matrix, TSan build | 556 cells: 192 pass, 202 fail, 105 time out, 57 crash; no contradiction |
| Gating matrix case (the 109 `pass` cells in one process) | passes in the plain, ASan and TSan builds |
| Planted violations | The policy check exits 1 on an added `std::thread`, on an allow-list entry raised without a code change, and on a raised entry compared with `--against`. The gate script exits 1 on a registry file with an unknown state, a scenario with no test case, and an unknown row. The reviewer planted his own; what both checks missed is in D.8 |
| Linux, GCC 14: build of the 12 test executables and the benchmark | no warning, no error |
| Linux, GCC 14: active cases of the 12 executables, including the gating matrix case | all pass |
| Linux, GCC 14: registry scenarios, lane L1, one process each | 156 run: the 25 active pass; of the 131 prefix, 114 fail, 13 crash, 1 times out and 3 pass |
| Linux, GCC 14: teardown matrix, plain build | 556 cells: 183 pass, 218 fail, 102 time out, 53 crash; no contradiction |

The three prefix scenarios that pass on Linux without a sanitizer are GAP-N-103 (G-18), GAP-P-110 (G-75) and GAP-P-806 (G-71). The first two are uses of freed memory that crash on macOS and have no visible effect with glibc; the third depends on the order of destruction at process exit. No sanitizer build was run on Linux, so for these rows the proof "fails before the fix" on Linux needs lane L6. GAP-N-103 also passes under TSan on macOS.

The matrix has 1386 cells: 109 `pass`, 447 `prefix` (88 of them marked `intermittent`, 15 marked `sanitizer`), 830 `na`, none `unimplemented`.

| Object | pass | prefix | na |
|---|---|---|---|
| router | 29 | 11 | 158 |
| client over stdio | 20 | 66 | 112 |
| client over HTTP, stateless | 16 | 62 | 120 |
| client over HTTP, legacy | 16 | 82 | 100 |
| server over stdio | 24 | 60 | 114 |
| runner, stateful | 0 | 98 | 100 |
| runner, stateless | 4 | 68 | 126 |

The matrix runs on real threads against today's public API. The stepwise replay on the manual runtime (section 9.2) needs `Runtime::manual()` and starts with RT. The HTTP client objects reach their peer through a user `RequestExecutor` with `serializeExecutorCalls` off, because decision D9 keeps serialisation for a user executor; G-03 is therefore shown by registry scenarios against a real peer, not by matrix cells.

Note (2026-12-12, client UAF fix): the client matrix's `drop` cells no longer imply cancellation.
Under safe ownership a client send thread holds a shared reference, so releasing the last handle
during an in-flight send does not destroy the client; those cells assert safety (no crash, no leak,
teardown within bound) rather than effect (a)/(c). Cancellation and callback-stop come from
`stop`/destroy, not from a pure drop.

Prefix cells by every row their reason names. A cell can name several rows, so the lines overlap: the 116 cells of CM-08 include the 38 of G-77 and the 4 of G-75. "Never failed" cells are marked `intermittent` because reading the code shows the same race as in a sibling cell; they are not observations.

| Row | Cells | Failed in at least one run | Never failed |
|---|---|---|---|
| G-02 | 10 | 10 | 0 |
| G-04 | 20 | 20 | 0 |
| G-13 | 110 | 109 | 1 |
| G-28 | 12 | 12 | 0 |
| G-33 | 23 | 23 | 0 |
| G-60 | 2 | 2 | 0 |
| G-74 | 40 | 40 (each stop takes 0 or 2000 ms) | 0 |
| G-75 | 4 | 4 (ASan) | 0 |
| G-77 | 38 | 38 (4 of them only under ASan) | 0 |
| G-78 | 4 | 1 (3 of 20 runs) | 3 |
| G-79 | 14 | 14 | 0 |
| G-80 | 26 | 26 | 0 |
| G-81 | 11 | 5 | 6 |
| G-82 | 37 | 21 | 16 |
| CM-06: a stop that does not complete every future (G-33, G-78) | 9 | 6 | 3 |
| CM-07: `Client::stop()` throws `std::logic_error` on a client-owned thread | 58 | 58 | 0 |
| CM-08: a drop on one of the object's own threads (deferred to the reaper for a client; a use of the destroyed object for a router or a stdio runner) | 116 | 112 | 4 |

Benchmark baseline (`mcp_sdk_bench_roundtrip`, full run on `d3119df`, Release, loopback, one machine that was also used for other work; the product code has not changed since; row CM-17 compares against a record from a fixed runner, which does not exist yet):

| Transport | Method | Concurrent | Requests per second | p50 ms | p99 ms |
|---|---|---|---|---|---|
| stdio | `ping` | 1 | 30909 | 0.031 | 0.058 |
| stdio | `ping` | 64 | 47185 | 1.277 | 1.949 |
| stdio | `tools/call` | 1 | 22447 | 0.042 | 0.073 |
| stdio | `tools/call` | 64 | 37064 | 1.696 | 2.135 |
| HTTP | `ping` | 1 | 5520 | 0.178 | 0.294 |
| HTTP | `ping` | 64 | 5780 | 10.979 | 22.198 |
| HTTP | `tools/call` | 1 | 5452 | 0.181 | 0.236 |
| HTTP | `tools/call` | 64 | 5645 | 11.330 | 13.970 |

- HTTP does not scale with concurrency: the p50 at 64 is 64 times the p50 at 1. `Client::connectHttp` never clears `serializeExecutorCalls`, so every exchange takes one mutex (G-03).
- Each HTTP request opens a new TCP connection (keep-alive is off). On macOS a full run exhausts the ephemeral ports, so the tool waits 31 s between HTTP scenarios.
- Threads: an idle unconnected client owns 5; a started idle HTTP runner 22; an initialized HTTP client 6 more; an initialized stdio client 7 more. After everything is stopped and destroyed the count is back at 1.
- Stopping the HTTP runner takes 2.0 s (G-74); the clients stop in 12 ms and 1 ms.

### D.4 Result per gap row

"Confirmed" means a test that asserts grounded behaviour (D.2) fails on today's code for the reason the row gives. "Open" means the only failing test demands a contract that nobody has decided; the question is in D.9 and the row is not a defect until it is answered. Scenario ids are `GAP-` ids; (a) marks an active scenario that passes today, (s) one that shows the defect only under a sanitizer (lane L6). Rows shown only by matrix cells have no registry scenario yet; the closing package adds one.

| Row | Result | Scenarios | Correction or limit |
|---|---|---|---|
| G-01 | confirmed | N-301, P-301, P-302 (s) | A dropped task hangs `handleRequest`; a task run late writes to the freed stack of the requesting thread. The closure also captures the verification request and the options by reference, so the fix must copy the request and hold the verifier, not only own the task |
| G-02 | confirmed | P-501 | `stop()` stays in the I/O-thread join |
| G-03 | confirmed in part | P-201, P-202, P-204, P-205; P-203, P-206, P-207, P-208 (a) | The held exchange holds back three things, each with a control that passes with serialisation off: the cancel after a timeout (P-202), an unrelated second request (P-204), a POST behind a held GET (P-205). Not exercised: a GET poll or a reply POST behind a long POST, which is the cycle with a server-to-client request. P-201 fails because the send is synchronous on the caller, not because of the mutex (from reading). That the DELETE sent by `stop()` waits as well is refuted: `stop()` closes the streams first, which ends the held exchange (P-206, P-211) |
| G-04 | confirmed | P-401, P-402, P-403, P-411 | |
| G-05 | confirmed in part | P-101, P-102 | Shown with eight pending legacy handler futures, twice the four workers, on one router and across two routers that share one injected pool. Not exercised: that four are enough, and an asynchronous modern request holding two workers |
| G-06 | confirmed in part | P-502, P-503; N-501, P-504 (a) | Idle expiry and eviction of a session with a request in flight: confirmed. A DELETE during a request in flight: refuted on the Streamable HTTP JSON path (N-501 now requires that the late notification was really sent) |
| G-07 | suspected (unreached) | P-505 (a) | An overlap before either initialize commits is handled by the over-capacity rollback; the described window could not be forced |
| G-08 | confirmed | N-502, P-506 | |
| G-09 | confirmed, platform-dependent | P-220 | With libc++ the reporter is lost only when its closure is larger than the small-object buffer. The case also fails on Linux with libstdc++ |
| G-10 | confirmed in part | P-215, P-216; P-218 (a) | Within one run the listen loop is not restarted after an exception or a 404. After `stop()` and `start()` it does restart. Staying off after a 405 is what the specification implies and is not a defect (Q1). The reviewer showed with a scratch test that the loop is also not restarted after `closeStreams()`; no registry scenario covers that |
| G-11 | confirmed in part | N-401, P-406, P-407 | Three ways to `std::terminate` or a failed second join: a second `start()` after the body ended and before a join (P-406), a body that destroys its own loop (P-407), two concurrent joins (N-401; it hangs on Linux). Not exercised: two concurrent `start()` calls |
| G-12 | confirmed in part | P-210; P-206, P-211 (a) | A peer that holds the session DELETE holds `stop()`: confirmed for the default `requestTimeout` of 0, which the options document as waiting for the server; with a timeout set, that timeout bounds the DELETE. The bound the case demands is the `sessionTerminationTimeout` of section 6.8. Joining the listen thread is bounded while it is in an SDK read; it is unbounded only while user code runs on it |
| G-13 | confirmed in part | P-309, P-310, P-311, P-312 | Confirmed: `stop()` on an I/O thread, the moved-from destructor, move-assignment. Unreached: the stop guard of the accept chain, a throw while workers are spawned, a restart after `run()` ended by itself |
| G-14 | confirmed | P-507, P-508 | Segmentation fault |
| G-15 | confirmed in part (ThreadSanitizer) | N-402 (s), N-403 (s) | Shown for the accessor that returns a reference, `negotiatedParameters()`; passes without a sanitizer. The `string_view` accessor and its reader in `server.cpp` are not exercised |
| G-16 | confirmed | N-101 | |
| G-17 | confirmed | N-102 | The throw also comes from creating the reactor's descriptors |
| G-18 | confirmed in part | N-103 | The use after free at `router.cpp:1096` needs no race (kind D); the case passes on Linux and under TSan, where the freed memory is not noticed. The clause "a request armed before `stopTimeoutWorker()` loses its timeout" is what `router.hpp:163-166` documents, not a defect |
| G-19 | suspected (unreached) | N-105 (planned, no test) | Every user call inside the window runs under the router mutex, so the interleaving cannot be forced; it needs a stress loop |
| G-20 | open (Q2) | N-104 | The pool is destroyed on its own worker only after the test dropped the caller's references, which `router_options.hpp:26-30` forbids |
| G-21 | confirmed | P-410 | Found by an allocation-failure sweep |
| G-22 | confirmed | P-408 | At receiver level; the stall of `Server::stop()` was not tested |
| G-23 | open (Q9) | P-409 | The session is stuck after a timed-out initialize: observed. Whether a second initialize must then work, as the case demands, is undecided |
| G-24 | confirmed | P-509, P-510, P-511 | |
| G-25 | confirmed in part | N-503 | Shown for a message the stateless server sends outside any request. It rests on section 6.8 only; single-client mode documents no isolation. The single server's messages are not exercised |
| G-26 | confirmed in part | N-301, P-303, P-304, P-305 | Three self-deadlocks (scope resolver, synchronous verifier, stream-opened handler). The fourth, an availability callback that calls `close()`, breaks the documented rule that such a callback only posts or notifies; not a defect |
| G-27 | confirmed in part | N-302, P-308; P-307 (a) | A throwing stream-opened handler skips the not-opened report (P-308) and leaves the transport's stream record behind (N-302). The 409 return is not exercised (P-307 only guards the open stream), and the leak of the runner's registry and activation entries is inferred: no scenario runs the runner. Design note for HSV: the not-opened report for a 409 carries the id of the stream that is still open; the fix needs a report that cannot cancel that stream |
| G-28 | confirmed | P-404, P-405 | POSIX only |
| G-29 | confirmed | N-201, P-225 | |
| G-30 | confirmed in part | P-105 | Shown for the outbound set under the 2026-07-28 revision only: an answered id is refused on reuse, although that revision forbids only ids still in flight. Under the legacy revisions, keeping every id for the session is what the specification asks. No growth is measured; the other two sets cannot be observed through the public API |
| G-31 | confirmed in part | N-601, P-601, N-602, N-604 to N-608; N-603, P-602 to P-606 (a) | Of the five statements the row names, three are stale (`SessionOptions::threading`; the runner's completion workers; the comment in `verifyBlocking`) and two are not: the lock-order paragraph of `router.hpp` is a rule the code never breaks (N-603 guards it), and the exception boundaries on pool work exist, written inline (`threadPoolWork` is dead code). T0 added two stale statements the row did not name: `Client::stop()` as thread-safe from any thread (N-606, N-607) and handlers on "the router/I/O thread" (N-608) |
| G-32 | open (Q3) | P-230, P-231 | Both cases contradict documented behaviour: replacing the availability callback and `clearHook` wait for an invocation in progress on another thread |
| G-33 | confirmed | P-103 | |
| G-34 | refuted as written | N-303 (a), N-304 (a) | Dropping the resume function or running a kept verification task on a foreign thread after `stop()` and destruction passes in the plain, ASan and TSan builds |
| G-35 | confirmed | P-801 | The handler never runs; the router's cancel mark cannot be observed from outside |
| G-36 | confirmed | N-701, P-701 | |
| G-37 | confirmed in part | N-702, P-702 | A cancel whose send fails skips the router abort and the end report (P-702); the timeout path leaves the router entry behind (N-702). That every later cancel returns early is from reading: no scenario cancels twice |
| G-38 | confirmed in part | P-802 | Shown for a pending outbound request. A task whose cancellation waits behind the blocked write is not exercised |
| G-39 | confirmed | N-801, N-802, P-803 | |
| G-40 | confirmed | N-803, N-804 | |
| G-41 | open (Q4) | N-703, N-704; N-705 (a) | `cancel()` and unregistering return while the handler still runs: observed. No contract says they wait. An acknowledgment that arrives after the cancel is handled correctly |
| G-42 | confirmed | P-804, P-805 | |
| G-43 | open (Q5) | N-706, P-706 | Dropping the last handle does not cancel: observed. No contract says it should |
| G-44 | confirmed | N-707, N-805 | The registry comment lost the start of a sentence in its middle (`subscription_registry.hpp:43`); it does not end in a fragment, as the row says |
| G-45 | open (Q6) | N-708; P-708 (a) | No overall deadline for a round: observed. No contract asks for one. `stop()` does end a round |
| G-46 | confirmed in part (ThreadSanitizer) | N-951 (s) | Data races between the destructor and a callback that has already answered; passes without a sanitizer. A callback still in flight at destruction is not exercised |
| G-47 | confirmed | P-901 to P-904, N-903 | |
| G-48 | confirmed in part | P-906; P-905, P-907 open (Q10) | A lookup waits past `fetchTimeout` while the refresh executor keeps the retrieval unrun (P-906), against the "at most `fetchTimeout`" of `jwks_cache_options.hpp:54-55`. P-905 gets an unbounded wait only with a custom fetcher that ignores the timeout it is given, which `jwks_cache.hpp:74-75` makes the fetcher's duty. P-907 demands a second retrieval against the documented single flight. That waiters accumulate, cannot be cancelled and keep an HTTP completion alive is from reading |
| G-49 | confirmed | P-908 | `std::terminate` on macOS, where the join reports a deadlock; on Linux the two threads deadlock and the case is abandoned |
| G-50 | open (Q14) | N-901 | The pool is destroyed on its own worker after the test dropped every other reference; `jwks_cache_options.hpp:56-59` documents exactly that outcome. Nothing crashed |
| G-51 | confirmed in part | P-910; P-909 open (Q11) | A lookup that waits without limit on its own executor: confirmed. P-909 demands admission when both executors share one thread; today's refusal after `fetchTimeout` is the documented result |
| G-52 | confirmed in part | P-953, P-954, P-955 | A leader that re-enters its provider, and the DELETE sent by `stop()` waiting on the token and on the discovery single flight: confirmed. The stuck acquisition runs outside the transport under test, so the cases bound only the SDK's own wait. That the router's cancel send also waits is from reading |
| G-53 | confirmed in part | P-956 | Shown for the built-in token executor; the built-in discovery fetcher is not exercised. The session DELETE is first sent without a token |
| G-54 | suspected (no test possible) | none | A test cannot stall the system resolver. The first-pass case stalled the caller's own resolver hook and was deleted |
| G-55 | confirmed | N-952, P-951, P-952 | The restart case is a use after free; the two-waiter case crashes with libc++ |
| G-56 | confirmed | N-902, N-903, P-906 | The sentence in `jwks_cache.hpp:20-23` is incomplete rather than false. What P-906 contradicts is the "at most `fetchTimeout`" promise of the header and the options, not the source comment the row cites, which only leaves out an executor that keeps the task |
| G-57 | open (Q13) | N-953 | Two concurrent registrations leave one caller with a client the store does not hold: observed. No document says the callers must agree; section 8.11 only proposes it |
| G-58 | confirmed | P-001, P-002 | |
| G-59 | confirmed | P-003, P-004, P-005 | |
| G-60 | confirmed | P-710 | Through `stop()` not returning |
| G-61 | confirmed | P-006 | The process is killed by SIGPIPE. Forced with a child that closed its stdin |
| G-62 | confirmed in part | N-001, P-007; P-008 (a) | Move-assignment and a client restart terminate the process. A child reaped by the host is not a trigger |
| G-63 | confirmed | N-002 | |
| G-64 | confirmed in part | N-003 | After `attach()` returned, the stale sender still writes to the caller's stream. `run()` is not exercised; its sender writes to `std::cout`. The case with a destroyed stream was not run |
| G-65 | confirmed | P-009 | |
| G-66 | suspected (unreached) | none | The restart half cannot be reached through the public API. What remains is an unsynchronised `subprocess_` during `start()`, from reading only |
| G-67 | confirmed in part | N-004, N-005 | Stale for `isRunning()` and `exitCode()` (shown without concurrency: one writes what the other reads, unlocked by reading) and for `attach()` beside the router's sender (N-005). `capturedStderr()` and `valid()` are thread-safe as documented; `routeIncomingLine()` and `spawnSubprocess()` are not exercised. Add `include/mcp/server/simple_server.hpp:30-31` ("safe for dual-transport runners"), which P-013 contradicts. STD decides whether the code or the sentence changes |
| G-68 | open (Q7) | P-010 | 16 MiB of stderr adds about 37 MB of resident memory: observed. No contract sets a bound |
| G-69 | confirmed in part | P-713; N-712, P-712 open (Q12) | The callback is lost when the response fails: confirmed, but not silently, because the failure goes to the error reporter. What happens to a pending callback on `stop()` is undecided; the clause about a task that cannot be posted was not reached |
| G-70 | confirmed | N-711 | That the wait can be permanent is inferred |
| G-71 | confirmed | P-806 | A task worker fails with "mutex lock failed" during exit, with libc++ on macOS; passes on Linux |
| G-72 | confirmed in part | P-012, P-013 (s); P-011 open (Q8) | Destruction under a running stdio loop, and concurrent factory calls (ThreadSanitizer only): confirmed. Whether a failed `start()` must stop HTTP again is undecided |
| G-73 | confirmed | P-014 | With a result string that is not UTF-8 |
| G-74 | confirmed | P-313, P-314; P-315 (a) | A race that goes wrong in most cycles: about 2.0 s per stop (the cases use a 1.5 s bound). With a live connection the stop takes 0 ms. Under TSan it goes wrong less often |
| G-75 | confirmed | P-110 | Crashes in the plain build on macOS; use after free under ASan in the matrix cells; no visible effect on Linux without a sanitizer |
| G-76 | confirmed | P-316; P-317 (a) | 5 of 5 runs with one worker; the same case passes with two. The cause is inferred |
| G-77 | confirmed (matrix) | 38 cells | The row says "on another thread"; 18 of the cells drop the runner on the read thread itself, where the loop uses the destroyed runner after the callback returns |
| G-78 | observed, intermittent (matrix) | 4 cells | Failed 3 of 20 runs in one cell; the other three never failed. The mechanism is from reading the code |
| G-79 | confirmed (matrix) | 14 cells | |
| G-80 | confirmed (matrix) | 26 cells | Only for a provider that does not override `accessTokenWithContext()`; the SDK's own providers override it |
| G-81 | observed, intermittent (matrix) | 11 cells | 5 cells failed in some runs, 6 never. The mechanism is inferred |
| G-82 | confirmed (matrix) | 37 cells | A use after free is the recorded result of 8 cells: 7 crash under ASan and one in the plain build. In 13 further cells it showed in some extra runs while the recorded failure is the deferred drop of CM-08 or G-80. 16 never failed. The freed client is not always reached through the inbound lambda the row names: in one cell it is read by the thread's own `start()` frame |

Totals: 40 rows confirmed (four of them, G-77, G-79, G-80 and G-82, only by matrix cells); 26 confirmed in part, with the refuted, undecided or unexercised clause named; 2 observed intermittently by matrix cells (G-78, G-81); 9 open until an owner decision (G-20, G-23, G-32, G-41, G-43, G-45, G-50, G-57, G-68); 4 suspected (G-07, G-19, G-54, G-66); 1 refuted as written (G-34).

### D.5 Other deliverables

- Item 6: three audit reports (`auth-helpers.md`, `mrtr-subscriptions.md`, `stdio-ext-residue.md`) in `.docs/requirements/concurrency-audit-2026-12-06/`, uncommitted like the first three. They added rows G-35 to G-73 and the scope of AUX (section 8.11).
- Item 8: `.mydocs/plans/concurrency-model/removed-test-map.md` lists the tests bound to an API or behaviour this plan removes or changes: 42 rows (12 for removed APIs, 4 for APIs that become no-ops, 26 for changed contracts), 24 more that depend on HCL removing two `StreamableHttpClient` methods, the registry scenarios that retire, and (group D, added after the review) the active scenarios of T0 itself that a later package retires. Each row has its action and the CM scenario that replaces it.
- Item 9: `.mydocs/plans/concurrency-model/lane-check-2026-12-06.md`. Lanes L1 to L6 have jobs that write evidence records. Blockers: L7 writes no evidence record; L8 and L9 have no job, and L9 has no fixed runner; no record exists for any commit of this branch.
- The matrix lives in `tests/concurrency/teardown_matrix/` (three cell tables, one source per side, `run_cells.py`, a README), not in the single file that item 3 named.
- The baseline of item 4 was recorded on `d3119df`, not on `f9ef667`; the product code of the two differs only by the move of item 7.

### D.6 Not done, not verified

- No push and no CI run. Every result above is from one machine: macOS natively, Linux in a container.
- The lint job's new comparison of the allow-list with the default branch was run only as a local simulation in a sandbox clone (no allow-list on the default branch: skipped; equal: passes; a raised entry with matching code: fails). It has not run on the CI host. It stays skipped until the default branch has an allow-list, that is until this branch is first merged. `approved_by` is free text: it makes a raise visible in review and cannot prove who approved it.
- Windows: nothing was compiled or run. The subprocess cases of the regression suites are POSIX only (`/bin/sh`): on Windows a prefix case of that kind is skipped and an active one passes without testing anything.
- No sanitizer build on Linux.
- The manual-runtime replay of the matrix, lane L8 (soak) and lane L9 on a fixed runner do not exist yet.
- `src/ext/` and `src/mrtr/` were audited by reading; of their rows only those listed in D.4 have tests.
- The suspected rows have no failing test, and the unreached clauses of the rows confirmed in part have none either. They are not grounds for a fix until a test shows them.
- Known weak points the sweep named and nobody resolved: GAP-N-302 (no document says a refused stream record is freed when an exception escapes); GAP-P-305 and GAP-P-302 (immediate checks that would race if HSV posts the stream-opened handler, or stops calling the verifier for a request that is already answered); GAP-P-006 (requires a synchronous throw on a stdio write failure); GAP-P-805 (requires `activate()` to return `true` from the delegate thread); GAP-N-002 (a slow machine can let this prefix case pass by mistake); GAP-N-902 (a header reworded without the exact phrase would pass).

### D.7 Proposals for the owner (nothing here is adopted)

1. H0 as written (section 8.4) stands for G-01, G-02, G-09, G-11, G-14, G-16, G-17, G-21 and G-31, with the wider G-01 fix of D.4. For G-13 only the null check after a move has a failing test; the stop guard of the accept chain and the join on a throw have none.
2. Rows found in T0 that are small, need no new primitive and already have a grounded failing test could join H0: G-18 (timer use after free), G-61 (SIGPIPE), G-62 (terminate on move-assignment and restart), G-65 (oversize line), G-73 (reply lost), G-74 (2 s stop), G-75 (router use after free), G-76 (concurrency hint).
3. L9 needs a fixed runner before CM-17 can gate.
4. The questions of D.9.

### D.8 Review of T0 and what it changed

Section 13 asks for an independent spot-check at every gate and says that one mismatch reopens the affected rows and demotes every unsampled row of the package to partial.

**Round 1** (`.mydocs/plans/concurrency-model/m0-spot-check.md`, unedited). The reviewer sampled 12 rows, ran each test, tried one unlisted variation per row and planted his own violations. Verdict: MISMATCH.

| Finding | What was done |
|---|---|
| G-82 and G-81: this appendix gave fewer cells than the tables hold and called G-82 intermittent although some cells fail every run | The counts in D.3 are now computed from the tables; G-82 is "confirmed (matrix)" |
| GAP-P-217 demanded a new listen GET after a restart although the server had answered 405 | Deleted. Q1 keeps the question |
| The active GAP-N-304 asserted, as correct, that a kept verification task still calls the verifier after `stop()`, which is G-79 | The two assertions were removed |
| GAP-N-501 never checked that the late notification was sent | It now requires it; the case still passes |
| Policy check: `std::jthread`, `boost::thread`, `std::async` and `pthread_create` were not counted | Counted as thread creation now; no site exists today, so no entry was added |
| Policy check: a raised entry passes the gating run when the matching code comes with it | The lint job now compares the allow-list with the default branch (`--against`); see D.6 for what was verified |
| Policy check: the docstring claimed `->detach()` is matched | The docstring now says it is not, and why. A thread type hidden behind an alias in a public header is still missed (DEV-3) |
| Gate script: on lane L6 a wrong case title passed | The title is compared on every lane whose tag is on a Catch2 case |
| Gate script: a prefix scenario promoted to active with its tag removed, while the case still fails, passes the static check | Unchanged: only the evidence gate (`--evidence`, job `evidence:collect`) can see that |

**Grounding sweep** (`m0-grounding-sweep.md`, four reports, unedited). Because round 1 found a prefix case that demanded unpromised behaviour and an active case that pinned a defect, four reviewers then read every registry scenario (162) and the matrix for those two classes and for bounds that a slow machine could decide. They flagged 32 scenarios and 56 matrix cells.

| Group | Scenarios or cells | What was done |
|---|---|---|
| Contradicts a documented contract, or demands what nothing asks for; no decision could rescue it | GAP-P-104, GAP-P-306, GAP-P-957 | Deleted |
| Fixable by asserting only what is grounded | GAP-P-312, GAP-P-710, GAP-N-902, GAP-N-903, GAP-P-954, GAP-P-955, GAP-N-953 | Reworded; each still fails today for its row |
| Grounded part passes today | GAP-P-307, GAP-N-603 | Now active controls |
| Active case pinned a detail that a fix of another row changes | GAP-P-603 | The assertion on the report's component name was removed |
| Active cases that observe a contract the plan changes | GAP-P-604, GAP-P-605, GAP-P-606 | Kept; listed in group D of `removed-test-map.md` with the package that rewrites them |
| Bound that a loaded runner could miss | GAP-P-313, GAP-P-314, GAP-P-315 | 1.5 s instead of 500 ms |
| Needs an owner decision | GAP-N-104, GAP-P-230, GAP-P-231, GAP-N-703, GAP-N-704, GAP-P-706, GAP-N-706, GAP-N-708, GAP-P-010, GAP-P-011, GAP-P-409, GAP-P-907, GAP-P-909, GAP-P-712, GAP-N-712 | Untouched; their rows are "open" in D.4; questions in D.9 |
| Matrix: 50 HTTP client cells named G-03, but the plan keeps serialisation for the user executor these objects use | | The objects now run with `serializeExecutorCalls` off. All 50 were re-run (5 plain, 3 ASan, 3 TSan each): 7 pass, 12 never failed but share a race with a sibling (`intermittent`, "0 of 71"), 31 fail for CM-07 or CM-08 |
| Matrix: 4 cells named G-82 while the plain build shows the deferred drop of CM-08 | | Reasons corrected |
| Matrix: 2 `server-stdio` pass cells pass only because G-04 parks the read loop | | Kept as pass, with the reason in the table and in group D of `removed-test-map.md` |

Scenario counts: first pass 137 prefix and 23 active on lane L1; now 131 and 25.

**Lesson, made a rule.** The test authors applied the target model to interfaces whose documentation promises something else, and nobody checked each failing assertion against a promise. D.2 now carries the grounding rule; a package that adds a prefix scenario names its grounding in the test.

**Round 2** (`m0-spot-check-round2.md`, unedited), on `748933e`: ten rows that round 1 had not sampled and one matrix cell. Verdict: MISMATCH, three findings.

| Finding | What was done |
|---|---|
| GAP-N-953 (G-57), reworded after the sweep to "no caller uses a client the store does not hold", still rests on no document, rule or specification text | G-57 is now "open"; question Q13 |
| The cell counts of CM-08 in D.3 did not match the tables (61 instead of 116; the count had left out every cell that also names a gap row), and CM-06 had no line | The table in D.3 now counts every row a reason names |
| G-03 was "confirmed" although its own active scenarios GAP-P-206 and GAP-P-211 refute the clause about the DELETE sent by `stop()` | G-03 is "confirmed in part" |
| G-12: the case fails only with the default `requestTimeout` of 0 | Noted in D.4 |
| G-23: the case that Q9 recommends already passes today | Noted in Q9 |
| G-20: the case breaks a documented precondition, and D.8 deleted other cases of that kind | Kept as "open": the cases deleted outright were those no decision could rescue; this one, GAP-P-230 and GAP-P-231 stand if the owner changes the contract. Q2 and Q3 recommend deleting them |
| Policy check: `boost::thread_group`, an unqualified `async(` and the Windows calls `CreateThread` and `_beginthreadex` were not counted | Counted now; no site exists today |
| Gate script: a lane L6 scenario bound to no case, to two cases, with a wrong CTest name or without a `case` key passed | Lane L6 is now checked like L1 and L2 |
| The lint job's comparison does nothing until the default branch has an allow-list, and a self-written `approved_by` passes it | Unchanged; recorded in D.6 |

The reviewer confirmed the numbers of D.3 against the record files and the tables, except for the CM lines above, and confirmed that switching `serializeExecutorCalls` off for the HTTP client matrix objects follows decision D9.

### D.9 Questions for the owner

Each question holds scenarios that stay prefix until it is answered. "Recommendation" is the implementer's; "then" says what happens to the scenarios under it.

| # | Question | Row | Scenarios | Recommendation, and then |
|---|---|---|---|---|
| Q1 | After a 405 on the listen GET, should a restart of the transport try the GET again? | G-10 | none (GAP-P-217 deleted) | No: a 405 means the server offers no stream. Nothing to do |
| Q2 | May a router hold the last reference to an injected timeout pool? | G-20 | GAP-N-104 | No: the header says the caller owns the pool, and D7 turns the field into a no-op. Delete the case; G-20 is not a defect |
| Q3 | Should replacing the availability callback of an SSE stream, and `RequestCancellation::clearHook`, stop waiting for an invocation in progress on another thread? | G-32 | GAP-P-230, GAP-P-231 | No: the wait is documented and matches D8. Delete both. What remains of G-32 is replacing the thread-identity check, with no change in behaviour |
| Q4 | Must `ClientSubscription::cancel()` and `unregisterSubscriptionHandler` wait for a handler call that is running? | G-41 | GAP-N-703, GAP-N-704 | No: only `Client::stop()` gives that guarantee. Delete both and say so in the header |
| Q5 | Does dropping the last `ClientSubscription` cancel the subscription? | G-43 | GAP-P-706, GAP-N-706 | No: the handle exposes cancellation, and discarding it is valid use today. Delete both and say so in the header. (Yes would add the handle to section 6.5 and Appendix C.) |
| Q6 | Does a multi-round-trip request get one deadline for the whole round, including the time of the user's input fetcher? | G-45 | GAP-N-708 | No new option in this plan: each attempt has its timeout, and `stop()` ends a round. Delete the case |
| Q7 | What happens to the stderr of a stdio child: discard, forward, or keep a bounded tail? | G-68 | GAP-P-010 | Keep a bounded tail; one line in the STD scope. The case then stands |
| Q8 | Must a `CombinedServerRunner::start()` that fails stop the HTTP half again? | G-72 | GAP-P-011 | Yes; one line in the STD acceptance. The case then stands |
| Q9 | After an initialize that timed out: may the same client send a second initialize, or is the session failed for good? | G-23 | GAP-P-409 | Failed for good, with a clear error on every later request (the specification forbids cancelling initialize, so the first one may still be processed). Reword the case to "not stuck: later requests fail at once with that error, `stop()` returns". The reviewer showed that this already holds today apart from the wording of the error, so with this answer G-23 becomes a wording fix |
| Q10 | Must the JWKS cache bound a lookup by `fetchTimeout` itself, also when a custom fetcher ignores the timeout it is given? And may a lookup start a second retrieval while an earlier one overruns? | G-48 | GAP-P-905, GAP-P-907 | Yes to the first: the options promise "at most `fetchTimeout`", and a lookup should not depend on a fetcher's good behaviour; P-905 then stands. No to the second: keep the documented single flight and delete P-907 |
| Q11 | May the token-verification executor and the JWKS refresh executor share one thread? | G-51 | GAP-P-909 | Until AUX: no, and the header says so. Delete the case; P-910 keeps the no-hang check |
| Q12 | On `stop()`, is a pending `sendRequestAsync` callback dropped without a call (today; pinned by `tests/client_test.cpp:540` and `:580`), or called once with a "stopped" error before `stop()` returns (invariant 4)? Section 6.5 step 1 and invariant 4 disagree | G-69 | GAP-P-712, GAP-N-712 | Called once with the error: a caller that waits for its callback otherwise waits forever. This changes behaviour that exists since 0.2.5, so it goes into Appendix C and the three existing tests are rewritten. The cases then stand |
| Q13 | Must concurrent dynamic registrations for one issuer end with every caller using the client the store holds? | G-57 | GAP-N-953 | Yes: otherwise one caller authenticates with a client that no later lookup returns. One line in the AUX scope, which section 8.11 already proposes. The case then stands |
| Q14 | May the SDK destroy a user-supplied executor on one of that executor's own threads when the last owner lets go there? | G-50 | GAP-N-901 | Today's header documents it. With section 6.2 the SDK no longer owns such executors, so the question disappears; until then keep the documented behaviour and delete the case |

**Answers (decision D19, owner, 2026-12-08).** Q1, Q3, Q4, Q5, Q6, Q7, Q9 and Q12 are answered with the recommendation in the table. What follows for the scenarios is done by the package that owns the row: CLI deletes GAP-N-703, GAP-N-704, GAP-P-706, GAP-N-706 and GAP-N-708 and states the answers to Q4 and Q5 in `client.hpp` and `client_subscription.hpp`; CLI rewords GAP-P-409 (Q9) and closes GAP-P-712 and GAP-N-712 with the entry in Appendix C (Q12); HCL deletes GAP-P-230 and GAP-P-231 (Q3); STD keeps GAP-P-010 (Q7). Q2, Q8, Q10, Q11, Q13 and Q14 belong to RTR, to the server half of STD and to AUX; they are still open.

**Ratification (decision D22, owner, 2026-12-12).** Q10, Q11, Q13 and Q14 are answered with the recommendation in the table above; AUX executes the scenario fates when it starts: GAP-P-907, GAP-P-909 and GAP-N-901 are deleted, GAP-P-905, GAP-P-910 and GAP-N-953 stand. Q2 and Q8 were not part of the ratification; their rows stand as recorded in Appendix A and D.4.

### D.10 State of T0 after the reviews

Two independent spot-checks and two sweeps found errors in what T0 claimed. Each finding was corrected or recorded (D.8, D.11). By the rule of section 13, a mismatch demotes every row the reviewers did not sample, so T0 is **partial**:

- Sampled by a reviewer, run, and standing as corrected (21 rows): G-06, G-10, G-12, G-13, G-20, G-23, G-28, G-33, G-34, G-35, G-41, G-51, G-52, G-56, G-57, G-60, G-65, G-74, G-79, G-80, G-82.
- Every scenario and the matrix were read once by the grounding sweep for ungrounded assertions, pinned defects and timing bounds, and every row called "confirmed" was read once by the clause sweep (D.11). Nothing in the sweeps was run.
- For the other 61 rows the result in D.4 is the implementer's claim as corrected by those readings, not a result a reviewer reproduced.
- The policy check, the gate script, the matrix tables, the registry counts and the records of D.3 were checked by both rounds; what they still miss is listed in D.6 and D.8.

What would lift the demotion: a spot-check round without a mismatch on rows not yet sampled. Whether to run one now, or after the questions of D.9 are answered (they decide the fate of 18 scenarios), or to accept T0 as it stands and let each closing package requalify its rows, is for the owner to decide together with gate M0.

### D.11 Clause sweep

`m0-clause-sweep.md` (two reports, unedited), on `748933e`. Round 2 had found a row called "confirmed" although one clause of its text was refuted by its own active scenarios. Two reviewers then split the Appendix A text of each of the 67 rows called "confirmed" or "confirmed in part" into its claims and compared every claim with the bound tests.

- 20 rows were overstated: a clause of the row had no test, a weaker test, or was contradicted. D.4 now names each such clause, and 13 rows moved from "confirmed" to "confirmed in part": G-05, G-11, G-15, G-25, G-27, G-30, G-37, G-38, G-46, G-52, G-53, G-64, G-67. The notes of G-03, G-31, G-44, G-48, G-56, G-69, G-77 and G-82 were corrected.
- Four notes said too little: G-09 (also fails with libstdc++), G-18 (passes on Linux and under TSan), G-49 (deadlocks on Linux), G-75 (crashes in the plain build on macOS).
- Two grounding questions came up again: G-50 rests on a case that drops every reference to a user-supplied pool, an outcome the header documents (now "open", Q14); GAP-P-905 passes a fetcher that ignores its documented duty (now under Q10).

No test changed in this step. The lesson for later packages: a row closes clause by clause; "confirmed" is said of a row only when every claim in its text has a failing test.

## Appendix E: H0 record (2026-12-06)

Branch `fix/concurrency-h0`, created from `feat/concurrency-model` at `dea87dd` so that the T0 regression suites and checks come with it (under decision D3, merging H0 independently to `main` will cherry-pick the product commits plus their regressions, or follow `feat/concurrency-model` once the owner decides). Nothing is pushed.

### E.1 Rows fixed and clauses deferred

Every code fix below changes no public signature, adds no thread, pool, `.detach()` or thread-identity check, and ships with regressions that failed before its fix and pass now (`state: "prefix"` and `[cm-prefix]` removed; twenty failed at `dea87dd`, and `GAP-P-512` failed on intermediate H0 commit `0f76ecc` to guard the task-cancel-before-outbound-stop order that `0f76ecc` broke). Scenarios that replace global `operator new` (`GAP-P-318`, `GAP-P-410`, and the thread-throw check in `GAP-P-406`) run in Release, TSan and Linux GCC 14 and compile to `SUCCEED(...)` under AddressSanitizer (which owns global `operator new`) and Windows shared-library builds; `GAP-N-102` uses POSIX descriptor limits and compiles to `SUCCEED(...)` on Windows.

| Row | Status after H0 | Scenarios activated | Product change and remaining clauses |
|---|---|---|---|
| G-01 | closed (H0 share; G-26 lock stays for HSV) | GAP-P-301, GAP-P-302, GAP-N-604, GAP-N-605 | `verifyBlocking` (`streamable_http_server_authorization.cpp`): the `packaged_task`, a copy of the verification request and a `shared_ptr` to the verifier live in one `shared_ptr` owned solely by the executor closure. Dropping the closure breaks the promise (401 `invalid_token`); running it late touches no stack frame. GAP-N-301 stays `prefix` under G-26 (transport mutex held across the wait) |
| G-02 | closed | GAP-P-501, plus new GAP-P-512, GAP-P-513 | `StreamableHttpServerRunner::stop()` calls private `Server::cancelTasksThenStopOutboundRequests()` on every held server before `runtime.stop()`, and sets `Impl::serversStopping` under `sessionMutex` so any server published during the stop window gets the same call before its handler can wait on a peer reply (`GAP-P-501` and `GAP-P-513` fail at `dea87dd`; `GAP-P-512` fails on `0f76ecc`) |
| G-09 | closed | GAP-P-220 | `StreamableHttpClientTransport` stores `errorReporter_` and `enableGetListen_` before moving `options` into `StreamableHttpClient` |
| G-11 | partial (H0 share; self-destroy stays for STD) | GAP-N-401, GAP-P-406 | `detail::InboundLoop` serialises `start()` and `join()` with one leaf `std::mutex lifecycleMutex_`, joins a finished run before starting a new one, and resets `running_` to `false` when `std::thread` creation throws so a later `start()` still runs (`GAP-P-406`). GAP-P-407 (a body that destroys its own loop) stays `prefix`: detecting a self-join without `AsyncScope`'s frame chain requires a thread-identity check, which section 13 forbids adding temporarily; `InboundLoop` is deleted in STD |
| G-13 | partial (H0 share; I/O-thread `stop()` stays for HSV) | GAP-P-310, GAP-P-311, plus new GAP-P-318 | `HttpServerRuntime` tolerates a moved-from husk in its destructor, `stop()`, `isRunning()` and `localPort()`; move-assignment stops a running target first; `start()` constructs its startup promise before setting `running_`, holds a work guard while spawning workers before arming `doAccept()`, joins already-started workers on a failed spawn instead of terminating, and closes the acceptor and resets `localPort_` and the Asio objects on any failed start (`GAP-P-318`). `start()` and the handler setters throw `std::logic_error` on a moved-from runtime. Not done in H0: the accept-chain stop guard (unreached by any test in T0) and `stop()` from an I/O thread (GAP-P-309, GAP-P-312, HSV) |
| G-14 | closed | GAP-P-507, GAP-P-508 | `StreamableHttpServerRunner` callbacks capture `Impl *` instead of the outer handle; move-assignment, the destructor and `stop()` tolerate a moved-from husk and guard `stopAllServers()` with `catch (...)`; `start()` and `options()` throw `std::logic_error` on a moved-from runner |
| G-16 | closed | GAP-N-101 | `Router::dispatchResponse` and `handleRequestTimeout` route all three direct `options_.errorReporter(...)` calls through the null-safe, exception-containing `reportError()` helper |
| G-17 | closed | GAP-N-102 | When `armRequestTimeout` throws in `Router::sendRequest`, `failUnsentRequest` removes the in-flight entry and progress token and returns a ready future carrying internal error `"Failed to arm outbound request timeout."` instead of throwing |
| G-21 | closed | GAP-P-410 | `TaskWorkerState::spawn` reserves before moving finished workers, joins them before anything that can throw, retains only scalar routing fields in `Entry::context` (avoiding `jsoncons` destructor allocations in `reapFinishedLocked`), inserts the new worker slot before starting the thread and rolls it back if `std::thread` throws; `Server::registerTool` reserves `tools_` and inserts a `std::shared_ptr<const ToolDefinition>` into `taskWorkers_->toolDefinitions` before `tools_.push_back`, `Server::unregisterTool` retains up to `kMaxRetiredToolDefinitions` (`16`) retired definitions, both contain `notifyToolsListChanged()` exceptions via `errorReporter`, and `handleToolsCallRequest` moves its atomically bound `std::shared_ptr<const ToolDefinition>` directly into `TaskWorkerState::launchModernToolTask` and the legacy task worker closure (keeping `(definition, handler)` consistent across concurrent tool replacement and avoiding `ToolDefinition` copy or destruction on the `tools/call` stack unless 16 or more subsequent `unregisterTool` calls evict an unspawned call's retired definition); `isModernRequest` avoids copying `_meta`; on single-shot OOM (`burst=1`) across all legacy (`params.task`) and modern (`2026-07-28` `execution.taskSupport` and `CallToolResult::runAsTask`) task paths (including parameterized `inputSchema` properties, `registerTool` single-shot OOM, and concurrent mid-call `unregisterTool`), `endUnstartedTask` and `Router::dispatchRequest` contain exceptions, record the task `failed`, release cancellation and complete the response future (`GAP-P-410`; if building the fallback error response itself hits sustained OOM, the future holds `std::bad_alloc` via `set_exception`; under multi-allocation sustained OOM (`burst > 1`), destroying an already-constructed nested `jsoncons::json` such as `RequestContext::clientCapabilities` or `request.params` still invokes `jsoncons::sorted_json_object::flatten_and_destroy()` inside a `noexcept` third-party destructor) |
| G-83 | closed | GAP-P-410 | Found during the G-21 sweep: `TaskReceiver::createTask` (`src/util/tasks.cpp`) copied `createResult.task` after `store_->createTask` had inserted it; an allocation failure at sweep steps 1–2 left the task `working` with no worker. Fixed by moving `createResult.task`; GAP-P-410 now asserts no task stays `working` |
| G-31 (part) | 3 statements closed in H0; rest in CLI/HSV/REL | GAP-N-601, GAP-P-601, GAP-N-602 (plus N-604, N-605 via G-01) | Corrected `client.hpp` (`SessionOptions::threading` removed) and `streamable_http_server_runner_options.hpp` (`sharedCompletionPool` documents the fixed 4-worker default). GAP-N-606, N-607 and N-608 describe target-model behaviour changes and stay `prefix` for CLI/REL |

Totals: 18 `prefix` scenarios promoted to active + 3 new active regressions added (`GAP-P-318`, `GAP-P-512`, `GAP-P-513`) = 21 regressions gating H0. Active scenarios on lane L1: 25 → 46; `prefix` scenarios on L1: 131 → 114, and on L6: 5 → 4 (`GAP-P-302` moved to L1 active).

### E.2 Allow-list and owner-reserved items

- `tools/checks/concurrency_allowlist.json`: total enforced matches dropped **303 → 296** (`src/server/streamable_http_runner.cpp` `this_capture` **9 → 1**, from G-14).
- One new entry was added (119 → 120 entries): `src/detail/inbound_loop.cpp` `mutex` **0 → 1**, for `lifecycleMutex_` in G-11, `removed_by: "STD"`. Section 14 reserves adding an allow-list entry for the owner; it is flagged in the entry's `justification` without an `approved_by` string so the `--against` check still surfaces it for explicit owner sign-off.
- `Router` (`include/mcp/jsonrpc/router.hpp`) gained one private non-virtual method `failUnsentRequest(...)`, and `Server` (`include/mcp/server/server.hpp`) gained one private non-virtual method `cancelTasksThenStopOutboundRequests()` and `friend class StreamableHttpServerRunner;`. No public or protected signature and no object layout changed.

### E.3 Code review of H0

`.mydocs/plans/concurrency-model/m1-code-review.md` (unedited). Before running the gate spot-check, a reviewer read all twelve initial product commits and returned **1 blocking, 1 should-fix, 5 notes**:

- **Blocking (`streamable_http_runner.cpp` / `server.cpp`):** stopping outbound requests before cancelling task workers let a task worker woken by `"Server is shutting down."` finish normally and record its task `completed` instead of `cancelled`. Fixed in `765f1a0` (`cancelTasksThenStopOutboundRequests`), pinned by `GAP-P-512` (failed before with `"completed" == "cancelled"`, passes after).
- **Should-fix (`streamable_http_runner.cpp`):** a server published after `stop()` took its snapshot was never told to stop its outbound requests. Fixed in `43ccf20` (`Impl::serversStopping`), pinned by `GAP-P-513` (failed before by hanging `stop()`, passes after).
- **Notes:** unstarted worker tasks recorded `failed` instead of `cancelled` (`e250e4d`); `stopAllServers()` guarded with `catch (...)` in `noexcept` `stop()`, move-assignment and destructor (`dc33399`); two overstated comments in `inbound_loop.hpp` and `http_server_runtime.cpp` corrected (`31d46c5`). On legacy sessions with `emitTaskStatusNotifications = true`, failing an unstarted task still emits `notifications/tasks/status` for a task id the caller never received; noted in `CHANGELOG.md` scope and left for SRV.

### E.4 Records
Saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-h0-57ea8c5/` (taken at `57ea8c5`, product/test tree identical to HEAD; only this plan/changelog commit follows):

| Check | Result |
|---|---|
| macOS Release build (`build/cm`), ASan+UBSan (`build/cm-asan`), TSan (`build/cm-tsan`), auth-off (`build/cm-authoff`) | 0 warnings, 0 errors in all four |
| macOS Release full gating suite (`ctest -LE "cm_prefix\|benchmark"`) | 118 of 118 pass |
| macOS ASan+UBSan full gating suite | 118 of 118 pass |
| macOS TSan full gating suite | 117 of 118 pass; `mcp_sdk_test_transport_threading` aborts intermittently on a pre-existing Boost.Asio `config_get<int>` / `socket_ops::get_last_error` stack-reuse report on macOS arm64 (reproduced 6 of 12 runs on the untouched transport baseline `h0/a` at `0b6782a`, 10 of 12 on H0; zero frames in H0 files) |
| macOS auth-off lane (`mcp_sdk_test_auth_oauth_client_disabled` + `-E "authorization\|mcp_sdk_test_auth_oauth_client"`, matching `.gitlab-ci.yml` L2) | 1 of 1 and 96 of 96 pass |
| `run_checks.py` and the 8 Python tooling unit-test suites | 7 of 7 checks pass; 41, 70, 4, 18, 53, 10, 32 and 36 unit tests pass (264 total) |
| macOS isolated scenarios (`L1-cm-isolated-macos`, `--verify`, `dirty: false`) | 160 run: all 46 active pass; all 114 `prefix` fail (106) or crash (8); `--verify` exits 0 |
| macOS L6 TSan isolated scenarios (`L6-cm-isolated-tsan-macos`, `--verify`, `dirty: false`) | 4 `prefix` run: all 4 fail (`abort_on_error=0`, exit code 66) as expected; `--verify` exits 0 |
| Linux GCC 14 (`ubuntu:24.04` container): full build of all targets | 0 warnings, 0 errors |
| Linux GCC 14: full gating suite (`ctest -LE "cm_prefix\|benchmark"`) | 118 of 118 pass (119.9 s) |
| Linux GCC 14: isolated scenarios (`L1-cm-isolated-linux-gcc14`, `dirty: false`) | 160 run: all 46 active pass; 111 `prefix` fail (105) or crash (6); 3 `prefix` pass without ASan/timing (`GAP-N-103`, `GAP-P-110`, `GAP-P-806`, as in T0) |

### E.5 Spot-check for gate M1

**Round 1** (`.mydocs/plans/concurrency-model/m1-spot-check.md`, unedited), on `5dbea02`. The reviewer sampled 8 of the 10 fixed rows, compiled `dea87dd` baselines, ran 3× passes-after in Release, ASan and TSan, ran unlisted adversarial variations and allocation-failure sweeps, audited all 7 modified public headers, the allow-list and `CHANGELOG.md`. Verdict: **MISMATCH** (6 findings).

| # | Finding | What was done |
|---|---|---|
| 1 | **G-13**: no repository test exercised worker-thread spawn failure; failed worker spawn left `localPort() != 0` and the TCP socket listening until destruction; `serverThread_` creation throw left `isRunning() == true` | `HttpServerRuntime::start()` now constructs `startupPromise` before setting `running_`, holds an `executor_work_guard` while spawning workers before calling `doAccept()`, and on any startup failure closes `acceptor_` and resets `localPort_`, `tlsContext_`, `acceptor_`, `acceptStrand_` and `ioContext_`. Added active regression `GAP-P-318` covering both `serverThread_` and worker-thread creation failures plus subsequent clean restart |
| 2 | **E.3 vs `CHANGELOG.md`**: `CHANGELOG.md` omitted the E.3 scope note that on legacy sessions with `emitTaskStatusNotifications = true`, failing an unstarted task still emits `notifications/tasks/status` | Added to the Tasks bullet in `CHANGELOG.md`, along with the five precision refinements from section 4 of the report (`CallToolResult::runAsTask`, `notifications/cancelled` and `seenOutboundRequestIds_` in `Router`, `std::function` move-emptying in HTTP client transport, `InboundLoop` `start()`/`join()` wording) |
| 3 | **E.1 overclaim on `GAP-P-512`**: `GAP-P-512` passes at `dea87dd` and fails on intermediate H0 commit `0f76ecc` (`GAP-P-501` and `GAP-P-513` fail at `dea87dd`) | Corrected E.1 prose and the G-02 row to state both baselines accurately |
| 4 | **E.2 header disclosure**: omitted private non-virtual `Router::failUnsentRequest(...)` in `include/mcp/jsonrpc/router.hpp` | Added to E.2 |
| 5 | **G-11**: `InboundLoop::start()` set `running_ = true` before `std::thread(...)`, leaving `isRunning() == true` and blocking later `start()` calls if thread creation threw | Wrapped `thread_ = std::thread(...)` in `try/catch` resetting `running_` to `false` before rethrowing; extended `GAP-P-406` to inject `std::bad_alloc` into `start()` and verify retry |
| 6 | **G-21 modern `2026-07-28` `CallToolResult::runAsTask` & sustained OOM**: `Entry::context` kept nested `_meta` JSON whose destruction in `reapFinishedLocked` called allocating `jsoncons::flatten_and_destroy() noexcept`; `launchToolTask` captured `const &` parameters as `const` closure members (copying instead of moving); `isModernRequest` copied `_meta`; sustained OOM (`burst=5`) terminated in cleanup; ASan `SUCCEED` no-op undisclosed | `TaskWorkerState::Entry` now keeps scalar routing fields only; `launchToolTask` init-captures moved non-`const` copies; `isModernRequest` inspects `_meta` without copying; `InMemoryTaskStore::setTaskError`, `TaskReceiver::releaseCancellation`, `TaskWorkerState::endUnstartedTask` and `Router::dispatchRequest` contain OOM in cleanup without allocating; ASan/Windows harness skips disclosed in E.1 (parameterized `inputSchema` and the `jsoncons` `noexcept` destructor boundary under `burst > 1` were further refined in Round 2 below) |

**Round 2** (`.mydocs/plans/concurrency-model/m1-spot-check-round2.md`, unedited), on `e092bca`. The reviewer audited all 5 rows repaired after Round 1 (`G-02`, `G-11`, `G-13`, `G-21`, `G-83`) plus the 3 previously unsampled rows (`G-09`, `G-16`, `G-31`): 7 of the 8 rows matched completely (`G-02`, `G-09`, `G-11`, `G-13`, `G-16`, `G-31`, `G-83`). Verdict: **MISMATCH** (2 findings).

| # | Finding | What was done |
|---|---|---|
| 1 | **Stale evidence record in E.4**: E.4 still cited `evidence-h0-31d46c5/` and `159` scenarios (`45` active + `114` `prefix`) after `84d052f` and `e092bca` added `GAP-P-318` (`160` scenarios: `46` active + `114` `prefix`) | Rebuilt all 4 macOS configurations and the Linux GCC 14 container at `10496b2`, recorded clean (`dirty: false`) `L1-cm-isolated-macos`, `L6-cm-isolated-tsan-macos`, `L1-cm-isolated-linux-gcc14` and JUnit XML files into `.docs/requirements/concurrency-audit-2026-12-06/evidence-h0-10496b2/`, and updated E.4 to the exact `160` (`46` + `114`) counts and all 8 Python tool test suites |
| 2 | **G-21 parameterized `ToolDefinition::inputSchema` single-shot OOM (`burst=1`) + sustained-OOM scope wording**: `handleToolsCallRequest` copied `ToolDefinition` onto its stack and `launchToolTask` copied it again, so destroying a depth-2 `inputSchema` (`properties.x`) at scope exit hit `jsoncons::sorted_json_object::flatten_and_destroy()` (`noexcept` allocation -> `std::terminate()`) under `burst=1`; E.1/E.5/`CHANGELOG.md` also overstated multi-allocation (`burst > 1`) containment on modern `2026-07-28` where `RequestContext::clientCapabilities` / `request.params` carry nested `jsoncons::json` | Added `TaskWorkerState::toolDefinitions` (`10496b2`, completed in `4c16e99` after Round 3 below), extended `GAP-P-410` with parameterized `properties.x` schemas on legacy `params.task`, modern `CallToolResult::runAsTask` and modern `execution.taskSupport`, and updated E.1, E.5 and `CHANGELOG.md` to state the `execution.taskSupport` coverage, `set_exception(bad_alloc)` fallback, and `jsoncons` `noexcept` destructor boundary under `burst > 1` |

**Round 3** (`.mydocs/plans/concurrency-model/m1-spot-check-round3.md`, unedited), on `f7981de`. Round-2 Finding #1 (`evidence-h0-10496b2/` vs E.4) and 10 of the 11 H0 rows (`G-01`, `G-02`, `G-09`, `G-11`, `G-13`, `G-14`, `G-16`, `G-17`, `G-83`, `G-31`) matched completely across Round 2 + Round 3. Verdict: **MISMATCH** (1 finding on `G-21`).

| # | Finding | What was done |
|---|---|---|
| 1 | **G-21 torn `(definition, handler)` snapshot + `registerTool` / mid-call `unregisterTool` single-shot OOM (`burst=1`)**: `launchToolTask` (`10496b2`) re-locked `toolsMutex_` and looked up `toolName` in `taskWorkers_->toolDefinitions`, substituting `v2_def` when a tool was replaced mid-call (`isError: true` on valid `v1` output) and falling back to a second `make_shared` when `unregisterTool` ran mid-call (leaving `handleToolsCallRequest`'s local `definition` with `use_count() == 1` to hit `flatten_and_destroy() noexcept` at return under `burst=1`); `Server::registerTool` also appended to `tools_` before inserting into `taskWorkers_->toolDefinitions`, leaving a half-registered tool if the map insert threw `std::bad_alloc` | `4c16e99` moves `handleToolsCallRequest`'s atomically bound `std::shared_ptr<const ToolDefinition>` directly into `TaskWorkerState::launchModernToolTask` and the legacy task worker closure, reserves `tools_` and inserts into `taskWorkers_->toolDefinitions` before `tools_.push_back`, retains up to `kMaxRetiredToolDefinitions` (`16`) retired definitions in `unregisterTool`, contains `notifyToolsListChanged()` exceptions in `registerTool` and `unregisterTool`, and extends `GAP-P-410` with concurrent mid-call tool replacement, `registerTool` OOM atomicity and mid-call `unregisterTool` `burst=1` sweeps; `57ea8c5` suppresses macOS `ReportCrash` alerts on expected pre-fix/sanitizer failures (`macos_quiet_crash_signals.cpp`, `abort_on_error=0`, `SIGTERM` in `test_run_isolated_scenarios.py`), and E.4 is refreshed to `evidence-h0-57ea8c5/` |

**Round 4** (`.mydocs/plans/concurrency-model/m1-spot-check-round4.md`, unedited), on `4d4f640`. Fresh 6-row sample (`G-21`, `G-83`, `G-02`, `G-11`, `G-13`, `G-16`) verified fails-before, `90/90` 3× passes-after across Release / ASan+UBSan / TSan, and unlisted stop origins / interleavings across Release / ASan+UBSan / TSan, plus full E.1–E.5 / `CHANGELOG.md` / `evidence-h0-57ea8c5/` parity. Verdict: **MATCH** (`11/11` H0 rows matched; the non-blocking prose precision note on `kMaxRetiredToolDefinitions = 16` eviction count was tightened in `CHANGELOG.md` and E.1 above).

## Appendix F: M2 record — RT + RTR (2026-12-07)

Branch `rt/work`, stacked directly atop `fix/concurrency-h0` (`3ffb0eb`). Commits `75ec9af..ad57218` implement packages **RT** and **RTR** jointly per section 10 (*"RT closes with RTR"*). Commits `465c559..d205347` replace the router core (section F.5); sections F.1 to F.4 describe the state before that and are kept as the record of rounds 1 to 11. Commits `3b97def..c027cfa` close the findings of round 12 and of the bounded check of those fixes (section F.6). Nothing is pushed.

### F.1 Packages, closed rows and scenarios activated

**RT (`75ec9af`, hardened in `d44a607`, `477f6c2`, `8b49995`, `d6f03ee`, `53b12c9`, `ec3201a`, `a12667f`, `db4f4aa`, `dbcd41d`, `1b53647`):**
- Public `mcp::runtime::Runtime` (`create`, `shared`, `manual`, `adopt`, `ioExecutor`, `handlerExecutor`, `blockingExecutor`, `isManual`, `isShutdown`, `poll`, `runOne`, `shutdown`) and `mcp::runtime::RuntimeOptions` (`ioThreads = 2`, `handlerThreads = 0` -> `max(4, hardware_concurrency)`, `blockingThreads = 8`, `errorReporter`), plus `runtime` fields on `SessionOptions`, `ServerConfiguration`, `RouterOptions`, `HttpClientOptions`, `HttpServerOptions`, `StreamableHttpServerRunnerOptions`, `StdioServerRunnerOptions` and `CombinedServerRunnerOptions` (`SessionOptions::runtime` and `ServerConfiguration::runtime` wire into `Client` and `Server` routers in M2; client/server task pools and HTTP/stdio transport and runner wiring follow in M3/M4, noted on all six option headers).
- Installed internal primitives under `include/mcp/detail/` (`AsyncScope`, `Completion<T>`, `CancelSource` / `CancelToken`).
- Vertical slice (`75ec9af`): `Router::TimeoutHandlerGate` and `StreamableHttpServerRunner`'s `TransportHandle` / `SessionOutboundGate` moved onto `AsyncScope` (`TimeoutHandlerGate` was then removed altogether in RTR `3bb1a63`).
- Activates **15** `CM` scenarios (`CM-P-001..003`, `CM-N-004`, `CM-P-005`, `CM-N-006`, `CM-P-007..011`, `CM-N-012`, `CM-P-013`, `CM-N-015`, `CM-N-016`; `CM-P-014` stays `planned` until CLI/SRV/HSV serve a client and server over an adopted `io_context`). Harness note: `CM-N-006`'s child-process debug `std::abort()` check runs only in `!NDEBUG` builds and is compiled out under `-DNDEBUG`.

**RTR (`3bb1a63`, `872db19`, `374a69c`, `4ba4035`, `8b49995`, `d6f03ee`, `ec3201a`, `a12667f`, `db4f4aa`, `dbcd41d`, `a57dbb3`, `ccb11c7`, `1b53647`, `a7a4f77`, `a08552a`, `1f813a6`, `7b890ec`, `dfae204`):**
- Strand-confined `Router::Core` over `protocolStrand_` (`Runtime::ioExecutor()`) and `callbackStrand_` (`Runtime::handlerExecutor()`), coordinated via `AsyncScope`, `Completion<Response>`, `CancelSource`, and `boost::asio::steady_timer` bound to `protocolStrand_`. `src/jsonrpc/` now contains **zero** `thread_pool`, `std::thread`, `.detach()`, `std::mutex`, `std::condition_variable`, `thread_local`, or `[this]` captures.
- Public API changes per Appendix C and decision D7: added `jsonrpc::Responder`, `jsonrpc::AsyncRequestHandler`, `Router::registerRequestHandler(method, AsyncRequestHandler)`, `Router::registerAsyncRequestHandler`, `Router::adaptRequestHandler`, `Router::dispatchInbound`, `Router::sendRequest(…, ResponseCallback)`, `Router::asyncSendRequest`, `Router::stop`, `Router::abortAllInboundRequests`, `Router::waitForActiveCallbacks`; removed 0.3.0-only `Router::stopTimeoutWorker()`, `Router::isCurrentThreadTimeoutWorker()`, `Router::isCurrentThreadAnyTimeoutWorker()`; deprecated as ignored no-ops (`[[deprecated]]`) `Router::applySharedPools()`, `RouterOptions::completionPool`, and `RouterOptions::timeoutPool`. `Server::applySharedThreadPools()` (a 0.2.5 public API) keeps its non-deprecated signature as an ignored no-op pending owner sign-off in M4. All SDK-registered request handlers in `Client` and `Server` use `AsyncRequestHandler` with zero posts to `Runtime::blockingExecutor()` (`CM-N-038`).
- Activates **9** `CM` scenarios (`CM-P-030..033`, `CM-N-034..038`, where `CM-P-032` also carries `"F1-10"` to replace retired `F1-P-973`) and **9** `GAP` router scenarios (`L1` active scenarios: `46 -> 79`, `L1` `prefix`: `114 -> 107`, `L1` `planned`: `75 -> 50`; `L6` `prefix`: `4`). Every closed gap row's regression failed or crashed on `fix/concurrency-h0` (`pre-rtr-falsification.log`):

| Row | Status after M2 | Scenarios activated | Product change |
|---|---|---|---|
| G-05 | closed | GAP-P-101, GAP-P-102 (plus CM-P-030, CM-P-031) | Removed `Router` completion pool and `Server` async-decoration pool hops; async handlers run on `Runtime::handlerExecutor()`, and pending legacy `std::future` handlers await on `Runtime::blockingExecutor()` (DEV-2) without stalling ready/async requests on the same or another router |
| G-18 | closed | GAP-N-103 | Removed `Router` timeout pool and `stopTimeoutWorker()`; each timed outbound request owns a `steady_timer` bound to `protocolStrand_` cancelled on the strand when popped by response, abort, or stop |
| G-19 | closed | GAP-N-105 | Requests sent after `stop()` / `stopOutboundRequests()` fail before touching the sender; in-flight `OutboundMessageSender` calls enter `outboundSendScope_`, which `stopOutboundAndDrain()` closes and joins before completing stopped promises |
| G-20 | closed | GAP-N-104 | `RouterOptions::timeoutPool` and `completionPool` are deprecated no-ops; `Router` retains zero reference to injected `boost::asio::thread_pool` instances |
| G-30 | closed | GAP-P-105 | Under `2026-07-28`, stateless requests check `inFlightRequests_` only so answered outbound and inbound ids are accepted again; legacy session duplicate-id tables (`seenOutboundRequestIds_`, `ignoredResponseIds_`, `seenRequestIdsBySender_`) and `pendingTaskCancellationByRequestId_` are bounded O(1)-erase FIFO-evicting sets (`kMaxRememberedIds = 65536`, `kMaxRememberedSenders = 4096`) |
| G-33 | closed | GAP-P-103 | `Router::stop()` and `abortAllInboundRequests()` complete all pending `InboundSlot` completions with an internal error response, and `Server::stop()` calls `router_->abortAllInboundRequests("Server stopped before request handler completed.")` and drains active router callbacks before returning |
| G-75 | closed | GAP-P-110 | `Router` is a handle over `std::shared_ptr<Core>` copied on entry to every public method; dropping the last `Router` owner inside a handler runs `~Router()` -> `Core::destroy()` safely while `Core` remains valid until the active frame exits |
| G-78 | closed | GAP-P-111 | `extractStoppedOutboundOnStrand()` records a shared `StoppedOutboundBatch` with `completionScope`; concurrent `stopOutboundRequests()` / `stop()` callers join `completionScope` so none returns while promises are still being completed |

- **Teardown matrix (`cells_router.json`, `cells_server.json`):** all `48` applicable `router/*` cells now pass (`29 -> 48 pass`, `11 -> 0 prefix`, `158 -> 150 na` as `response-callback` became an active origin on `Router`). On `server-stdio`, `2` `legacy-handler-future-pending/{request-handler,notification-handler}/stop` cells moved from `prefix` to `pass`, while `6` `server-stdio/*/progress-callback/stop` cells moved to `prefix` (`G-28`) once `Router::dispatchNotification` dispatched progress callbacks onto `callbackStrand_` off the stdio reader thread (`cells_server.json`: `24 pass`, `230 prefix`, `340 na`; `CM-P-701` total: `109 -> 124` passing cells across Release, ASan+UBSan, TSan, and Linux GCC 14). Stepwise `Runtime::manual()` replay (`k = 0..N` for both `stop()` and handle drop) runs in `CM-P-033`.
- **Removed/rewritten tests (`removed-test-map.md`):** all 9 RTR items plus Group D `GAP-P-603` addressed in lockstep (`F1-P-973` retired and replaced by `CM-P-032`; `jsonrpc_router_test.cpp:381,433,983`, `router_concurrency_test.cpp:228`, `coverage_server_test.cpp:454`, `server_test.cpp:2521,2823` rewritten; `jsonrpc_router_test.cpp:1042` and `GAP-P-603` kept and passing; `F1-N-890` and `F1-N-892` in `tests/ext_framework_defects_test.cpp` trimmed only of removed `Router` timeout-worker queries pending CLI retirement).

### F.2 Policy allow-list and private interfaces

- `concurrency_allowlist.json` ratcheted from `296` enforced matches across `120` entries (H0) down to **`271` enforced matches across `116` entries** (`-25` matches, `-4` entries).
- `src/jsonrpc/router.cpp` removed 7 entire entries (`thread_pool` `12 -> 0`, `detach` `2 -> 0`, `thread` `2 -> 0`, `mutex` `2 -> 0`, `condition_variable` `1 -> 0`, `thread_local` `1 -> 0`, `this_capture` `2 -> 0`), keeping only `future_wait: 2` (`1 -> 2` for DEV-2 legacy `RequestHandler` `wait_for(0)` + `blockingExecutor()` `.get()`, replacing `src/server/server.cpp` `future_wait` `3 -> 0`; flagged for owner approval per section 14).
- `src/server/server.cpp` also eliminated `thread_pool` (`3 -> 0`), `thread` (`1 -> 0`) and lowered `detach` (`2 -> 1`); `src/server/streamable_http_runner.cpp` lowered `mutex` (`6 -> 4`) and `thread_pool` (`7 -> 5`) via the RT `AsyncScope` vertical slice.
- New RT implementation files (sections 6.2/6.3, flagged for owner sign-off per section 14): `src/runtime/runtime.cpp` (`thread: 2`, `mutex: 2`), `src/detail/async_scope.cpp` (`mutex: 1`, `condition_variable: 1`, `thread_local: 1`), `src/detail/cancel_source.cpp` (`mutex: 1`).
- Private internal header `src/runtime/runtime_io_access.hpp` (`mcp::runtime::RuntimeIoAccess`, friend of `Runtime`, not installed) lets `Router` detect and pump 1-thread I/O or handler `io_context`s and adopted `boost::asio::thread_pool` schedulers without exposing `io_context` on `Runtime`. H0's private `Router::failUnsentRequest` helper was removed, superseded by `Core::failUnsentOnStrand`.

### F.3 Records

Saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-m2-dfae204/` (taken at `dfae2046e7e61f1424fa05f625ef7a9d2eb5beb8`, `dirty: false`; only this plan update commit follows):

| Check | Result |
|---|---|
| macOS Release (`build/cm`), ASan+UBSan (`build/cm-asan`), TSan (`build/cm-tsan`), auth-off (`build/cm-authoff`) | 0 warnings, 0 errors in all four |
| macOS Release full gating suite (`ctest -LE "cm_prefix"`, includes quick benchmark smoke) | 124 of 124 pass (147 s) |
| macOS ASan+UBSan full gating suite (`ctest -LE "cm_prefix"`, includes quick benchmark smoke) | 124 of 124 pass (124 s) |
| macOS TSan full gating suite (`ctest -LE "cm_prefix"`, includes quick benchmark smoke) | 124 of 124 pass (114 s, 0 TSan warnings) |
| macOS auth-off lane (`-LE "cm_prefix" -E "^mcp_sdk_test_conformance_authorization$\|^mcp_sdk_test_auth_oauth_client$"`, includes `mcp_sdk_test_auth_oauth_client_disabled` and quick benchmark smoke) | 103 of 103 pass (132 s) |
| `run_checks.py` and the 8 Python tooling unit-test suites | 7 of 7 checks pass; 41, 70, 4, 18, 53, 10, 32 and 36 unit tests pass (264 total) |
| Pre-RTR falsification (`pre-rtr-falsification.log` against `fix/concurrency-h0`) | All 9 activated `GAP` router scenarios (`GAP-P-101..103`, `GAP-P-105`, `GAP-P-110`, `GAP-P-111`, `GAP-N-103..105`) fail or crash before RTR |
| macOS isolated scenarios (`L1-cm-isolated-macos`, `--verify`, `dirty: false`) | 186 run: all 79 active pass; all 107 `prefix` fail (101) or crash (6); `--verify` exits 0 |
| macOS L6 TSan isolated scenarios (`L6-cm-isolated-tsan-macos`, `--verify`, `dirty: false`) | 4 `prefix` run: all 4 fail (`abort_on_error=0`, exit code 66) as expected; `--verify` exits 0 |
| L8 200× TSan soak (`soak-tsan-rt-rtr-200x.log` across all 8 RT+RTR suites) | 8 of 8 suites × 200 iterations = 1600 of 1600 runs pass (1648.3 s, 0 TSan warnings) |
| L9 full benchmark (`bench-macos-dfae2046e7e61f1424fa05f625ef7a9d2eb5beb8.json`) | 8 scenarios complete with 0 failed requests and 0 background errors (HTTP `ping` @ 64: `5479 req/s`, `p50 11.472 ms`; HTTP `tools/call` @ 64: `5241 req/s`, `p50 11.959 ms`; stdio `ping` @ 64: `32804 req/s`, `p50 1.857 ms`; stdio `tools/call` @ 64: `26764 req/s`, `p50 2.330 ms`; process-shared `Runtime::shared()` initializes 26 workers on first router creation while legacy `Client`/runner pools remain until M3/M4) |
| Linux GCC 14 (`ubuntu:24.04` container): full build + full gating suite (`ctest -LE "cm_prefix"`, includes quick benchmark smoke) | 0 warnings, 0 errors; 124 of 124 pass (123 s) |
| Linux GCC 14: isolated scenarios (`L1-cm-isolated-linux-gcc14`, `dirty: false`) | 186 run: all 79 active pass; 106 `prefix` fail (100) or crash (6); 1 `prefix` passes on Linux/libstdc++ (`GAP-P-806`, libc++-specific exit bug) |

### F.4 Spot-check for gate M2

**Round 1** (`.mydocs/plans/concurrency-model/m2-spot-check.md`, unedited), on `7ef1e9b`. The reviewer audited all 14 M2 rows (`CM-01`, `CM-06..09`, `CM-14`, `G-05`, `G-18..20`, `G-30`, `G-33`, `G-75`, `G-78`), verified fails-before on `3ffb0eb` and `297/297` 3× passes-after across Release / ASan+UBSan / TSan, plus unlisted adversarial variations and OOM checks, allow-list, headers, `CHANGELOG.md`, `removed-test-map.md`, and `evidence-m2-8b49995/`. Verdict: **MISMATCH** (10 findings: 6 executed product defects, 1 read-only product defect, 3 plan/header/test-map parity mismatches). All 10 findings were fixed in `d6f03ee`, followed by `53b12c9` (eliminating a `RetiredRegistry` vs `DeferredClientReaper` static-teardown order crash and fitting `OwnedExecutor` inside `boost::asio::any_io_executor`'s 24-byte SBO buffer so `prefer(fork)` never heap-allocates inside `strand_executor_service::post()`), and Appendix F was updated above.

**Round 2** (`.mydocs/plans/concurrency-model/m2-spot-check-round2.md`, unedited), on `22b9ddd`. The reviewer verified all 10 Round-1 fixes, both `53b12c9` fixes, all repository checks, allow-list ratchets, header/changelog/test-map parity, `evidence-m2-53b12c9/`, and `297/297` 3× passes across Release / ASan+UBSan / TSan, then ran fresh unlisted adversarial testing. Verdict: **MISMATCH** (5 executed product defects: R2-1 permanent deadlock when a worker thread and an external thread raced `Runtime::shutdown()` while retiring `WorkerGroup`s in `RetiredRegistry`; R2-2 `Router::sendRequest(..., ResponseCallback)` silently dropping in-flight callbacks when `Router::stop()` ran from `onProgress` or `responseCallback` on `callbackStrand_` in violation of Invariant 4; R2-3 permanent deadlock when holding `boost::asio::prefer(rt->ioExecutor(), relationship.fork)` across `Runtime::shutdown()`; R2-4 TSan data race on mutable `holdsFence_`/`fenceHops_` in `const OwnedExecutor::execute()`; R2-5 ASan heap-use-after-free and TSan data race + hang between `Runtime::shutdown()` calling `execution_context::shutdown()` and concurrent `boost::asio::steady_timer` users bound to `Runtime::ioExecutor()` or `make_strand(ioExecutor())`). All 5 defects were addressed in `ec3201a`, with fresh `evidence-m2-ec3201a/` records captured.

**Round 3** (`.mydocs/plans/concurrency-model/m2-spot-check-round3.md`, unedited), on `bf4c576` (code `ec3201a`). The reviewer verified `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `7/7` `run_checks.py`, `264/264` Python tooling tests, `evidence-m2-ec3201a/` parity, and all 5 exact Round-2 reproducers, then exposed **4 executed blocking product defects** and **1 Appendix F.4 parity mismatch**: R3-1 TSan data race on `strand_executor_service::impl->ready_queue_` between `ManagedIoContext::shutdownStrandsAndDrain()` and concurrent `boost::asio::post(strand, ...)` / `Router::stop()` / `strand.execute()` / `dispatch(strand, ...)`; R3-2 deterministic self-referential `shared_ptr<Runtime::State>` leak cycle and undropped `Completion`s when >16,384 operations were queued at `Runtime::shutdown()`; R3-3 deterministic permanent deadlock in `Router::stop()`, `Router::waitForActiveCallbacks()`, and `~Router()` called from `callbackStrand_` with queued `onProgress` or post-stop `ResponseCallback` items; R3-4 ASan `heap-use-after-free` reading `Router::Core::outboundStopReason_` off-strand in `asyncSendRequestWithLease()`; R3-5 Appendix F.4 Round-2 summary mismatch. All 4 product defects were fixed at root cause with regression tests in `a12667f` (removing `strand_executor_service::shutdown()`, `submissionFence`, `holdsFence_`/`fenceHops_`, and the 50 ms drain timeout; replacing the 16,384-op cap with a FIFO sentinel drain and `weak_ptr<State>` in `OwnedExecutor::execute()`; moving `SharedState::executor` out before `post()` in `Completion::schedule()`; splitting `callbackQueuedScope_` from `handlerQueuedScope_` and guarding serialized `callbackStrand_` waits on `!callbackStrand_.running_in_this_thread()`; removing the off-strand `outboundStopReason_` read, serializing post-shutdown fallback, and switching strand-posted lambdas to `weak_from_this()`), all `72/72` Round-3 adversarial runs pass across Release / ASan+UBSan / TSan, R3-5 is corrected above, and fresh `evidence-m2-a12667f/` records were captured above.

**Round 4** (`.mydocs/plans/concurrency-model/m2-spot-check-round4.md`, unedited), on `c05bee1` (code `a12667f`). The reviewer verified `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `7/7` `run_checks.py`, `264/264` Python tooling tests, `evidence-m2-a12667f/` parity, and all `72/72` Round-3 adversarial runs, then identified **5 executed defects** (`R4-1`..`R4-5`) and surfaced a fundamental Boost.Asio 1.90 `execution_context::shutdown()` mutual-exclusion conflict between `Runtime::shutdown()` destroying unrun strand/timer handlers eagerly versus remaining race-free under concurrent `boost::asio::post(strand, ...)` and `steady_timer` use. The owner explicitly selected **Option 1** (keep `Runtime::shutdown()` race-free by leaving `execution_context::shutdown()` strictly in `~ManagedIoContext()` after all live executors/strands/timers are gone, and document the caller preconditions in `include/mcp/runtime/runtime.hpp`: callers must cancel timers and avoid self-referential `strand` capture cycles before `shutdown()`; `tests/runtime_test.cpp:224-288` transparently documents this `CM-N-012` strand scope). All Option-1 SDK fixes landed with regression tests in `db4f4aa`: **R4-1a/R4-1c** added `Completion::tryCompleteInline()` and delivered stopped outbound/inbound completions inline when `runtime_->isShutdown() || isHandlerStopped(*runtime_)`, eliminating post-stop callback fire and ASan `stack-use-after-scope`; **R4-1b** passed `Core *self` into all 21 `invokeOnProtocolStrandSync()` callables instead of capturing `shared_from_this()` in `workFn`; **R4-2** made `stopOwnedContexts()` one-shot via `shutDown.exchange(true)` and added `executeFence` (`AsyncScope::tryEnter()` in `OwnedExecutor::execute()`, closed and joined before `drainOnShutdown()`) so concurrent `shutdown()` or `execute()` cannot abort or bypass the FIFO drain; **R4-4** wrapped post-stop `sendRequest(cb)` in a `PostStopDelivery` RAII drop-guard so `Runtime::shutdown()` never silently drops it; **R4-5** added `postShutdownInboundGate_` plus re-entrancy guards (`postShutdownOutboundActive_` / `postShutdownInboundActive_`) so concurrent post-shutdown `Router::stop()` waits for `sweepInboundOnStrand()` without self-deadlocking. Option-2-only scenarios (`R4-1d` cyclic `Completion(strand)` posted to `strand` after shutdown, `R4-3` uncancelled self-capturing `steady_timer`, and `R4-1c` `ResponseCallback` capturing `shared_ptr<Router>` already queued on `callbackStrand_` before `rt->shutdown()`) are by-design caller preconditions under Option 1. Fresh `evidence-m2-db4f4aa/` records were captured above.

**Round 5** (`.mydocs/plans/concurrency-model/m2-spot-check-round5.md`, unedited), on `643c42b` (code `db4f4aa`). Respecting the owner-approved Option 1 contract, the reviewer verified `7/7` `run_checks.py`, `264/264` Python tooling tests, `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `72/72` Round-3 adversarial runs, `9/9` Round-4 verification runs, `27/27` Option-1 Round-4 runs, and full `evidence-m2-db4f4aa/` parity, then exposed **2 executed blocking Option-1 defects** (`R5-1`, `R5-2`) and **1 non-blocking defect** (`R5-3`): **R5-1** permanent AB-BA deadlock in `OwnedExecutor::execute()` when `~dropped` calls `rt->shutdown()` while still holding `executeFence` on the stack; **R5-2** deterministic ASan `stack-use-after-scope` and post-stop callback execution when `ResponseCallback` (`dispatchResponse()`, `completeStoppedOutboundBatch()` racing `rt->shutdown()`, or `PostStopDelivery`) is trapped on `Router::Core::callbackStrand_` across `rt->shutdown()` and fires during `~Router()`; **R5-3** post-shutdown throwing `ResponseCallback` silently dropping `ErrorReporter` notifications because `snapshotErrorReporter()` returned empty `{}` when `runtime_->isShutdown()`. All three were fixed at root cause with regression tests in `dbcd41d` (temporary reproducers untracked in `4fa625e`): **R5-1** scoped `executeFence` inside an inner block after constructing `wrapped` in `OwnedExecutor::execute()` so `fence` always releases before `~wrapped`/`~dropped`; **R5-2** routed `Router::sendRequest(callback)` and post-stop deliveries through a drainable lock-free `pendingResponseCallbacks_` queue with `responseCallbackPumpScope_` (posting stateless `[weakSelf]` wakes to `callbackStrand_`) so `drainCallbackStrand()` delivers all queued callbacks inline before `stop()` / `waitForActiveCallbacks()` return after `rt->shutdown()`; **R5-3** added a `fallback` parameter to `Core::snapshotErrorReporter(ErrorReporter fallback = {})`. All `30/30` Round-5 adversarial runs, `72/72` Round-3 runs, `9/9` Round-4 verification runs, and fresh `evidence-m2-4fa625e/` records pass cleanly above.

**Round 6** (`.mydocs/plans/concurrency-model/m2-spot-check-round6.md`, unedited), on `b04496f` (code `4fa625e` / `dbcd41d`). Respecting Option 1, the reviewer verified `7/7` `run_checks.py`, `264/264` Python tooling tests, `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `72/72` Round-3 runs, `9/9` Round-4 verification runs, `30/30` Round-5 runs, **R5-1**, and full `evidence-m2-4fa625e/` parity, then exposed **2 executed blocking Option-1 defects** (`R6-1`, `R6-2`) and **1 non-blocking defect** (`R6-3`): **R6-1** deterministic callback-strand overlap + TSan data race across `shutdown()` + `stop()` (`sendRequestCallback()` bypassing `responseCallbackPumpScope_` on `isShutdown()`, and `drainPendingResponseCallbacksInline()` not waiting for `onProgress` on `callbackStrand_`); **R6-2** deterministic ASan `stack-use-after-scope` during `~Router()` and hung `std::future` after `stop()` when `Completion<Response>` was trapped on `protocolStrand_` by `dispatchInbound()` or manual `asyncSendRequestWithLease()`; **R6-3** post-shutdown throwing `ResponseCallback` dropping `ErrorReporter` notifications on threaded runtimes because `snapshotErrorReporter()` returned empty `{}` when `runtime_->isShutdown()`. All three were fixed at root cause with regression tests in `a57dbb3`: **R6-1** entered `responseCallbackPumpScope_` on all `callbackStrand_` lambdas (including `onProgress` and manual notifications), serialized `pumpPendingResponseCallbacks()` via `callbackPumpActive_` + `responseCallbackPumpScope_.join()`, and routed all `ResponseCallback` and post-stop deliveries through `enqueueResponseCallback()`; **R6-2** routed `dispatchInbound()` and manual `asyncSendRequestWithLease()` through a lock-free drainable `pendingProtocolOps_` queue drained by `failPendingProtocolOpsInline()` in `Core::stop()`; **R6-3** added `destroyed_`-guarded `Core::errorReporter_` fallback in `Core::snapshotErrorReporter()`. All `36/36` Round-6 adversarial runs (`run_r6.py` `30/30` + `verify_r6_strand_traps.cpp` `6/6`), `72/72` Round-3 runs, `9/9` Round-4 verification runs, and fresh `evidence-m2-a57dbb3/` records pass cleanly above.

**Round 7** (`.mydocs/plans/concurrency-model/m2-spot-check-round7.md`, unedited), on `823e04c` (code `a57dbb3`). Respecting Option 1, the reviewer verified `7/7` `run_checks.py`, `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `36/36` Round-6 runs, `72/72` Round-3 runs, `9/9` Round-4 verification runs, and full `evidence-m2-a57dbb3/` parity, then exposed **3 executed blocking Option-1 defects** (`R7-1`..`R7-3`) targeting `a57dbb3`: **R7-1** premature single- and concurrent-`Router::stop()` return + ASan `stack-use-after-scope` because `pumpPendingProtocolOpsOnStrand()` and `failPendingProtocolOpsInline()` had no drain `AsyncScope` joined by `Core::stop()`; **R7-2** `onProgress` vs inline `ResponseCallback` overlap + TSan data race on `Runtime::adopt()` because `onProgress` did not acquire `callbackPumpActive_`; **R7-3** TSan data race on `Core::errorReporter_` between `Core::snapshotErrorReporter()` and `Core::destroy()` via `Router::adaptRequestHandler()`. All three were fixed at root cause with regression tests in `ccb11c7`: **R7-1** added `protocolOpsDrainScope_` spanning both `pumpPendingProtocolOpsOnStrand()` and `failPendingProtocolOpsInline()`, joined via `drainProtocolOpsOnStop()` in `Core::stop()`; **R7-2** unified `onProgress`, manual notifications, and `pumpPendingResponseCallbacks()` behind symmetric `runSerializedCallback()` (`callbackPumpActive_` + `responseCallbackPumpScope_`); **R7-3** kept `Core::errorReporter_` immutable for `Core`'s lifetime (removing `destroyed_` and the `Core::destroy()` move). All `33/33` Round-7 runs, `30/30` Round-6 runs, `72/72` Round-3 runs, `9/9` Round-4 verification runs, and fresh `evidence-m2-ccb11c7/` records pass cleanly above.

**Round 8** (`.mydocs/plans/concurrency-model/m2-spot-check-round8.md`, unedited), on `172f00b` (code `ccb11c7`). Respecting Option 1, the reviewer verified `7/7` `run_checks.py`, `264/264` Python tooling tests, `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, `33/33` Round-7 runs, `30/30` Round-6 runs, `72/72` Round-3 runs, `9/9` Round-4 verification runs, and full `evidence-m2-ccb11c7/` parity, then exposed **3 executed blocking Option-1 defects** (`R8-1`..`R8-3`) and **1 non-blocking observation** (`R8-4`) targeting `ccb11c7`: **R8-1** live `Runtime::manual()` permanently bricked `Router::sendRequest()` / `dispatchInbound()` after a single `rt->poll()` because `RuntimeIoAccess::isIoStopped()` and `isHandlerStopped()` did not exempt `Mode::kManual`; **R8-2** deterministic AB-BA deadlock between `responseCallbackPumpScope_` and `protocolOpsDrainScope_` when `Router::stop()` from a serialized callback raced `failOnStop()` / `waitForActiveCallbacks()` inside `pumpPendingProtocolOpsOnStrand()` or `failPendingProtocolOpsInline()`; **R8-3** premature `Router::waitForActiveCallbacks()` return and ASan `stack-use-after-scope` because `onProgress` released `callbackQueuedScope_` before acquiring `callbackPumpActive_`; **R8-4** `onProgress` capture destruction after `Router::stop()` / `~Router()` returned. All four code fixes landed in `1b53647`, `a7a4f77`, and `a08552a` (with a regression test for `R8-1` in `1b53647`; regression tests for `R8-2` and `R8-3` landed in `7b890ec`, and for `R8-4` in `dfae204`), and `evidence-m2-a08552a/` was captured.

**Round 9** (`.mydocs/plans/concurrency-model/m2-spot-check-round9.md`, unedited), on `ff06f2c` (code `a08552a`). Respecting Option 1, the reviewer verified `7/7` `run_checks.py`, `264/264` Python tooling tests, `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, Round-8 (`33/36`, confirming `r8-0a` is a script bug), Round-7 (`33/33`), Round-6 (`30/30`), and full `evidence-m2-a08552a/` parity, then exposed **5 executed blocking Option-1 defects** (`R9-1`..`R9-5`) and **1 parity finding** (`R9-6`): **R9-1** five remaining AB-BA deadlocks between `responseCallbackPumpScope_` / `callbackStrand_` and `postShutdownOutboundGate_`, `postShutdownInboundGate_`, `StoppedOutboundBatch::completionScope`, and `protocolStrand_`; **R9-2** premature `Router::stop()` return + ASan `heap-use-after-free` from `1b53647`'s `canJoinProtocolOps` bypass; **R9-3** `Core::inboundRequestsBySender_` SIGSEGV / UAF / TSan data race in `admitAndScheduleInboundOnStrand()` `catch(...)` calling `eraseInboundEntryOnStrand()` outside `protocolActivity_`; **R9-4** live owned `Router::waitForActiveCallbacks()` premature return + ASan `stack-use-after-scope` for queued `onProgress` behind `cb1`; **R9-5** `Runtime::manual()` `dispatchNotification()` firing callbacks inline after `rt->shutdown()`; **R9-6** missing regression tests for `R8-2`..`R8-4`. All five code fixes landed in `1f813a6` and `7b890ec`, with regression tests for `R8-2`, `R8-3`, `R9-1b`, `R9-1e`, `R9-2`, `R9-4`, and `R9-5` in `7b890ec` (and `R8-4` + `R9-3` in `dfae204`), and `evidence-m2-7b890ec/` was captured.

**Round 10** (`.mydocs/plans/concurrency-model/m2-spot-check-round10.md`, unedited), on `268925b` (code `7b890ec`). Respecting Option 1, the reviewer verified `7/7` `run_checks.py`, `264/264` Python tooling tests, `24/24` RT+RTR suites across Release / ASan+UBSan / TSan, Round-9 (`36/36` `run_r9.py`, `9/9` `run_r9_w2.py`, `12/15` `run_r9_verify.py` excluding broken `v1`), Round-8 (`33/36`), Round-7 (`33/33`), and full `evidence-m2-7b890ec/` parity, then exposed **3 executed blocking Option-1 defects** (`R10-1`..`R10-3`) and **1 parity mismatch** (`R10-4`): **R10-1** nine AB-BA deadlocks from incomplete Level-2 → Level-1 guards in `stopOutboundRequests()`, `Core::stop()`, `waitForActiveCallbacks()` (omitting `StoppedOutboundBatch::completionScope` and `outboundSendScope_`), and cross-scope `scope_` ↔ `callbackStrand_` / `activeCallbacksScope_` (`[r10-4e]`); **R10-2** live `Runtime::manual()` premature `Router::stop()` / `~Router()` return + ASan `heap-use-after-free` because `drainCallbackStrand()` skipped `responseCallbackPumpScope_.join()`; **R10-3** recursive re-entrancy and O(N) stack growth in `tryPumpPendingResponseCallbacksNonBlocking()` / `pumpPendingResponseCallbacks()` when `responseCallbackPumpScope_.isCurrentThreadActive()`; **R10-4** missing regression tests for `R8-4` and `R9-3`. All four were fixed at root cause in `dfae204`: **R10-1** unified all six Level-2 protocol gates behind `isCurrentThreadHoldingProtocolGate()` across `stop()`, `destroy()`, `stopOutboundRequests()`, and `waitForActiveCallbacks()`, unified Level-1 callbacks/handlers under `allCallbacksScope_` for mutual-join deadlock freedom, and removed dead `callbackQueuedScope_`; **R10-2** joined `responseCallbackPumpScope_` after `runtime_->poll()` in `drainCallbackStrand()`; **R10-3** returned immediately from `tryPumpPendingResponseCallbacksNonBlocking()` and `pumpPendingResponseCallbacks()` when `responseCallbackPumpScope_.isCurrentThreadActive()` (non-re-entrant, O(1) stack depth); **R10-4** added regression tests for `R8-4`, `R9-3`, `R10-1d`, `R10-2`, and `R10-3` in `tests/jsonrpc_router_model_test.cpp`. All `51/51` `run_r10.py`, `36/36` `run_r9.py`, `9/9` `run_r9_w2.py`, `24/24` RT+RTR suites, and fresh `evidence-m2-dfae204/` records pass cleanly above.

**Round 11** (`.mydocs/plans/concurrency-model/m2-spot-check-round11.md`, unedited), on `3a14354` (code `dfae204`). Verdict: **MISMATCH** with five executed defects (`R11-1`..`R11-5`): four deadlocks or uses after free between the callback gates and the protocol gates, and one data race on protocol state that `poll()` and a public method touched on a manual runtime. `ad57218` fixed them with regression tests; `24/24` RT+RTR suites, `39/39` `run_r11.py`, `51/51` `run_r10.py`, `36/36` `run_r9.py`, `9/9` `run_r9_w2.py` and `33/33` `run_r7.py` passed. No evidence directory was taken at `ad57218`: the owner chose the simplification in F.5 instead of a twelfth round.

### F.5 Router simplification (2026-12-08)

Decision D16, deviation DEV-4. Commits: `465c559` (router core, tests, headers, changelog, allow-list), `8207b1d` (one test), `d205347` (unused runtime accessors removed; this commit also carries the plan edits for section 6.6, DEV-4 and D16).

**Why the strand-confined core did not converge.** The public router methods are synchronous: `dispatchResponse()` returns whether a request matched, `stop()` returns when everything is done. With the state confined to a strand, each such method had to wait for the strand from any thread: from the strand itself, from inside a callback, on a manual runtime, and after the runtime had stopped. Each case got a gate of its own, and two gates could wait for each other. At `ad57218` the core had 17 `AsyncScope` members, two strands and four atomic flags, and every round found another pair.

**Model at `465c559`.** The comment above `Router::Core` in `src/jsonrpc/router.cpp` states the same rules.

| Rule | What it replaces |
|---|---|
| One mutex guards all protocol state. No user code, no completion and no wait runs under it; the only calls made under it are the scope's own lock and arming or cancelling a timeout timer. User objects are held by shared pointer and released after unlocking | the protocol strand, the synchronous strand calls, the pending protocol-op queue, the manual-runtime exclusion |
| One `AsyncScope` is the only thing the core waits on, in one function (`quiesce()`). A thread holds a frame while it runs user code or delivers a completion. At `465c559` a completion delivered through a `Responder` or for a refused request held none (finding R12-1, closed in F.6) | 17 scopes joined in a fixed order |
| Work enters its frame first and reads the stop flags second; `stop()` sets the flags first and waits second | closing each gate separately |
| One ordered queue for response and progress callbacks, owned by the core. When no thread of the handler executor will come (the executor has stopped, or the runtime is manual), the waiting thread drains it; once the executor has stopped, so does the thread that queues the next callback | the callback strand, the lock-free pending list and its pump |
| Work posted to an executor carries weak references only. The one exception is the work that parks a blocking thread on a legacy handler's pending future (DEV-2) | leases held by queued handlers and sends |
| A request that is refused completes inside the call that made it | admission on the strand |

Two threads that stop the router from inside a handler or callback cannot wait for each other: both wait in `AsyncScope::join()` of the same scope, and `join()` does not wait for frames of threads that are joining it.

`src/jsonrpc/router.cpp` went from 3263 to 2107 lines.

**Behaviour that changed against `ad57218`.** All of it concerns API that is unreleased or internal (`mcp::detail::Completion`).
- A refused `dispatchInbound()` or `asyncSendRequest()` completes its `Completion` before the call returns. Before, the completion ran on the protocol strand.
- `abortAllInboundRequests()` no longer starts the handlers of requests it has failed.
- `stopOutboundRequests()` waits like `waitForActiveCallbacks()`.
- On a manual runtime a request is admitted when the call is made, not at the next `poll()`. The sender and the handler still run in `poll()`.
- The handler and sender setters take effect after `Runtime::shutdown()`. Before, they were dropped silently.

**Known limit.** `stop()` returns once no other thread is inside a call to the router. Every call holds a frame for a moment, also a call that is refused, and a refused `sendRequest(..., callback)` queues a callback that `stop()` waits for. Threads that keep calling a stopped router therefore keep `stop()` waiting (finding R12-2, see F.6). Whether the strand version had the same limit was not measured.

**Allow-list.** 272 enforced matches across 117 entries. The one new entry is `src/jsonrpc/router.cpp` `mutex: 1` (D16). `src/runtime/runtime_io_access.hpp` now declares three functions (`isIoStopped`, `isHandlerStopped`, `runningInHandlerThread`); `runningInIoThread` and the two functions that pumped an executor from inside a wait are gone.

**Records.** Saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-m2-d205347/` (taken at `d20534752de5ff02d344e537a27f5215bc6eceda`, `dirty: false`; only this plan update commit follows). They supersede F.3.

| Check | Result |
|---|---|
| macOS Release (`build/cm`), ASan+UBSan (`build/cm-asan`), TSan (`build/cm-tsan`), auth-off (`build/cm-authoff`) | all four built before their suites ran; the build output was not saved |
| macOS Release full gating suite (`ctest -LE "cm_prefix"`) | 124 of 124 pass (152 s) |
| macOS ASan+UBSan full gating suite | 124 of 124 pass (114 s) |
| macOS TSan full gating suite | 124 of 124 pass (94 s, 0 TSan warnings) |
| macOS auth-off lane (`-LE "cm_prefix" -E "^mcp_sdk_test_conformance_authorization$\|^mcp_sdk_test_auth_oauth_client$"`) | 103 of 103 pass (139 s) |
| `run_checks.py` and the 8 Python tooling unit-test suites | 7 of 7 checks pass; 264 unit tests pass |
| Pre-RTR falsification (`pre-rtr-falsification.log`, copied from `evidence-m2-dfae204/`) | unchanged: the 9 activated `GAP` router scenarios fail or crash before RTR |
| macOS isolated scenarios (`L1-cm-isolated-macos`, `--verify`) | 186 run: all 79 active pass; all 107 `prefix` fail (101) or crash (6). Same result per scenario as at `dfae204`. The capture script printed exit status 0 for `--verify`; the status is not in the saved log |
| macOS L6 TSan isolated scenarios (`L6-cm-isolated-tsan-macos`, `--verify`) | 4 `prefix` run, all 4 fail as expected. Exit status 0, not in the saved log |
| L8 200× TSan soak (`soak-tsan-rt-rtr-200x.log`, the 8 RT+RTR suites) | 1600 of 1600 runs pass (758 s, 0 TSan warnings; 1648 s at `dfae204`) |
| L9 full benchmark (`bench-macos-d20534752de5ff02d344e537a27f5215bc6eceda.json`) | 8 scenarios, 0 background errors (the record has no count of failed requests). See the table below |
| Linux GCC 14 (`ubuntu:24.04` container): full build and full gating suite | built, output not saved; 124 of 124 pass (116 s) |
| Linux GCC 14: isolated scenarios (`L1-cm-isolated-linux-gcc14`) | 186 run: all 79 active pass; 106 `prefix` fail (100) or crash (6); 1 `prefix` passes on libstdc++ (`GAP-P-806`, as before) |

Benchmark at 64 concurrent requests, against `dfae204` on the same machine:

| Scenario | req/s at `dfae204` | req/s at `d205347` | p50 ms at `dfae204` | p50 ms at `d205347` |
|---|---|---|---|---|
| stdio `ping` | 32804 | 97470 | 1.857 | 0.663 |
| stdio `tools/call` | 26764 | 55726 | 2.330 | 1.157 |
| HTTP `ping` | 5479 | 6508 | 11.472 | 9.726 |
| HTTP `tools/call` | 5241 | 5886 | 11.959 | 10.778 |

**Two tests outside the router changed or failed during this work.**
- `tests/server_test.cpp` ("Server tools/call task augmentation returns deferred result and enforces auth binding") read the outbound messages right after `tasks/result` returned. The task worker stores the result first and sends `notifications/tasks/status` second, so the check raced the worker. It failed once under ASan now that `dispatchRequest()` no longer hops through a strand. `8207b1d` makes the test wait for the notification.
- `mcp_sdk_test_runtime_limits` ("Task store enforces ttl and per-auth-context concurrency limits") failed once in 5 repeats of the Release suite at `--parallel 8`: its first task has a ttl of 10 ms and had expired before the second was created. The test does not use the router. It is not changed here.

**Reviewer reproducers of rounds 3 to 11**, run at `d205347` on Release, ASan+UBSan and TSan. Every result is the same on all three builds.

| Suite | Runs passed at `ad57218` | Runs passed at `d205347` |
|---|---|---|
| `run_r3.py`, `run_r3_deep.py`, `run_r4_verify.py`, `run_r6.py` | 54, 18, 9, 30 (all) | 54, 18, 9, 30 (all) |
| `run_r7.py` | 33 of 33 | 24 of 33 |
| `run_r8.py` | 33 of 36 | 24 of 36 |
| `run_r9.py`, `run_r9_w2.py`, `run_r9_verify.py` | 36 of 36, 9 of 9, 12 of 15 | 33 of 36, 6 of 9, 9 of 15 |
| `run_r10.py` | 51 of 51 | 36 of 51 |
| `run_r11.py` | 39 of 39 | 39 of 39 |

The 48 failing runs are 16 tags on three builds:
- **Twelve tags no longer describe a state the router can be in**: `r7-2a`, `r7-2b`, `r7-2c`, `r8-1b`, `r8-1c`, `r8-4a`, `r9-7`, `w3`, `v5`, `r10-2a`, `r10-3a`, `r10-3b`. Each hands `dispatchInbound()` a `Completion` without an executor for a request the router refuses (unknown method, or a handler executor that throws on post), and that completion blocks until the test's own thread releases it after `dispatchInbound()` has returned. The strand version ran the completion on the I/O thread. Now the refusal completes inside the call, so the test thread waits for itself. The defects these tests were written for sat in the gates that no longer exist.
- **Two tags inject a fault where no code runs any more**: `r10-5a` and `r10-5b` make the handler executor throw only when it is posted to from the I/O thread, where admission used to run. All requests complete (1680 of 1680 and 1000 of 1000); the tests fail on their own requirement that at least one throw was injected.
- **Two tags failed before**: `r8-0a` and `v1` (defects of the scripts, recorded in rounds 9 and 10).

Coverage that replaces the twelve tags, in `tests/jsonrpc_router_model_test.cpp`:
- "a completion that another thread delivers is waited for by stop, and two stopping deliveries do not wait for each other": `stop()` waits for a completion that `dispatchResponse()` is delivering on another thread; a completion and a response callback that both stop the router return, while the runtime runs and after its shutdown, with `stop()` and with `stopOutboundRequests()`.
- "R7-1/R7-3": a second `stop()` waits for the completions the first one is delivering.
- "(e) R9-3": the handler executor throws on the thread that calls `dispatchInbound()`; all 16 requests complete and no handler runs.

**Spot-check.** Round 12 reviewed `d205347` and this section. Section F.6 records its findings and what was done about each.

### F.6 Round 12 and what was done about it (2026-12-08)

Commits: `3b97def` (router, its tests and headers, changelog, allow-list wording, the corrections to this plan, the report), `48f507a` (one `const` that clang-tidy asked for), `6209ba8` and `501228d` (two races in tests, found by the Linux lane; see below), `c027cfa` (the timer of `3b97def` withdrawn after the bounded check; see below).

**Round 12** (`.mydocs/plans/concurrency-model/m2-spot-check-round12.md`, unedited) reviewed `d205347`. Verdict: MISMATCH. It is the first round that found no use after free, no data race and no deadlock between router threads. The reviewer ran about 700 fresh adversarial runs on Release, ASan+UBSan and TSan, confirmed the reproducer table of F.5 tag by tag, and rebuilt its twelve refused-completion tags with admitted requests (72 of 72 runs pass). It reported eleven items.

| ID | Finding | What was done |
|---|---|---|
| R12-1 | `stop()` and `~Router()` returned while a completion that was delivered through a `Responder`, or for a refused request, was still running | Fixed. Every completion is delivered inside a frame (`completeWith()`) |
| R12-2 | Threads that keep calling the router keep `stop()` waiting; the known limit named one method only | Documented, not changed. Closing R12-1 means that a refused call holds a frame while its completion runs, so `stop()` waits for the calls that are in progress. `router.hpp` (`stop()`), the comment above `Router::Core` and the known limit in F.5 say so. A bound would need per-frame sequence numbers in `AsyncScope` |
| R12-3 | On a manual runtime a pending legacy future blocked `poll()`, `waitForActiveCallbacks()` and `stopOutboundRequests()` | Fixed for the two waiting functions: they no longer poll (R12-4), so they no longer wait for a user's future. Documented, not changed, for `poll()`: it waits for a pending legacy future as at `d205347`, which is how every blocking hook behaves on a manual runtime. `router.hpp`, `handler_types.hpp` and DEV-2 say so and point to `AsyncRequestHandler`. A 1 ms timer that looked at the future again was tried in `3b97def` and withdrawn after the bounded check (below) |
| R12-4 | On a manual runtime `quiesce()` polled from inside `poll()`; handlers that wait for the router nested until the stack overflowed | Fixed. `quiesce()` never drives the runtime. On a manual runtime it runs the queued callbacks on the calling thread; work that is posted and not yet polled holds no frame and sees the stop flags when it runs |
| R12-5 | A legacy outbound id that was still in flight was accepted again after 65,536 newer ids and displaced the first request (present since RTR) | Fixed. An id that is in flight is refused in every mode |
| R12-6 | After `Runtime::shutdown()` a `Completion` that is bound to another, live executor runs on the calling thread | Documented, not changed. The router cannot tell a completion bound to its own stopped runtime, which would be dropped, from one bound elsewhere. `router.hpp` and `completeWith()` say so. `Completion` is internal (`mcp::detail`) |
| R12-7 | "Posted work carries weak references only" was false for the DEV-2 post | Changed and documented. A `Responder` now refers to the core weakly, so one that user code keeps holds nothing back. The work that parks a blocking thread on a legacy future holds the core on purpose: without it, destroying the runtime waits for the user's future. The reviewer's `a6a` reproducer showed that while the weak reference was being introduced. DEV-2 says so |
| R12-8 | The threading documentation differed from the code: callbacks after shutdown, the sender for a late `tasks/cancel`, callbacks nested in a handler that waits | Corrected in `router.hpp`, `handler_types.hpp` and `CHANGELOG.md` |
| R12-9 | "Leaf lock, no post under it" was not literally true: the scope's own lock and the arming and cancelling of a timer run under the mutex | Wording corrected in the comment above `Router::Core`, in section 6.6, in DEV-4 and in the allow-list justification |
| R12-10 | Record rows without a file behind them; two weak tests | The rows of F.5 now say what the files show. The records below save the build output and every exit status (`capture-status.log`). The always-true `CHECK` bounds the report count; the comment of "(e) R9-3" no longer claims a race |
| R12-11 | Observations | A response that overtakes the posted send now cancels that send. A waiting thread no longer runs a second handler on a manual runtime (R12-4). Unchanged, by design: requests wait for `stop()` on an adopted handler context that is stopped while I/O runs; a timeout admitted before `Runtime::shutdown()` completes at `stop()`; `dispatchRequest()` counts its handler as started at admission; a callback that cannot be queued for lack of memory runs out of order |

**Behaviour that changed against `d205347`.** All of it concerns unreleased or internal API.
- `stop()` and `~Router()` wait for completions that are delivered through a `Responder` and for refused requests.
- On a manual runtime `stop()`, `stopOutboundRequests()` and `waitForActiveCallbacks()` do not poll. Queued callbacks run on the calling thread.
- A `Responder` that is kept after `~Router()` does nothing and holds nothing.

**Tests added** in `tests/jsonrpc_router_model_test.cpp`:
- "router: stop waits for a completion delivered through a Responder or for a refused request" (R12-1).
- "router: an outbound request id that is still in flight is refused however many ids were used since" (R12-5).
- "router: a legacy handler's deferred future is answered", on a threaded and on a manual runtime (added after the bounded check; it replaces the test of the withdrawn timer).
- "router: on a manual runtime handlers that wait for the router's callbacks run one after the other" (R12-4).
- "router: a Responder that outlives the router does not keep the runtime alive" (R12-7).

**Reviewer reproducers**, run on Release, ASan+UBSan and TSan on the tree that became `3b97def`. The commits up to `501228d` change one `const` in the HTTP server and two test files. Logs: `evidence-m2-c027cfa/reproducers-3b97def/`. The reproducers run after `c027cfa` are listed under the bounded check below; their logs are in `evidence-m2-c027cfa/reproducers-c027cfa/`.

| Suite | Runs passed at `d205347` | Runs passed at `3b97def` |
|---|---|---|
| `run_r3.py`, `run_r3_deep.py`, `run_r4_verify.py`, `run_r6.py`, `run_r11.py` | all (54, 18, 9, 30, 39) | all, unchanged |
| `run_r7.py`, `run_r8.py`, `run_r9.py`, `run_r9_w2.py`, `run_r9_verify.py`, `run_r10.py` | 24 of 33, 24 of 36, 33 of 36, 6 of 9, 9 of 15, 36 of 51 | unchanged: the same 16 tags fail, for the reasons given in F.5 |
| `run_r12.py --runs 3` (67 tags, 603 runs) | not run as one suite | 574 of 603 |

The 29 failing runs of `run_r12.py` are four tags:
- `r12-a21` (9 runs) records R12-6, which is documented and unchanged.
- `r12-a15` (9 runs) expects the runtime to expire while the DEV-2 post is queued. The post holds the core on purpose (R12-7).
- `r12-a6b` (9 runs) records that `poll()` waits for a pending legacy future on a manual runtime (R12-3, documented). While the timer existed it failed on another check instead: it expects the response without polling again.
- `r12-a1-storm-dispatchRequest` (2 of 3 TSan runs) is R12-2.

The tags of R12-1, R12-3 (`a6c`), R12-4, R12-5 and the manual-runtime observation (`a9a`, `a9b`, `a6c`, `a22`, `a22b`, `a11`, `a13`) pass in all 9 runs each.

**Records.** Saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-m2-c027cfa/` (taken at `c027cfae24b6f234ac6fcf7efc054771a7f9af6f`, `dirty: false`; only this plan update commit follows). They supersede the records of F.5. `capture-status.log` holds the commit, the dirty count before and after, and the exit status of every step. A first set was taken at `501228d`; the bounded check (below) confirmed it row by row, and it was replaced by this set after the timer was withdrawn.

| Check | Result |
|---|---|
| macOS builds: Release (`build/cm`), auth-off, ASan+UBSan, TSan (`build-macos-*.log`, incremental) | exit 0 in all four; no warning or error line in the saved output |
| macOS Release full gating suite (`ctest -LE "cm_prefix"`) | 124 of 124 pass (150 s) |
| macOS ASan+UBSan full gating suite | 124 of 124 pass (107 s) |
| macOS TSan full gating suite | 124 of 124 pass (102 s, 0 TSan warnings) |
| macOS auth-off lane | 103 of 103 pass (129 s) |
| `run_checks.py` and the 8 Python tooling unit-test suites | 7 of 7 checks pass; 264 unit tests pass |
| Pre-RTR falsification (`pre-rtr-falsification.log`, copied from `evidence-m2-d205347/`) | unchanged |
| macOS isolated scenarios (`L1-cm-isolated-macos`, `--verify`) | 186 run: all 79 active pass; all 107 `prefix` fail (101) or crash (6); `--verify` exits 0. Same result per scenario as at `d205347` |
| macOS L6 TSan isolated scenarios (`L6-cm-isolated-tsan-macos`, `--verify`) | 4 `prefix` run, all 4 fail as expected; `--verify` exits 0 |
| L8 200× TSan soak (the 8 RT+RTR suites) | 1600 of 1600 runs pass (1046 s, 0 TSan warnings) |
| Linux GCC 14 (`ubuntu:24.04` container): incremental build | exit 0; no error line, no warning line other than deprecation warnings |
| Linux GCC 14: full gating suite | 124 of 124 pass (114 s) |
| Linux GCC 14: the two corrected tests, 50 times each (`ctest-linux-gcc14-fixed-tests-50x.log`) | 100 of 100 runs pass |
| Linux GCC 14: isolated scenarios (`L1-cm-isolated-linux-gcc14`) | 186 run: all 79 active pass; 106 `prefix` fail (100) or crash (6); 1 `prefix` passes on libstdc++ (`GAP-P-806`, as before), which is why `--verify` exits 1. Same result per scenario as at `d205347` |
| L9 full benchmark (`bench-macos-c027cfae24b6f234ac6fcf7efc054771a7f9af6f.json`) | 8 scenarios complete, 0 background errors. In the capture at `501228d` the benchmark ran straight after the isolated HTTP scenarios and failed its last scenario with `EADDRNOTAVAIL`: it opens one connection per request and the loopback ports had not drained (`bench-macos-first-run-port-exhaustion.txt`). It now runs before the HTTP lanes |

Benchmark at 64 concurrent requests, against `d205347` on the same machine. Two earlier runs gave 6299 and 6197 req/s (`48f507a`) and 5923 and 5526 req/s (`501228d`) for the two HTTP scenarios, so the differences are within what two runs differ by.

| Scenario | req/s at `d205347` | req/s at `c027cfa` | p50 ms at `d205347` | p50 ms at `c027cfa` |
|---|---|---|---|---|
| stdio `ping` | 97470 | 103121 | 0.663 | 0.612 |
| stdio `tools/call` | 55726 | 58037 | 1.157 | 1.079 |
| HTTP `ping` | 6508 | 6019 | 9.726 | 10.352 |
| HTTP `tools/call` | 5886 | 5468 | 10.778 | 11.462 |

**Two test races that the Linux lane found.** Both are in tests, neither in the SDK. The failed runs are kept in `evidence-m2-c027cfa/linux-flaky-runs/`.
- At `48f507a`, `mcp_sdk_test_coverage_server` ("coverage: modern tasks/cancel drives the 2026-07-28 observer branch through the registry") failed its wait and then ran into the ctest timeout. `BlockUntilReleased::release()` set its flag without the mutex, so a tool handler between its predicate check and its wait missed the wakeup; `~Server` then waited for that worker. The cause is read from the code; the failure was not reproduced on demand. `6209ba8` sets the flag under the mutex.
- At `6209ba8`, `mcp_sdk_test_runtime` ("runtime: concurrent shutdown and concurrent execute drain all queued completions…") counted 0 and 1943 dropped completions instead of 2000. The test released the thread that blocks the queue before `Runtime::shutdown()` was certain to have begun; released first, that thread ran the queue. `501228d` makes this test and two tests with the same pattern wait for `isShutdown()`, and replaces an always-true count with "every completion is delivered once".
- In the two failed runs, `prefix` scenarios of the HTTP server ended differently than at `d205347`: at `48f507a` `GAP-P-312` crashed instead of failing and `GAP-P-314` passed; at `6209ba8` `GAP-P-312` crashed again. They belong to package HSV, which is not implemented, and vary between runs; the runs at `501228d` and `c027cfa` match `d205347`.

**Bounded check of these fixes** (decision D18; `.mydocs/plans/concurrency-model/m2-fix-check-round12.md`, unedited) reviewed `501228d`. Verdict: OPEN. It confirmed every row of the records above against the files, found R12-1, R12-4, R12-5, R12-7, R12-8 and R12-10 closed and R12-2, R12-6, R12-9 and R12-11 documented where this section says, and found one new blocking defect, in the timer that `3b97def` had introduced for R12-3.
- **ND-1 (hang).** With enough pending legacy futures on a manual runtime, `poll()` never returned. Each future had its own 1 ms timer, re-armed from its handler, and `io_context::poll()` also runs timers that expire while it runs; once a pass over the timers took 1 ms, the passes never ended (from 20000 futures on Release, 5000 on ASan+UBSan, 1000 on TSan).
- **Three remarks on the same timer.** A `std::launch::deferred` future was never answered on a manual runtime. A timer that was armed when the router stopped kept the runtime's state alive unless the runtime was polled again. Letting go of a `std::async` future blocks until its task ends.
- **What was done.** The timer is withdrawn. On a manual runtime the pending future is awaited inside `poll()` again, as at `d205347`, and that is documented (R12-3 above, DEV-2). This removes ND-1, the deferred-future regression and the leak. The third remark is how `std::async` futures behave and is unchanged. The task that waits holds nothing on a manual runtime, so one that is never polled keeps nothing alive.
- **Two further remarks taken.** `router.hpp` now says that only a handler on a handler thread or on a manual runtime runs the queued callbacks itself, and that `dispatchRequest()` on a threaded runtime starts its handler when it admits the request.
- **Reproducers after the change**, on Release, ASan+UBSan and TSan. `run_r12.py --runs 3`: 574 of 603, the four tags named above. The reviewer's 26 new tags (`fixcheck_r12.cpp`): the tags that do not involve a pending legacy future on a manual runtime pass in every run. Four tags (`fc-c1`, `fc-c2`, `fc-c4`, `fc-d3`) poll a manual runtime while a legacy future is pending and fulfil it from the polling thread; they were written for the timer and now wait in `poll()`, which the thread samples show (`Runtime::poll → consumeLegacyFutureIntoResponder → future::get`). Of the extra tags, the deferred future (`fc-c5`) is answered on both runtimes in 9 of 9 runs and `fc-c6`, `fc-c6b` pass; `fc-c7` asks whether `poll()` returns with futures pending and was not run again.

**Decision for package CLI**, by the owner on 2026-12-08: the client holds its state like the simplified router (one lock that is never held while user code runs, one place that waits, a handle over a shared core), not on a strand (decision D17).

## Appendix G: M3 record — CLI, HCL, STD client half (2026-12-10)

Branch `rt/work`, on top of the M2 record (`1e9a01b`). Commits `303aa6f..bd721d6` (40) implement packages **CLI** and **HCL** and the client half of **STD**, which close together (section 10). Nothing is pushed.

**State.** The three effects that section 12 names for gate M3 are active scenarios and pass on every lane: 100 clients change the thread count by zero (`CM-P-069`), a client stops and is dropped step by step on a manual runtime (`CM-P-060`), and a timed-out HTTP request is cancelled while its exchange is still open (`CM-P-100`). Gate M3 is **not closed**. Ten independent checks reviewed the work (G.4). Nine ended OPEN, the tenth among them: its finding is fixed and its reproducers pass, but no reviewer has seen that fix or the commit after it. What closes the gate is a question for the owner (G.6).

### G.1 Packages, closed rows and scenarios

**CLI** (`db71534`, `4968116`, `4c40777`, `7bd69fe`, `b75ff39`, `81213c2`, `c9b8413`, `f7a7563`, `1d887a7`, `165f453`; two router additions in `303aa6f`):
- `Client` is a handle over a shared `Client::Core` (decision D17). The core keeps its state behind one mutex, which is not held while code of the application runs.
- A client owns no thread and no pool. Gone: both pools, `SubscriptionWorker`, `DeferredClientReaper`, `ClientOwnedThreadGuard` and the thread roles, `stopMutex_`, the 10 ms polling loop, `Client::waitForDeferredDeletions()`.
- `sendRequest()` and `sendRequestAsync()` are completion chains, and so are the `server/discover` probe and a `subscriptions/listen` stream: no thread waits per request or per stream. The typed methods block their caller, as section 6.7 says.
- Handlers of the peer's requests run on the handler executor. Notification handlers, response callbacks, the handlers of listen streams and the error reporter run one at a time, in wire order, in the router's ordered callback queue. With `HandlerConcurrency::kSerial` the request handlers run in that queue too.
- `stop()` is legal on every thread and never throws `std::logic_error`. Dropping the last handle stops the client on that thread. `stop(timeout)` gives up waiting for a call into the application (D21).
- `Session` publishes its negotiated state as immutable values (G-15). After an `initialize` that got no answer, every later request fails at once (G-23, D19/Q9).
- `Transport::asyncSend()`, with a default that calls `send()`.

**HCL** (`0ccd608`, `bc06309`, `ff22321`, `7f922a5`, `ebcb4e3`, `6801ad1`):
- `HttpClientRuntime::asyncExecute()`: an exchange is one chain on a strand of the runtime's I/O executor with one deadline timer. No thread and no private `io_context` per exchange. `execute()` waits on the calling thread.
- `StreamableHttpClient`: send, listen, resume and terminate are operations made of steps, and exchanges run side by side. The transport has no listen thread. The GET listen loop is a chain with a retry timer; it starts again after a failure, after re-initialisation and after `stop()` and `start()`.
- `stop()` is bounded: the session DELETE gets `sessionTerminationTimeout`.
- `reconnectDelay` chooses the pause of the listen loop.
- `Transport::closeStreams()` and `closeRequestStream()` are removed. On 2026-07-28 the SDK's HTTP transport cancels a `subscriptions/listen` by ending its response stream.

**STD, client half** (`73c922a`):
- `StdioSubprocess` on POSIX: own close-on-exec pipes, reads and writes that do not block, a wake that ends every wait, no SIGPIPE, no stderr thread. The last 64 KiB of stderr are kept (D19/Q7).
- The client transport has one thread. It reads the child's output and runs no code of the application (`runtime::detail::ReaderThread`). `stop()` no longer waits for the end of the child's output.
- `mcp::detail::InboundLoop` is removed.
- Windows keeps blocking streams and the stderr thread.

**Scenarios.** 76 became active: 24 `CM` scenarios that were planned, 12 new ones for the stop table (`CM-P-110` to `CM-P-121`, G.4) and 40 `GAP` scenarios that were `prefix`. 11 were retired with what they tested: `GAP-N-401`, `GAP-P-406`, `GAP-P-407` (`InboundLoop`), `F1-N-890` (`waitForDeferredDeletions()`), and by decision D19 `GAP-P-230`, `GAP-P-231` (Q3), `GAP-N-703`, `GAP-N-704` (Q4), `GAP-N-706`, `GAP-P-706` (Q5) and `GAP-N-708` (Q6). In the packages GAP and CM the registry went from 79 active, 111 `prefix` and 60 planned scenarios to 153, 63 and 36. Two client scenarios stay planned: `CM-P-062` (the version-mismatch retry on a manual runtime) needs a second stateless revision, which the SDK does not know, and `CM-P-014` needs a server on an adopted context. Rows `CM-09` and `CM-11` have all their scenarios active and are `required` in `tests/extensions/rows.json` from this commit on.

**Gap rows.** Scenario ids without the `GAP-` prefix.

| Row | After M3 | Scenarios | What changed |
|---|---|---|---|
| G-03 | closed | P-201, P-202, P-204, P-205 activated | Exchanges run side by side. `serializeExecutorCalls` concerns a `RequestExecutor` of the application only; its calls take turns, and no lock is held across an exchange |
| G-10 | closed | P-215, P-216 activated | The listen loop starts again after a failure, after re-initialisation and after `stop()` and `start()`. A 405 ends it (D19/Q1) |
| G-11 | closed | N-401, P-406, P-407 retired | `InboundLoop` is removed |
| G-12 | closed | P-210 activated | `stop()` gives the session DELETE `sessionTerminationTimeout` and joins no thread |
| G-15 | closed | N-402, N-403 activated | Negotiated state is published as immutable values; client and server share `Session` |
| G-23 | closed | P-409 activated | After an `initialize` without an answer every later request fails at once (D19/Q9) |
| G-29 | closed | N-201, P-225 activated | No lock is held across an exchange. A POST that gets 404 bumps the listen epoch, so a GET of the ended session installs nothing |
| G-32 | client side answered by D19/Q3 | P-230, P-231 retired | Replacing an availability callback and `clearHook` keep waiting for a call in progress. The thread-identity checks are unchanged (HSV) |
| G-36 | closed | N-701, P-701 activated | The core is shared whoever owns the `Client` |
| G-37 | closed | N-702, P-702 activated | A cancellation that cannot be sent still ends the stream on the client's side and is reported |
| G-41, G-43, G-45 | answered by D19 (Q4, Q5, Q6) | N-703, N-704, N-706, P-706, N-708 retired; N-705, P-708 stay active | Only `stop()` waits for a running handler; dropping the last `ClientSubscription` leaves the subscription open; a round has no deadline of its own |
| G-53 | closed for the transport | P-956 activated | The session DELETE and its token request are bounded by `sessionTerminationTimeout`. The built-in discovery fetcher (AUX) is unchanged |
| G-58 | closed | P-001, P-002 activated | `stop()` ends a write in progress. A send writes what the child takes at once; the blocking executor waits for a child with a full pipe |
| G-59 | closed | P-003, P-004, P-005 activated | Close-on-exec pipes. `stop()`, `waitForExit()` and `shutdown()` do not wait for the end of the child's output |
| G-60 | closed | P-710 activated | Handlers no longer run on the thread that reads, so no reader is parked on a future when `stop()` joins it |
| G-61 | closed | P-006 activated | A write to a child that closed its stdin fails with an error instead of SIGPIPE |
| G-62 | closed | N-001, P-007 activated | No stderr thread on POSIX |
| G-65 | closed | P-009 activated | A message over the size limit ends the transport and every request in flight with an error |
| G-66 | closed by reading | none, as at T0 | One mutex guards the transport's current run |
| G-68 | closed | P-010 activated | The last 64 KiB of stderr are kept (D19/Q7) |
| G-69 | closed | N-712, P-712, P-713 activated | A `sendRequestAsync` callback that is pending at `stop()` is called once, with an error (D19/Q12) |
| G-70 | closed | N-711 activated | The probe is a queue of waiting calls; no thread-identity check |
| G-80, G-81, G-82 | closed | their cells of the teardown matrix pass (below) | The token wrapper asks for no context after a call that stopped the client. A later `stop()` joins the one that is stopping the client. The core is shared, and what the transport posts refers to it weakly |
| G-04 | client side closed | P-411 activated; P-401, P-402, P-403 stay `prefix` | A client's handler may wait for the peer. The three that are left use the stdio server runner or the attach-mode transport (M4) |
| G-44 | client side closed | N-707 activated; N-805 stays `prefix` | `client.hpp` says what `cancelSubscription` does. The registry comment is SRV's |
| G-52 | transport side closed | P-954, P-955 activated; P-953 stays `prefix` | The DELETE of `stop()` and a cancel no longer wait without a bound for a token. The provider that waits on itself is AUX's |
| G-67 | client half closed | N-004 activated; N-005 stays `prefix` | `stdio_subprocess.hpp` no longer calls its query methods thread-safe |
| G-28, G-63, G-64, G-72, G-73, G-77 | open | `prefix`, or `prefix` cells of the matrix | Server half of STD (M4) |

Three contract scenarios of row G-31 (H0, REL) became active as well (`GAP-N-606`, `GAP-N-607`, `GAP-N-608`): what they state holds now that handlers run on the handler executor.

**Teardown matrix.** `cells_client.json` went from 52 passing and 210 `prefix` cells to 262 passing and none `prefix` (332 are not applicable, as before). Every applicable client cell passes on Release, ASan+UBSan and TSan. The gating case `CM-P-701` runs 334 cells in one process (48 router, 24 server, 262 client). `CM-P-702` stays `prefix`: 230 server cells are left for M4.

**Tests removed or rewritten.** `removed-test-map.md`, section "M3 outcome", says what was done with every row of CLI, HCL and STD (client half).

### G.2 Public API, policy allow-list and private interfaces

**Public headers** (Appendix C has the rows).
- Added: `Transport::asyncSend`; `Client::stop(std::chrono::milliseconds)`; `jsonrpc::HandlerConcurrency` with `SessionOptions::handlerConcurrency` and `RouterOptions::handlerConcurrency`; `Router::sendRequestInline`, `failOutboundRequest`, `queueCallback`, `queueNotification`, `stopInboundRequests` and `waitForActiveCallbacks(timeout)`; `Session::handleInitializeResponse(response, onInitializedSent)`; `HttpClientRuntime::asyncExecute`; `reconnectDelay` and `sessionTerminationTimeout` on `StreamableHttpClientOptions` and `HttpClientOptions`; `detail::AsyncScope::joinUntil`.
- Removed: `Client::waitForDeferredDeletions()`, `Transport::closeStreams()` and `closeRequestStream()` (all three existed only in the withdrawn 0.3.0), and the installed header `mcp/detail/inbound_loop.hpp` (0.2.5). `client.hpp` no longer declares the client's private members, mutexes and pools.
- Behaviour that changed without a signature: the contract table of Appendix C and the sections Changed and Fixed of `CHANGELOG.md`.

**Allow-list.** 272 enforced matches in 117 entries at `1e9a01b`; 186 in 88 now.

| Package that removes the entry | Matches at `1e9a01b` | Matches now |
|---|---|---|
| CLI | 71 | 0 |
| HCL | 23 | 0 |
| STD | 19 | 4 (the stdio server runner) |
| keep | 11 | 34 |
| SRV, HSV, AUX | 52, 66, 30 | unchanged |

- The files of the client half held 99 matches and hold 23, all marked `keep`: 10 leaf mutexes, 5 lambdas that capture `this` and run before their function returns, 4 waits on a future and 1 condition variable in public blocking wrappers, and 3 threads (the reader of a stdio child; on Windows the two matches of the stderr reader). No `thread_pool`, `thread_local`, `.detach()`, thread-identity check or manual unlock is left there.
- Five entries are new or reworded and wait for the owner's approval (section 14): `src/client/client_core.hpp` mutex 1 (the client's state; the members moved out of the public header, which the check does not scan), `src/client/client_subscriptions.cpp` future_wait 2 (the wait of `Client::listen` for the acknowledgment, in place of a condition variable, two mutexes and two manual unlocks), `src/runtime/reader_thread.hpp` thread 1, and `src/transport/http/waiting_caller.hpp` mutex 1 and condition_variable 1 (the wait of `HttpClientRuntime::execute()` and of the synchronous `StreamableHttpClient` methods on the caller's thread).

**Private interfaces** (under `src/`, not installed): `Client::Core` (`src/client/client_core.hpp`); `transport::detail::HttpClientTransport` (`src/transport/http_client_transport.hpp`); `StreamableHttpClientAccess`, `HttpClientRuntimeAccess` and `WaitingCaller` (`src/transport/http/`); `posix_io` and `StdioSubprocessAccess` (`src/transport/`); `runtime::detail::ReaderThread` (`src/runtime/reader_thread.hpp`); `jsonrpc::detail::RouterAccess` (`src/jsonrpc/router_access.hpp`).

### G.3 Records

Saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-m3-bd721d6/` (taken at `bd721d64384566c8a61d60f5e42989fb59f72529`, no dirty path before or after any step; only this plan commit follows, which also sets the two `required` flags). `capture-status.log` holds the commit, the dirty count and the exit status of every step.

| Check | Result |
|---|---|
| macOS builds: Release (`build/cm`), auth-off, ASan+UBSan, TSan (incremental) | exit 0 in all four; no warning or error line in the saved output |
| `clang-format --dry-run` over `src`, `include`, `tests/concurrency` | 67 findings, all in `src/schema/validator.cpp` (66) and `src/server/detail/helpers.cpp` (1). M3 changed neither file |
| `run_checks.py` | 7 of 7 checks pass |
| Python tooling tests | 8 suites pass: 247 unit tests and the 18 checks of the namespace-layout script |
| macOS Release full gating suite (`ctest -LE "cm_prefix"`) | 140 of 140 pass (274 s) |
| macOS auth-off lane | 119 of 119 pass (261 s) |
| macOS ASan+UBSan full gating suite | 140 of 140 pass (215 s) |
| macOS TSan full gating suite | 140 of 140 pass (267 s, 0 TSan warnings) |
| macOS isolated scenarios (`L1-cm-isolated-macos`, `--verify`) | 210 run: all 149 active pass; all 61 `prefix` fail (59) or crash (2); `--verify` exits 0 |
| macOS L6 TSan isolated scenarios (`--verify`) | 6 run: the 4 active pass, the 2 `prefix` fail; `--verify` exits 0 |
| Teardown matrix, client cells (`run_cells.py --check`) | 262 of 262 on Release, on ASan+UBSan and on TSan (client-stdio 86, client-http-stateless 78, client-http-legacy 98); no mismatch |
| Stop table, each cell in a process of its own (`stop-table/`) | 1397 of 1397 on Release, on ASan+UBSan and on TSan, with the binaries of this capture |
| L8 200× TSan soak of the 11 client suites | 2200 of 2200 runs pass (2653 s, 0 TSan warnings) |
| L9 full benchmark (`bench-macos-bd721d6….json`) | 8 scenarios complete, 0 background errors; numbers below |
| Linux GCC 14 (`ubuntu:24.04` container): incremental build | exit 0; no error line, no warning line other than deprecation warnings |
| Linux GCC 14: full gating suite | 140 of 140 pass (526 s) |
| Linux GCC 14: isolated scenarios | 210 run: all 149 active pass; 60 `prefix` fail (58) or crash (2); 1 `prefix` passes on libstdc++ (`GAP-P-806`, as before), which is why `--verify` exits 1 |
| Reviewer reproducers of the ten checks (`reproducers/`) | 231 tags, one run per build: 683 of 693 runs pass. The other 10 are four tags that fail as before; see G.4 |

The soaked suites: `mcp_sdk_test_client`, `client_stateless`, `client_http_listen`, `client_model`, `http_client_model`, `stdio_model`, `transport_http_client`, `coverage_client`, `concurrency_gap_client`, `concurrency_gap_http_client`, `concurrency_gap_stdio_transport`. The stop table was not soaked. Each of its cells ran 18 times with the product code of `bd721d6` (8 times in plain macOS builds, 4 times each under ASan+UBSan and TSan, twice on Linux) and passed every time.

Benchmark at 64 concurrent requests, on the same machine as the T0 baseline (`evidence-d3119df/`) and the M2 record (`c027cfa`). The load average was 12 during the run.

| Scenario | req/s at T0 | req/s at M2 | req/s at `bd721d6` | p50 ms at T0 | p50 ms at M2 | p50 ms at `bd721d6` |
|---|---|---|---|---|---|---|
| stdio `ping` | 47185 | 103121 | 96212 | 1.277 | 0.612 | 0.667 |
| stdio `tools/call` | 37064 | 58037 | 54479 | 1.696 | 1.079 | 1.182 |
| HTTP `ping` | 5780 | 6019 | 18410 | 10.979 | 10.352 | 3.478 |
| HTTP `tools/call` | 5645 | 5468 | 17830 | 11.330 | 11.462 | 3.567 |

- With one request at a time, against T0: stdio `ping` 30909 → 29699 req/s and stdio `tools/call` 22447 → 21691 (4 % and 3 % less); HTTP `ping` 5520 → 6600 and HTTP `tools/call` 5452 → 5833.
- Thread budget of the benchmark process. The first client starts the shared runtime: 26 threads on this 16-core machine (2 I/O, 16 handler, 8 blocking), where a client had 5 threads of its own at T0. Destroying the client changes nothing (T0: its 5 threads ended). Initializing an HTTP client adds 0 threads (T0: 6). Initializing a stdio client adds 1, the reader of the child (T0: 7). The HTTP server runner still adds 21 of its own (M4).

### G.4 The checks of gate M3

Each check was made by a reviewer that had seen neither the implementation session nor the earlier reports. Its report is in `.mydocs/plans/concurrency-model/`, unedited. A blocking finding is a crash, a data race, a deadlock or stall, or a call into the application after `stop()` returned. The reviewer reproduced each one on Release, ASan+UBSan and TSan, except M3-5, which was read. Each finding in code got a regression test that fails without its fix; M3-3 was a wrong statement in a header.

| # | Report | Reviewed | Verdict | Blocking findings | Where they came from | Fixed in |
|---|---|---|---|---|---|---|
| 1 | `m3-spot-check.md` | `1d887a7` | OPEN | M3-1: a request of the peer that was taken in before `stop()` started its handler after `stop()` had returned. M3-2: the error reporter was called on I/O threads. M3-3: a wrong statement on how long the view of `selectedProtocolVersion()` lives. M3-4: work deferred after `Runtime::shutdown()` waited for `stop()`. M3-5: hooks of the application ran under two mutexes of the HTTP client | the rework | `4c21640` |
| 2 | `m3-fix-check.md` | `4c21640` | OPEN | N1: the legacy HTTP+SSE fallback stalled on a turn held by work that needed the thread it blocked | the fix of M3-5 | `56f5903` |
| 3 | `m3-turn-check.md` | `56f5903` | OPEN | T1: a synchronous call waited behind a call of the runtime that needed a thread of the blocking executor | the fix of N1 | `991dee4` |
| 4 | `m3-turns-final-check.md` | `991dee4` | OPEN | F1: a legacy send kept its turn and a blocking thread while its exchange waited for a blocking thread. F2: on `Runtime::manual()` a legacy send waited inside `poll()` for an exchange that only this `poll()` could run | F1: the fix of T1. F2: older | `38c5116` |
| 5 | `m3-last-check.md` | `38c5116` | MATCH | none (five remarks, taken in `7f922a5`) | | |
| 6 | `m3-close-check.md` | `7f922a5`, `ebcb4e3` | OPEN | B1: `Client::stop()` waited for the server's answer to a `subscriptions/listen` over a transport of the application | exposed by removing the `Transport` virtuals | `6801ad1` |
| 7 | `m3-seventh-check.md` | `6801ad1`, `165f453` | OPEN | D1: two `stop()` calls of the HTTP transport, one inside `reconnectDelay` and one inside a `RequestExecutor`, waited for each other | `stop(timeout)`, added in M3 | `9d37ee1` |
| 8 | `m3-eighth-check.md` | `9d37ee1` | OPEN | B1: a `stop()` inside a `RequestExecutor` waited for good when task work had not started. B2: the transport's `stop()` did not cover the handler calls that `send()` makes | B1: the fix of D1. B2: older | `841b5b3` |
| 9 | `m3-ninth-check.md` | `841b5b3` | OPEN | B3: a `stop()` inside the executor waited for a handler that waited in `send()` for the executor's turn. B4: the token wrapper called the provider after `stop()` had returned | the fixes of B2 and of remark N10 | `bd7a96a` |
| 10 | `m3-tenth-check.md` | `bd7a96a` | OPEN | B5: the token wrapper called `accessToken()` after `accessTokenWithContext()` once `stop()` had returned | older | `03f8813` |

**What the table shows.** Sixteen blocking findings in ten checks. Eight were in the rework or older. The other eight were made or exposed by a fix or an addition of M3 itself. The fifth check found nothing. Four changes followed it (`reconnectDelay`, the removal of the `Transport` virtuals, and by decision D21 `stop(timeout)` and `HandlerConcurrency`), and each of the five checks since found something: seven blocking findings, five of them made or exposed by those changes or by the fix of the round before. All seven are the same kind: `stop()` against a call into the application. `stop()` is promised to be legal inside every such call, to wait for all the others, and to be bounded. The HTTP client transport and the classes under it guard their calls with three scopes (`hookCalls`, `deliveries`, `userCode`) and several flags; the client core adds two scopes and the router one. Each fix added a piece, and the next check found two pieces that did not fit. No finding came back, and every earlier reproducer still passes (below); the findings got narrower without reaching zero.

**Found without a reviewer.** While closing B5: `Client::stop()` did not wait for a `dnsResolver` or `addressFilter` call on the blocking executor, and an exchange it had cancelled still asked `addressFilter` (`03f8813`). By the stop table: see below.

**The stop table** (`tests/concurrency/http_client_stop_table_test.cpp`, `bd721d6`) is what section 13 asks for when a defect is found: a matrix axis instead of one more test. It stops a `Client` over Streamable HTTP from outside and from every place where the SDK calls the application: request handler, notification handler, response callback, the error reporters of the session and of the transport, `reconnectDelay`, both calls of the token provider, `dnsResolver`, `addressFilter`, a `RequestExecutor` and `waitBeforeReconnect`. Each cell has one pending state: nothing, a request without an answer, a handler that is sending, a second call of one of these kinds that is held, or a held call that the session DELETE of this very stop needs. The actions are `stop()`, `stop(timeout)`, dropping the last handle, and two stops at once. That gives 1397 cells over three wirings: the SDK's own exchanges (542), a `RequestExecutor` of the application (509), and the same with `serializeExecutorCalls` (346). Every cell checks the effects its header lists: the stop waits for a held call, returns within a bound otherwise, leaves every future ready, lets nothing start afterwards, and ends the session with one DELETE where the rules call for one. The cells run as twelve CTest tests (`CM-P-110` to `CM-P-121`), and one at a time with `MCP_CM_STOP_CELL`.
- Its first version (297 cells, the SDK's exchanges, one stop) passed on the three builds. With two fixes of `03f8813` taken out, 80 of the 297 cells failed.
- Of the 153 cells with two stops at once, 63 did not return: two `stop()` calls made from inside two different calls into the application waited for each other, for example a request handler and an error reporter, or a handler and a hook of the transport. `bd721d6` counts the stops that wait (`stopsWaiting_`); a stop made from inside a call returns when another stop waits, which waits for the other calls and for the call this one was made from.
- Not covered: the 2026-07-28 revision (no session; `subscriptions/listen`), the legacy HTTP+SSE fallback, `Runtime::manual()`, TLS, the calls of a task-augmented request, a held call together with two stops, three stops, and more than one pending state at a time. The reproducers of the checks and the teardown matrix cover parts of these, not their cross product.

**Reviewer reproducers at `bd721d6`.** All 231 tags of the ten checks were run once per build (693 runs; logs in `reproducers/`). 683 pass. The other 10 are four tags, each with the result it had before:
- `[m3-a4-async-after-stop]` (three builds): a `sendRequestAsync()` after `stop()` gets its callback with an error. Answered by documentation (M3-R1).
- `[m3-a7-selected-version-view]` (ASan+UBSan): the reproducer reads the view after the session died, which `client.hpp` now forbids (M3-3).
- `[ml-shutdown-legacy-inflight]` (three builds): `Runtime::shutdown()` does not return while a legacy send waits for a silent peer. Documented in `runtime.hpp` (remark M4 of the fifth check).
- `[s8-router-cases]` (three builds): it reuses a router after `stopInboundRequests()`, which refuses for good since `841b5b3`; the ninth check does not count it. The set of the eighth check was built from the ninth check's copy, because the original calls a function that `841b5b3` replaced.

Against the last earlier run of each tag, 422 results per tag and build are the same. One tag changed: `[tc-manual-sync-wake]` failed in its reviewer's last run (`56f5903`) and passes on the three builds.

### G.5 Differences from the target model

Section 6 is unchanged. This is where the code differs from it; decision D17 covers the first item only.

- **Client state** is behind one mutex, not on a strand (D17, DEV-4).
- **`Transport::asyncSend(message, completion)`** has no `SendContext` parameter. Its default calls `send()` on the calling thread, not on the blocking executor. The SDK calls it on the thread of the caller that sends, on a handler thread or on the blocking executor. The token provider and the headers of a message travel through the private `HttpClientTransport` interface.
- **`HttpClientRuntime::asyncExecute(request, completion)`** has no cancel-token parameter. `request.cancellation` and `cancelInFlight()` end an exchange.
- **`StreamableHttpClient` state** is not on a strand. One leaf mutex guards the listen state and the entries of the operations in flight, and `listenEpoch` and `listenCloseGeneration` are still there. The two mutexes that were held across exchanges are gone.
- **`serializeExecutorCalls`** is turn-taking, not a queue on the blocking executor. A call that the runtime drives waits for its turn without a thread. A call whose thread waits (the synchronous API) is called whenever the turn is free.
- **The legacy HTTP+SSE fallback** is blocking code. A send that the runtime drives keeps one thread of the blocking executor from the moment it has its turn until it has ended.
- **Exchanges on the waiting thread.** An operation whose thread waits for it (a synchronous `StreamableHttpClient` method, `Client::sendNotification()`, a legacy send) makes its exchange on that thread, on a context of its own, when the response is read whole. It does not use the runtime's I/O executor.
- **On `Runtime::manual()`** the transport's `stop()` sends no session DELETE, because it does not poll the runtime.
- **The reader of a stdio child** is a private class that the client transport creates and joins (`runtime::detail::ReaderThread`), not a `Runtime::spawnReader()`. It hands each line to a strand on the I/O executor. A send writes on the calling thread what the child takes at once.
- **Rule M6** ("one scope, one cancellation tree") does not hold for the HTTP client transport: three scopes and several flags (G.4).
- **Windows.** The stdio client keeps blocking streams and a stderr thread, and a read or write in progress ends only when the child ends. This is the situation DEV-1 describes for the server. No Windows build of M3 exists.

### G.6 What is open

**For the owner.**
1. **How gate M3 closes.** Section 13 keeps the adversarial review in the loop "until one round finds nothing". The fifth round found nothing; the changes made after it reopened the gate, and the five rounds since did not get there again (G.4). Two ways out:
   - (a) Close M3 on the stop table and the records above, with no further review. The three scopes of the HTTP client transport stay, and a later change to that transport is likely to meet the same kind of interaction. M4 has to give the same guarantees for the HTTP server.
   - (b) First replace the three scopes and their flags by one scope that every call into the application enters, as the router has, so that `stop()` is close, cancel, join. The stop table, the 231 reproducers and the suites are the safety net. Then one bounded check of that commit only.
   **Decided by the owner on 2026-12-10: (a).** Gate M3 closes on the stop table and the records above, with no further check. Option (b) was surveyed first and set aside. Three read-only surveys of the three scopes found the one-scope merge is not a clean lift: `userCode` sits in the runtime's `ExchangeRegistry` behind the `waitForExecutorCalls`/`isInExecutorCall` closures, and the exchange that calls `dnsResolver`/`addressFilter` carries no run context, so no per-run scope exists for it to enter; `hookCalls` is transport-lifetime while `deliveries` is per-`Run`, and the legacy reconnect path (`waitForReconnect`, also reached from the public `resumeResponseStream`) enters it with no operation or run to carry a scope; and the legacy HTTP+SSE path is among the combinations the stop table does not cover (G.4), so a refactor of it could not be checked by the safety net. The defects are fixed and the stop table and the 231 reproducers pass, so (b) was a robustness refactor carrying a verification hole, not a fix. The three scopes and their flags stay (G.5, rule M6). A later change to the HTTP client transport is likely to meet the same kind of interaction; M4 must give the same guarantees for the HTTP server. No eleventh open-ended check is started.
2. **The five allow-list entries** of G.2 that wait for approval.
3. **The differences of G.5**, to accept or to have changed.

**Remarks of the checks that are not acted on.** Wording goes to REL, as decision D18 said for M2.
- M3-R4: no bound on the callback queue that the live SSE reader fills. Decision D20: M4.
- Sixth check: R2 (two rewritten tests pass under some mutants), R3 (a check in the listen loop's error branch that no test needs), R9 (the changelog calls the removed virtuals unreleased while the 0.3.0 section lists them), R10 (one deleted test section).
- N14: no test for a second `stop(timeout)` that gives up while another thread still stops the client. N22, N26: what "started" means for the router, and that the router's refusal is not what stops a client's handlers in practice. N28, N30: two guards without a test of their own. N34: a legacy send that `stop()` cancels throws `Operation canceled`.
- N27: a `stop()` made inside the `RequestExecutor` of a client with a session waits `sessionTerminationTimeout` and sends no DELETE.

**Limits of the stop rules, read from the code and not run.**
- A `stop()` that returns early because another `stop()` waits relies on that one. When that one is a `stop(timeout)` that gives up, nobody has waited; the next `stop()` or the destructor does. `client.hpp` says "the other `stop()` waits for them".
- After a stop gave up, a `stop()` made inside a hook of the HTTP transport waits for handlers and callbacks, but for no other hook of the transport: the transport's own stop returns at once when it is called from inside one of its calls and did not end the run. `client.hpp` says that `stop()` waits for the calls that were left running.
- Both belong to the combinations the stop table does not cover (a held call with two stops, three stops).

**Not run anywhere.** Windows. GitLab CI (the branch is not pushed). The reviewer reproducers on Linux. The stop table under a soak.

**Known artifact, not a finding.** Under ASan on macOS the forked child of a stdio spawn can die before `exec` (crash reports "crashed on child side of fork pre-exec", six on 2026-12-09 while the machine was loaded). The client then sees the end of the child's output at once. One lane run during M3 failed that way; the records above did not.

## Appendix H: HSV record — HTTP server runtime, transport and runner (2026-12-10)

Branch `rt/work`, on the SRV base (`59ab3c2d`, the last SRV commit; SRV itself has no appendix of its own yet - its record rides with this one where the two interact). Commits `6904d202..29a0ddfc` (7) implement package **HSV**; the acceptance package (H5) adds the promotion, the falsification, the benchmark record, the two behaviour pins and one product fix (the sweep use-after-free of H.2) on top, uncommitted until the review pass. Nothing is pushed.

**State.** The HSV acceptance items of section 8.10 are active scenarios and pass: the CM-12 effects (`GAP-P-514/515`), the CM-03 I/O watchdog (`GAP-P-516`), the CM-10 tools/call-awaiting-sampling witness over HTTP (`GAP-P-517`), `runner.stop()` while a handler awaits a client reply with no timeout (`GAP-P-501`, H0-era) and the deferred-token settle (`GAP-N-504`). Gate M4 is **not closed**: the STD server half is missing, and the CI-lane requirement of the done definition (section 17) is deferred to the owner because the branch is unpushed (H.6).

### H.1 Packages, closed rows and scenarios

**Slices** (each committed after an independent parent re-verification; the design notes of each ruling are in the session record, quoted here by commit):
- `6904d202` (H1): `HttpServerRuntime` runs on the shared `Runtime` executor - no io_context, no threads of its own; `stop()` transitions under the leaf lifecycle mutex, joins no thread and waits no fixed duration; request handlers run inside scope frames, so no user code runs after `stop()` returned. The two internal 2 s waits (G-74) and the G-13 rest are gone.
- `2bf0df18` (H2): the runner owns the session state machine of plan 6.8 (Creating -> Active -> Closing), one leaf mutex, the `SessionDirectory` admission the transport reaches through, the offloaded session-stop pool; an admission holds a scope lease across the dispatch (CM-12).
- `7e7408fc` (H3a): the transport mutex is a leaf (D16); every user-code path runs without it (G-26); handler invocations are posted to the handler executor inside the H1 frame; `ServerCore::asyncHandleRequest/asyncHandleModernRequest` land (the SRV-plan line, first consumer the runner request path); the throwing stream-opened handler frees the stream before the not-opened report (G-27).
- `5eeec42f` (H3b): the request path defers instead of blocking - the four `.get()` sites became `asyncHandleRequest` kickoffs; a deferred request holds an `AsyncScope` lease across the deferral (ruling D: cancel never settles a held frame); single response-construction path (`buildResult`); legacy POST stays open without holding a thread, newly bounded by `deferredRequestTimeout`.
- `d78085ed` (H4): G-79 - `stop()` settles a request deferred for token verification with its 503 shutting-down answer through the held resume chain (milliseconds, not the 30 s timeout) and the kept verification task never calls the verifier after the stop returned; G-32 server side - `SseStreamChannel` hands off by state/generation, no `std::thread::id` (allow-list `thread_id` 3 -> 0).
- `5f76665c` (H1 follow-up): G-13 residual - `stop()` liveness from I/O-thread callers (per-run accept scope, conditional join) and the frame-hold self-join family (the invocation frame covers the handler invocation; the hold transfers into a movable lease at invocation end); G-76 witnesses re-pointed at explicit `Runtime{ioThreads=N}`; dead standalone `workerThreadCount` knobs removed from five test files.
- `29a0ddfc` (deferred-token slice): the deferred second pass no longer blocks on the handler's answer - it flags the settle record, returns, and its continuation is delivered through the runner-injected guarded hop (first-wins against the cancel-settle); the notification handler execution is posted as its own guarded task (the 202 confirms routing, not completion); the runner request's deferred second-pass answer is delivered through the resume chain.

**Gap rows.** Scenario ids without the `GAP-` prefix. Falsification: every row below that had a fails-before witness was re-run against the pre-package commit `59ab3c2d` and failed, crashed or abandoned there for its row's reason (`pre-hsv-falsification.log`, H.3).

| Row | After HSV | Scenarios | What changed |
|---|---|---|---|
| G-06 | closed | P-502, P-503 activated; N-501, P-504 guards | An admission holds a scope lease across the dispatch: a session with a request in flight is never evicted or idle-expired |
| G-07 | closed by design | P-505 guard; new P-515 pins CM-12 | D.4 records the row "suspected (unreached)": the window could not be forced even at T0. The Creating state closes it structurally (a Creating entry counts against `maxSessionCount` and is never evicted); there is no fails-before witness to falsify |
| G-08 | closed | N-502, P-506 activated | `stop()` collects every session, drops its transport state; `start()` builds a fresh registry; a Closing session drops immediately, so a reused id gets 404 |
| G-13 | closed (rest) | P-309, P-312 activated; P-310, P-311 guards (H0); new P-319, P-320 pins; the 26 deferred-token cells | `stop()` is legal from every thread including request handlers: no thread join, no fixed-duration wait; the acceptor close is tracked per run and joined only when the caller can yield; the frame-hold transfers into a lease. P-319 is an honest pin (the pre-fix hang is not reproducible on threaded configs; `5f76665c` records that); P-320 pins the inline mode |
| G-24 | closed | P-509, P-510, P-511 activated | The user's server factory and `Server::start()` run outside every lock; the stateless single-flight is a Creating-style reservation plus a publication condition variable (one approved allow-list entry) |
| G-25 | closed | N-503 activated | The stateless sender drops a message with no target; the single-server sender keeps the empty key |
| G-26 | closed | N-301, P-303, P-304, P-305 activated | Every user-code path - verifiers, resolvers, handlers, route handlers - runs without the transport lock and may call back into the transport |
| G-27 | closed | N-302, P-308 activated; P-307 guard | A throwing stream-opened handler frees the stream before the not-opened report, so the report cannot cancel the still-open stream and no stream record leaks |
| G-32 | closed (server side) | none activated - P-230, P-231 were retired by D19/Q3 in CLI (M3) | D.4 records the row "open (Q3)", not a defect. HSV replaced the thread-identity check with state/generation hand-off, keeping the D19 semantics (the wait stays); the allow-list `thread_id` entry is deleted. There was no failing witness to falsify |
| G-34 | closed (defence in depth) | N-303, N-304 guards | D.4 records the row "refuted as written": the guards pass pre-HSV and post-HSV. H1 dropped the retained execution context (a resume holds no context any more); nothing failed before, nothing was demanded of a fix |
| G-74 | closed | P-313, P-314 activated; P-315 guard | The two internal 2 s waits are gone; `stop()` of a started runtime returns in milliseconds (the benchmark's teardown record: 0.002 s) |
| G-76 | closed | P-316 activated (re-pointed), P-317 guard | The witnesses moved from the dead standalone `workerThreadCount` knob to explicit `Runtime{ioThreads=N}` with honest titles; the knob keeps meaning only on the runner side |
| G-79 | closed | the 14 G-79-reason deferred-token cells; new N-504 | `stop()` settles the verification-pending wait with a stop-error answer and gates the kept task before the verifier; effect (c) is pinned (the counter does not move after the stop returned) |
| CM-03 (HTTP) | proved | new P-516 | The I/O watchdog: `ping` keeps answering while 2x `handlerThreads` handlers block (they defer instead of holding their chain-invocation thread) |
| CM-10 (HTTP) | proved | new P-517 | A tools/call handler awaiting sampling/createMessage gets its tool result over HTTP (legacy). The stateless variant stays documented: a blocking `sendRequest` under stateless is deadlock-by-design (the MRTR mechanism is non-blocking) |
| CM-12 | proved | new P-514, P-515; the matrix cells | DELETE during an in-flight POST; two concurrent initialize at `maxSessionCount` 1; a request longer than `idleSessionTimeout` is not evicted |

**Scenarios promoted at H5** (the rest were promoted by their slice): `GAP-P-309/312/313/314` (H1), `GAP-P-502/503/506/509/510/511`, `GAP-N-502/503` (H2), `GAP-N-301`, `GAP-P-303/304/305/308`, `GAP-N-302` (H3a), `GAP-P-316/319/320` (H5), and 59 matrix cells (H.2). Two new active pins were added at H5 for the named behaviour changes of `29a0ddfc`: `GAP-P-518` (the notification 202 confirms routing, not handler completion) and `GAP-P-519` (a throwing notification handler is reported through the error reporter after the 202; the POST is never refused). Both are registered under F1-03 (notifications cannot be refused) - the ruling anchor of `29a0ddfc`.

**Rejected during implementation** (recorded, all reverted or never consumed): the hop-task keep-alive (fixed the notification/drop SIGSEGV but deferred `~Runner` past the stopping frame, racing the cells' `releaseHeld` and losing the effect-(c) gate - replaced by stack separation: the posted notification task); direction (A)'s thread_local request association (no clean existing link; unnecessary once the notification handler is posted); (c)-style early hold release (unsafe against the raw impl captures - the SIGSEGV it caused is (c)'s, not coincidental); settling all frame-hold waits (breaks ruling D); H4 approach B, releasing the frame-hold when the invocation completes (re-opens the post-completion resume race and deletes ruling D's never-lost-answer guarantee); the H1 direct-close / lease-free-close / adopt() variants for the single-I/O-thread residual (races / breaks port-release-before-return / defeats the wait).

### H.2 Teardown matrix
The deferred-token family (`deferred-token-verification-pending`, both runners, every applicable origin x stop/drop): 26 cells. At H4 16 passed and 10 (the G-13 I/O-thread origins) timed out; the deferred-token slice (`29a0ddfc`) made the family pass end to end. H5 promotes all 26 (`status: pass`, reason/observed dropped per the pass-cell layout) after: 26/26 on the plain build, and the 10 previously-timing cells x5 consecutive = 50/50 with zero timeouts or crashes.

The H5 enumeration (`run_cells.py --status prefix` over both runner objects, 166 cells) showed 110 passing. Beyond the 26, 33 more cells pass at HEAD (notification-handler, token-provider-or-verifier/stop and two-origins/stop origins in the idle, request-in-flight, task and subscription states) and are promoted with them. **Not promoted** (107 cells stay `prefix`):
- 51 `intermittent`-marked cells - all passed in the enumeration, but the README keeps an intermittent cell out of the gating run whatever it does; they stay `prefix` until the intermittency is resolved.
- 44 timeouts: the request-handler origin in the non-deferred states (18) and every origin of `legacy-handler-future-pending` (26). Their `reason` texts describe the pre-HSV mechanism (thread joins; the parked read loop) and are stale; the current failure needs a fresh diagnosis - see H.5.
- 12 fails: token-provider-or-verifier/drop (9) and two-origins-at-once/stop in the request-in-flight and task states (3).

**The H5 product fix: the sweep use-after-free.** The ASan verification of the promoted cells crashed two of them deterministically (6/6): `runner-stateless/deferred-token-verification-pending/request-handler/{stop,drop}` - heap-use-after-free reading `configuration_.serverInfo` in `respondModernDecorated` (server.cpp:933 -> helpers.cpp:964) from the tools/call core-handler wrapper (`[this]` capture, server_core_handlers.cpp:177). Mechanism: the stop-calling handler runs inside the request's inbound invocation; `runner.stop()` -> `stopAllServers()` -> `Server::stop()` -> `Router::abortAllInboundRequests` -> `sweepInbound` completed the stopper's own entry - invoking the runner's completion, whose `invokeHandlerOnce` MOVES the handler out (completion.hpp:178), releasing the server reference the completion captured - while the handler's stack was still unwinding through the server. The registry reference was already extracted and the posted lambda's strong `Router::Core` reference (`self`) keeps the router machinery safe; the server was the only freed object the unwind read. Family audit: the only post-handler server-state read on the unwind path is `configuration_.serverInfo`; `handleToolsCallRequest` reads no server state after the user handler; the read-site snapshot was rejected as a band-aid that would not cover the family's lifetime requirement. **The fix (src/jsonrpc/router.cpp):** `sweepInbound` now leaves alone an entry whose handler is still running (`asyncDispatch && handlerRunning`) - the running handler answers the request after `stop()` returned, the router's own `stopInbound` principle and GAP-P-320; everything else is failed as before. Two `InboundEntry` flags carry it: `asyncDispatch` (set at admission from the queued start - the synchronous `dispatchRequest` path keeps failing its pending requests here, as the router unit tests, `GAP-P-103` and the matrix `legacy-handler-future-pending` cells pin) and `handlerRunning` (set/cleared under the mutex around the handler invocation in `runInboundHandler`, so an async entry whose handler has already returned is still swept - pinned by the "a Responder that outlives the router" model test). The dead `takeInboundLocked` went with it. Verification: the two cells plain pass, ASan 12/12 clean (the 6/6 crash gone), TSan 6/6 clean; the four router test binaries the first attempt touched pass; the full final-state suite below is green. The fix adds no allow-list entry.

After the promotion `cells_server.json` holds 83 `pass`, 171 `prefix` (64 of them server-stdio, STD's), 340 `na`. The gating case `CM-P-701` runs every pass cell of the three tables in one process - 393 now (48 router, 83 server, 262 client); `CM-P-702` ("no cell is left to do") stays `prefix` by construction until STD lands its cells.

### H.3 Records

Saved uncommitted in `.docs/requirements/concurrency-audit-2026-12-06/evidence-hsv-29a0ddfc/`, taken at `29a0ddfc41237b7eb60e5709a82349c8db236b6b` with the uncommitted H5 edits in the tree (pins, promotion, this record); nothing is pushed. `capture-status.log` holds the commit, the dirty state and the exit status of every step.

| Check | Result |
|---|---|
| Falsification at `59ab3c2d` (temporary worktree, own build dir) | `pre-hsv-falsification.log`: 19/19 registry falsification subjects fail, crash or abandon for their row's reason; 26/26 deferred-token cells fail, crash or abandon; 10 guards pass; findings recorded (H.1, H.5) |
| Promotion enumeration (pre-fix, 166 prefix cells) | 110 pass (59 promoted), 44 timeout, 12 fail; 51 intermittent pass but are never promoted. Post-fix re-enumeration (107 cells): fail=12, pass=51 (all intermittent), timeout=44 - no new candidates |
| Promoted matrix cells, plain build | 63/63 x3 runs at the final state (`build/h5_matrix_pass3_x*.log`); the 10 previously-timing cells x5 consecutive = 50/50 (`h5_stability3.log`) |
| Promoted matrix cells, ASan / TSan | 63/63 on ASan and 63/63 on TSan (`matrix-cm-asan-runner-pass-finalstate.json`, `matrix-cm-tsan-runner-pass-finalstate.json`) |
| The sweep use-after-free fix (H.2) | the two cells: plain pass, ASan 12/12 clean (the 6/6 crash gone), TSan 6/6 clean; the fix changes no other cell's result (the post-fix enumeration and matrix runs above) |
| Witnesses x3 | GAP-P-316 (5 assertions), GAP-P-319 (3), GAP-P-320 (5), GAP-N-303 (6), GAP-N-304 (5), GAP-N-504 (5), GAP-P-518 (8), GAP-P-519 (8): all pass x3 |
| Contract suites x3 | destructor_safety (19 assertions/2 cases) and transport_http_deferred (56 assertions/6 cases) pass x3 unmodified |
| Green list (`ctest -LE cm_prefix`, final state) | 141 of 141 pass (728.55 s); the teardown-matrix gating case runs the 393 pass cells in one process |
| `run_checks.py` | 7 of 7; concurrency policy: 130 enforced matches agree with 66 allow-list entries - the HSV slices' allow-list delta is zero at the final state (the H3b/H4 additions stand; the H5 fix adds none) |
| clang-format | clean on every edited C++ file (the registry JSONs are not format-gated: the Cpp config does not support the Json language) |
| L9 benchmark (full run, FIRST of the HTTP lanes) | final-state record `bench-macos-29a0ddfc...-finalstate.json` + `bench-macos-finalstate.txt`: 8 scenarios complete, 0 background errors |
| ASan + TSan spots (touched binaries) | gap_http_runner and gap_http_server: clean under ASan and under TSan (no reports), final state |

The benchmark at 64 concurrent requests, against the T0 baseline (`evidence-d3119df/`) and the M3 record (`bd721d6`). The final-state run started at load averages 14.18/10.96/16.48 and ended at 7.69/9.70/15.41 (the earlier falsification, enumeration and matrix runs had just finished); the numbers are above the M3 record despite the load. The mid-package run (before the sweep fix) started at 8.93/26.69/35.79.

| Scenario | req/s at T0 | req/s at M3 | req/s at HSV | p50 ms at T0 | p50 ms at M3 | p50 ms at HSV |
|---|---|---|---|---|---|---|
| stdio `ping` | 47185 | 96212 | 94392 | 1.277 | 0.667 | 0.677 |
| stdio `tools/call` | 37064 | 54479 | 56069 | 1.696 | 1.182 | 1.127 |
| HTTP `ping` | 5780 | 18410 | 21573 | 10.979 | 3.478 | 2.812 |
| HTTP `tools/call` | 5645 | 17830 | 20107 | 11.330 | 3.567 | 3.109 |

The record is the final-state run (`bench-macos-29a0ddfc...-finalstate.json`, after the sweep fix); a mid-package run before the fix (`bench-macos-29a0ddfc....json`) gave the same picture (HTTP `ping`@64 21341/2.851, HTTP `tools/call`@64 20440/3.019) - the fix touches the stop path, not the request path.

- **D12 (CM-17):** at most 10% lower throughput and 10% higher median latency than the T0 baseline at 64 concurrent. HTTP `ping` 21573 >= 5202 (+273%) and p50 2.812 <= 12.077 (-74%); HTTP `tools/call` 20107 >= 5081 (+256%) and p50 3.109 <= 12.463 (-73%). **Within threshold with a wide margin.** With one request at a time, against T0: HTTP `ping` 5520 -> 5893, HTTP `tools/call` 5452 -> 6127, stdio `ping` 30909 -> 29611 (-4%), stdio `tools/call` 22447 -> 22219 (-1%) - within run-to-run noise of the baseline.
- **Thread budget:** the idle shared runtime owns 26 threads on this 16-core machine (2 I/O, 16 handler, 8 blocking). The HTTP runner adds 4 of its own while idle (`workerThreadCount` sizes its private runtime; M3 recorded 21) and the process is back at the client baseline after everything is stopped. Teardown: HTTP runner 0.002 s (T0: 2.0 s, G-74), HTTP client 0.002 s.
- **RuntimeOptions defaults - decision: KEEP** (ioThreads 2, handlerThreads 0 -> max(4, hardware_concurrency), blockingThreads 8). The benchmark gives no signal to change them: D12 passes by a factor of ~3.7 in throughput at 64 concurrent with p50 a quarter of the baseline; the CM-03 watchdog (GAP-P-516) needs headroom the defaults provide; the thread budget returns to baseline after teardown (CM-15 direction). Lowering the I/O or handler counts would trade proven headroom for an unmeasured saving; raising them changes the thread budget the M4 gate observes. The plan's "revisited in HSV from the benchmark" is discharged by this record.
- **Deviations.** The L9 "fixed runner" does not exist (plan D.5): the ad-hoc `bench-macos-<sha>.json` record of the earlier gates is the pattern, with the machine caveat above. The CI-lane requirement of the done definition is deferred to the owner (the branch is unpushed; H.6).

### H.4 Named behaviour changes of the HSV slices

From the commit messages `6904d202..29a0ddfc`:
1. (H1) `stop()` is legal from every thread, including request handlers; once `stop()` closed the handler scope a request is refused 503 without invoking the handler - no user code runs after `stop()` returned.
2. (H2) A request for a session that is `Closing` gets 404; after a restart, old session ids get 404 instead of the JSON-RPC "Session not initialized" error. Documented narrow race: an initialize response completing after `stopAllServers` collected its Creating entry can upsert transport state after the cleanup; `commitSession()` returning false ends that server's waits. No witness covers it.
3. (H3a) The synchronous `setRequestHandler` form now runs on the handler executor and resumes; handler invocations no longer run on I/O threads.
4. (H3b) A stalled legacy handler now receives 503 after `deferredRequestTimeout` (previously unbounded).
5. (H4) No verifier call after `runner.stop()` returned (G-79); `stop()` latency for a verification-pending request is milliseconds instead of the 30 s timeout. G-32: externally observable semantics unchanged (D19/Q3 kept).
6. (`29a0ddfc`) The notification 202 confirms routing, not handler completion - the handler runs in the posted task after the response (fire-and-forget). Pinned by `GAP-P-518`.
7. (`29a0ddfc`) Parse/routing exceptions thrown inside `server->handleNotification` are reported through the error reporter after the 202 instead of mapped to 400 (F1-03: notifications cannot be refused; session-routing failures remain the only 400 and stay synchronous). Pinned by `GAP-P-519` for the observable half: a throwing handler is reported after the 202 and the POST is never refused. The transport-level catch itself is a defensive backstop: the paths checked (the notification parsers, the subscription-cancel path, the extension-context path, the Router's user-callback boundary) are all defensive, so no public input was found that reaches the backstop; the witness pins the contract, not the backstop.
8. (`29a0ddfc`) A runner request's deferred second-pass answer is delivered through the resume chain instead of the in-continuation promise wait.
9. (H2/H3a) A deferred request whose frame is still held is never settled out from under it by cancel (ruling D); the in-flight invocation completes and its answer is delivered (bounded destroy).

### H.5 Residual backlog

- **Auth second pass** (H3b invariant #1): CLOSED for runner requests by `29a0ddfc` (the second pass propagates the deferral instead of blocking on `answer.get()`); the standalone transport keeps the bounded wait - documented.
- **Frame-hold self-join edge family**: the H1 single-I/O-thread residual is fixed (`5f76665c`); the frame-hold variant - `stop()` called from a handler-executor thread that holds its own deferral lease - remains: lease-based waits cannot exclude their holder. Same family, same follow-up.
- **Request-handler and legacy matrix cells** (found by the H5 enumeration, not by an HSV slice): the 18 request-handler-origin cells in the non-deferred states and the 26 `legacy-handler-future-pending` cells still time out at HEAD, and 12 token-drop/two-origins cells fail. Their `reason` texts are stale (pre-HSV mechanisms). The stop-liveness fix is proven at the standalone-runtime level (GAP-P-319/320) and at the runner level for the deferred-token family; these other configurations have not been exercised since T0 and need a fresh diagnosis before their cells can be promoted or their reasons rewritten.
- **Deferred-notification interleaving**: per-producer FIFO holds; the hops post from handler-executor threads, so two notifications of one session can interleave with their handlers in completion order. Documented caveat, not witnessed.
- **Restart race at the skip-join site**: a `start()` issued immediately after a skip-join stop (ioThreads > 1, stop from an I/O handler, accept strand busy) races the queued close, which reads `acceptor_` when it runs. Unreachable in the documented configurations and in any existing test; caveat comment at the site (`5f76665c`).
- **CM-10 stateless coverage**: a blocking `sendRequest` under stateless is deadlock-by-design (the MRTR input mechanism is non-blocking and answered in-round); legacy witnessed (`GAP-P-517`), stateless documented.
- **Listen-seam re-entry interleaving** only indirectly tested (the mechanism is proven by the single-flight test).
- **Sync `StreamableHttpServer::handleRequest` + deferrable handler** waits unbounded on its promise (no timeout on that path; no SDK user of the combination; documented).
- **The in-flight-task gate race** (H4): a few instructions wide; closing it needs in-flight task tracking the ruling rejected; pre-H4 had no gate at all. Documented residual.

### H.6 What is open

**For the owner.**
1. **The CI-lane requirement of the done definition** (section 17: "every lane of section 9.1 has a passing record for that commit on GitLab CI") cannot be met while `rt/work` is unpushed. The LOCAL-scope M4 items are ticked by this record: the CM-12 effects, the CM-03 watchdog and the CM-10 HTTP witness are active and pass; the policy ratchet holds at 130/66 with the HSV delta zero; the benchmark record is within D12; every closed gap row carries its falsification or its recorded reason for having none. The push/CI strategy question is parked with the user.
2. **Gate M4** needs the STD server half (G-04, G-28, G-77 and the server-stdio cells) and the owner's declaration; HSV does not close it.
3. **The 51 intermittent matrix cells** and the **44+12 failing/non-deferred cells** of H.2: promote after diagnosis, or rewrite their reasons.

**Not run anywhere.** Windows. GitLab CI. The sanitizer matrix runs of the non-promoted cells. The Linux lane.

**Dispositioned (2026-12-12).** Items 1-3 above: D25 sets the close-out path (the CI-lane record and the declarations), Appendix M L-2 and L-3 carry the matrix-cell backlog and the ratchet retirement, and the push/CI question stays parked with the owner.

## Appendix I: STD record — stdio server half, acceptance package (2026-12-11)

Branch `rt/work`, on the STD-3 base (`3dd94e1b`). Commits `42e52234..3dd94e1b` (3) implement the STD server half; the acceptance package (STD-4) adds the falsification, the promotion enumeration, the registry ids of the slice witnesses, the benchmark record, the M4 gate checklist and this record, uncommitted until the review pass. Nothing is pushed. The STD client half has its own record (Appendix G, `73c922a`); the rows it closed (G-11, G-58, G-59, G-61, G-62, G-65, G-66, G-68 and the client halves of G-04 and G-67) are not repeated here.

**State.** The STD acceptance items of section 8.11 are active scenarios and pass: `StdioServerRunner::stop()` returns while the peer keeps its end open and sends nothing (`GAP-P-412`; POSIX, Windows per DEV-1), `CombinedServerRunner::stop()` stops both transports (`GAP-P-405`), and the CM-10 scenario over a real subprocess (`CM-P-230`, activated by this package). The server-stdio teardown family is 84 of 84 passing. Gate M4 is **not closed**: the CI-lane requirement of the done definition (section 17) is deferred to the owner because the branch is unpushed, and the declaration is the owner's (I.6).

### I.1 Packages, closed rows and scenarios

**Slices** (each committed after an independent parent re-verification; the design notes of each ruling are in the session record, quoted here by commit):
- `42e52234` (STD-1): lifecycle and teardown. G-28: `stop()` interrupts a blocked POSIX read (poll on the descriptor plus the wake pipe through a poll-based streambuf; the 3-arg `run()` keeps the getline path for substituted streams and re-checks the stop flag after getline); G-77: `StdioServerRunner` is a handle over a shared Impl core (bounded destroy, self-drop on the read thread without self-join, move/move-assign shared_ptr transfers); G-72: `CombinedServerRunner::stop()` stops both halves, a throwing `runStdio` rolls the HTTP half back (Q8 all-or-nothing), the destructor order is stdio-stop -> join -> HTTP-stop, and a `FactoryGate` serializes the shared `ServerFactory` invocation (owner-approved allow-list entry); `startAsync()` removed (API change); Windows DEV-1 invoked. 56 matrix cells promoted.
- `2bcf2678` (STD-2): the request path. G-04 server half: the reader never parks on a handler answer - requests dispatch through the HSV-landed kickoff pattern and the completing thread writes the answer through the serialized output channel; D5: request handlers run concurrently by default, serial by `HandlerConcurrency::kSerial`; the CM-10 fixture over a real subprocess (`stdio_sampling_server.cpp`). P-401/402 activated + promoted; the 8 G-04 matrix cells promoted; the 2 vacuous cells re-recorded honestly. P-403 deferred to STD-3 (the async attach attempt drew a TSan G-63-class race; clean revert).
- `3dd94e1b` (STD-3): attach mode. G-63: one OutputChannel serializes every stdio write (serialization and framing validation outside the lock); G-64: a TransportScopeGuard uninstalls the router sender and closes the channel on every exit path; `:238` async dispatch with a settle-scope lease (the completing thread writes the answer; every admitted request is answered before `run()`/`attach()`/`routeIncomingLine()` returns); G-73: gated parse errors for the embedded-newline and invalid-UTF-8 reject paths + a correlated internal error for a response that fails framing validation. N-002/N-003/N-005/P-014/P-403 promoted; the G-63 interleaving stress witness added.

**STD-4 (this package)**: the falsification at `6995aaf3` (I.3); the promotion enumeration over all three tables and the registry (I.2); the registry ids of the four slice witnesses that had none - `GAP-P-412` (the STD-1 acceptance witness "stop() returns while the peer keeps its end open and sends nothing", row G-28), `GAP-P-413` (the STD-1 drop-on-read-thread pin, row G-77, L6: the defect is ASan-visible), `GAP-P-414` (the STD-2 D5 witness, row G-04) and `GAP-N-404` (the STD-3 G-63 stress witness, row G-63 - registered although the spec listed only the first three; the enumeration discipline "catch anything the slices left behind" covers it); the activation of `CM-P-230` (planned -> active, the literal case name of the STD-2 fixture); the benchmark record (I.3); this record. The one promotion the enumeration offered failed its stability protocol and is marked intermittent instead (I.2).

**Gap rows.** Scenario ids without the `GAP-` prefix. Falsification: every row below was re-run against the pre-package commit `6995aaf3` (the HSV acceptance commit, STD-1's base) in a temporary worktree with its own builds and failed, crashed or abandoned for its row's reason (`pre-std-falsification.log`, I.3). The witnesses the STD slices created did not exist pre-STD and are recorded as such, not as gaps.

| Row | After STD | Scenarios | What changed |
|---|---|---|---|
| G-04 (server half) | closed | P-401, P-402, P-403 activated + promoted; the 8 legacy-handler-future-pending cells promoted; new P-414 (D5 pin) | The reader never parks: requests dispatch off the reader thread, the completing thread answers through the serialized channel; handlers run concurrently by default (D5), serial by option. The client half closed with SRV/CLI (P-411, Appendix G) |
| G-28 | closed | P-404, P-405 activated + promoted; the 18 stop-interrupt cells promoted; new P-412 (acceptance witness) | `stop()` interrupts a blocked POSIX read (poll + wake pipe); the 3-arg `run()` keeps the getline path and re-checks the stop flag after getline; Windows: DEV-1 invoked (the uninterruptible read is abandoned at stop) |
| G-63 | closed | N-002 promoted; new N-404 (stress witness) | One OutputChannel serializes every stdio write; the lock is held only around the stream write |
| G-64 | closed | N-003 promoted (ASan-verified) | The TransportScopeGuard uninstalls the sender and closes the channel on every exit path; a late send writes nothing; the dangling `&serverStdin` capture is gone |
| G-67 (rest) | closed | N-005 promoted; the `stdio_transport.hpp` sentence rewritten | The header no longer calls `run()`/`attach()`/`routeIncomingLine()` thread-safe: each call owns the streams it is given and they are not safe to run concurrently on the same streams. The `simple_server.hpp` "safe for dual-transport runners" sentence: resolved by CODE - STD-1's FactoryGate makes it true (P-013 activated with the fix); the sentence stands |
| G-72 | closed | P-011, P-012, P-013 activated (P-013 TSan) | `stop()` stops both halves; a throwing start rolls the HTTP half back; the destructor cannot destroy a running core; the shared factory invocation is serialized |
| G-73 | closed | P-014 promoted | Framing-validated rejects emit the gated parse error; a response that fails framing validation answers its request with a correlated internal error |
| G-77 | closed | the 38 drop cells promoted (4 ASan-marked; the 4 legacy-handler-future-pending drops rode STD-2's G-04 promotion - the falsification ran all 42 drops); new P-413 (drop pin, L6) | The runner is a handle over a shared core: a drop on the read thread returns at once (frame-chain self-exemption), a drop from another thread waits bounded (kRunJoinLimit 1000 ms, safe give-up), move/move-assign transfer the core |
| CM-10 (stdio) | proved | CM-P-230 activated | A tool that awaits the client's sampling reply gets its result over a real subprocess (the fixture `stdio_sampling_server.cpp`; the tool result arrives only if the child's reader read the reply while the tool waited) |

**Scenarios promoted or activated at the slices**: P-401/402 (STD-2), P-404/405 + P-011/012/013 (STD-1), N-002/N-003/N-005/P-014 + P-403 (STD-3). **At STD-4**: no matrix cell (I.2); the four witness registrations and the CM-P-230 activation above. The 64 server-stdio matrix cells: 56 promoted by STD-1, 8 by STD-2 (I.2).

**Rejected during implementation** (recorded, from the slice reports): STD-1 - internal `build()` thread-safety in `SimpleServer` instead of the combined-runner FactoryGate (deeper but a broader public-contract change that would preempt the G-67 sentence decision); STD-2 - the async attach dispatch of P-403 tried before G-63 serialization (TSan caught the G-63-class race; clean revert; STD-3 mandates serialization first); STD-3 - no rejected alternative was recorded; its four invariant rulings are all KEEP (I.5).

### I.2 Teardown matrix

**The server-stdio family** (84 cells: 64 promoted by the slices + the 20 that passed before STD): 84/84 on the plain build (STD-2 verified x6 consecutive + ASan + TSan; STD-4 re-runs the family at the final state, I.3). The 2 vacuous-pass cells (`legacy-handler-future-pending` x {external-thread, task-work-function}/stop) were re-recorded honestly by STD-2 (the reasons removed - the pass is no longer because of the G-04 park) and re-verified by STD-4 individually: both pass with the effects judged (0/0 futures, 0 ms stop, counter fenced).

**The STD-4 enumeration** (`run_cells.py --status prefix` over all three tables, plain build): server-stdio holds 0 prefix cells (nothing to run); the router and client tables hold none either; the 107 remaining prefix cells are the runner objects (66 stateful + 41 stateless). Results: pass=52, timeout=44, fail=11. The 52 passes are the 51 intermittent-marked cells (README: kept out of the gating run whatever they do) plus ONE unmarked cell - `runner-stateful/request-in-flight/two-origins-at-once/stop` (the enumeration's single "promote it"). Its x5 stability protocol FAILED: 3 pass, 2 fail - the failure is effect (a) (the future of the outbound request to the silent peer was not ready when the stop on external-thread returned), timing-decided; the H5 observed ("crash: SIGABRT") and its G-13 reason are stale (G-13 closed by HSV). Per the README it is marked `intermittent` (hand edit; the text names the observed failure, the 2-of-5 frequency and the undiagnosed root cause) and stays `prefix`; it joins the H.5 fresh-diagnosis backlog. The 44 timeouts (the request-handler origin, 18 - the non-deferred states of both runners plus the stateless subscription-open; the legacy-handler-future-pending family, 26) and the 11 fails (token-provider-or-verifier/drop, 9; two-origins-at-once/stop, 2) keep their H5 statuses; their reasons are the stale ones H.5 already flagged (fresh diagnosis needed; out of STD scope).

**Registry `state: prefix` entries** (enumerated, none promoted - none is STD's): gap_auth_flow 6 (G-46, G-52, G-55, G-57) and gap_auth_jwks 13 (G-47 to G-51, G-56) - AUX scope; gap_server_subscriptions 2 (N-805: the registry comment is SRV's per G.1; P-806: G-71, AUX scope); cm_matrix 1 (CM-P-702, the ratchet - fails by construction while prefix cells remain, open == 107).

**Post-promotion counts** (unchanged by STD-4 except the intermittent mark): cells_server - server-stdio 84 pass / 0 prefix / 114 na; runner-stateful 32 / 66 / 100; runner-stateless 31 / 41 / 126. cells_client - client-stdio 86 / 0 / 112; client-http-stateless 78 / 0 / 120; client-http-legacy 98 / 0 / 100. cells_router - 48 / 0 / 150. The gating case `CM-P-701` runs 457 pass cells in one process (48 router + 147 server + 262 client); `CM-P-702` stays prefix by construction (107 open cells).

### I.3 Records

Saved in `.docs/requirements/concurrency-audit-2026-12-06/evidence-std-3dd94e1b/`, taken at `3dd94e1b79fa4cefbf63876a7e4306d9de89d989` with the uncommitted STD-4 edits in the tree (registry entries, the intermittent mark, the activated CM-P-230 tag, this record); nothing is pushed. `capture-status.log` holds the commit, the dirty state and the exit status of every step.

The L9 record is the final-state run `bench-macos-3dd94e1b79fa4cefbf63876a7e4306d9de89d989.json` + `bench-macos-std.txt` (separate build dir `build/bench`, Release, MCP_SDK_BENCHMARKS=ON): 8 scenarios complete, 0 background errors, run FIRST of the HTTP lanes (loopback port rule).

| Scenario | req/s at T0 | req/s at HSV | req/s at STD | p50 ms at T0 | p50 ms at HSV | p50 ms at STD |
|---|---|---|---|---|---|---|
| stdio `ping` @64 | 47185 | 94392 | 97343 | 1.277 | 0.677 | 0.632 |
| stdio `tools/call` @64 | 37064 | 56069 | 92856 | 1.696 | 1.127 | 0.690 |
| HTTP `ping` @64 | 5780 | 21573 | 21699 | 10.979 | 2.812 | 2.874 |
| HTTP `tools/call` @64 | 5645 | 20107 | 21250 | 11.330 | 3.109 | 2.874 |

One request at a time, against T0: stdio `ping` 30909 -> 28878 (-7%), stdio `tools/call` 22447 -> 25951 (+16%), HTTP `ping` 5520 -> 6753, HTTP `tools/call` 5452 -> 6433 - within the run-to-run variance the HSV record already documented for @1 (STD did not change the HTTP path; its @1 movement is machine state).

- **D12 (CM-17), stdio @64 - the scenarios STD changed**: `ping` 97343 >= 42466 (+106% vs T0) and p50 0.632 <= 1.405 (-50%); `tools/call` 92856 >= 33358 (+151%) and p50 0.690 <= 1.866 (-59%). **Within threshold with a wide margin.** The tools/call jump vs HSV (+66%) is the D5 concurrent-handler change showing at c64: the pre-STD serial `.get()` park was the bottleneck and the echo tool's work is trivial, so concurrency scales now. HTTP @64 is recorded for comparison (unchanged vs HSV within variance: ping +0.6%, tools/call +5.7%).
- **Thread budget - delta vs the HSV record: zero at every point** (process start 1; idle client 27, delta +26 = the shared runtime: 2 I/O, 16 handler, 8 blocking; idle client destroyed 27; HTTP runner idle 31, +4; HTTP client initialized 31, +0; stdio client initialized 32, +1 = the client transport's one reader thread; after teardown 27, +26 - the shared runtime's threads persist until process exit, the runner's 4 and the reader's 1 are reclaimed). The stdio server's handler concurrency lives in the child process (the tool does not count subprocess threads); the parent-side budget is unchanged. Teardown: stdio client 0.017 s, HTTP client 0.002 s, HTTP runner 0.002 s (HSV: 0.016/0.002/0.002).
- **RuntimeOptions defaults - decision: KEEP (re-affirmed from HSV).** The stdio numbers moved UP, not down; D12 passes by a factor of 2.3-2.8 in throughput at 64 concurrent; the thread budget is unchanged; the defaults are runtime-wide (the stdio `run()` threading interacts with no default: the handler executor is the runtime's).
- **Deviations.** Load averages at start 38.83/28.67/21.10 and at end 13.58/22.85/19.65 - a shared machine (other users' processes dominated during the builds; the HSV final-state run started at 14.18/10.96/16.48). Despite the load, the stdio numbers are above the HSV record. The L9 "fixed runner" does not exist (plan D.5): the ad-hoc `bench-macos-<sha>.json` record is the pattern. The CI-lane requirement is deferred to the owner (branch unpushed).

| Check | Result |
|---|---|
| Falsification at `6995aaf3` (temporary worktree, own builds) | `pre-std-falsification.log`: 12/12 registry subjects fail, crash or abandon for their row's reason; the 64 prefix cells: 38 crash + 17 fail + 8 timeout + 1 timing-artifact pass (5/5 targeted re-runs fail - reported, not papered over); the 4 sanitizer-marked cells crash heap-use-after-free under ASan; 18/18 guards pass; the witnesses the slices created are recorded as not existing pre-STD |
| Promotion enumeration (107 prefix cells, all three tables) | pass=52 (51 intermittent-marked), timeout=44, fail=11; the one unmarked candidate fails its x5 stability protocol (3/5) -> marked intermittent, not promoted (`enum-runner-prefix-final.json` + `.log`) |
| The 2 vacuous cells | re-verified individually: both pass with the effects judged (STD-2's honest re-recording holds) |
| Matrix server-stdio family | 84/84 x3 plain, 84/84 ASan, 84/84 TSan; the 64 slice-promoted cells x5 consecutive = 320/320 plain |
| Witnesses x3 | gap_server_stdio (1240 assertions/14 cases), gap_stdio_transport (563-585/20), stdio_model (34/5), server_stdio_runner (75/10): all pass x3 |
| Contract suites x3 | destructor_safety (19 assertions/2 cases) and transport_http_deferred (56 assertions/6 cases) pass x3 unmodified |
| Green list (`ctest -LE cm_prefix`, final state) | 142 of 142 pass (733.48 s); the teardown-matrix gating case runs the 457 pass cells in one process (260.82 s) |
| `run_checks.py` | 7 of 7; concurrency policy: 129 enforced matches agree with 65 allow-list entries (the STD delta: -1 entry, -1 match; the stdio.cpp mutex raise folds into the existing entry, it does not add) |
| clang-format | clean on every edited C++ file (the registry/matrix JSONs are not format-gated) |
| L9 benchmark (full run, FIRST of the HTTP lanes) | final-state record `bench-macos-3dd94e1b79fa4cefbf63876a7e4306d9de89d989.json` + `bench-macos-std.txt`: 8 scenarios complete, 0 background errors |
| ASan + TSan spots (touched binaries) | gap_server_stdio, gap_stdio_transport, stdio_model, server_stdio_runner: clean under ASan and under TSan (no reports), final state |

### I.4 Named behaviour changes of the STD slices

From the commit messages `42e52234..3dd94e1b`:
1. (STD-1) A line that arrives after `stop()` ends the run without starting anything: the read loop re-checks the stop flag after `getline` and before dispatch (the matrix "nothing may start" expectation, made real for substituted streams too).
2. (STD-1) `StdioServerRunner::startAsync()` is REMOVED (Appendix C material): applications run `run()` on their own thread; `stop()` interrupts the read. The only in-tree user was reshaped; no docs mentioned it.
3. (STD-1) `StdioServerRunner::stop()` cancels the held server's tasks and outbound requests before returning (parity with the HTTP runner's stop, G-02 semantics).
4. (STD-1) Windows: DEV-1 INVOKED - an uninterruptible stdin read is abandoned at stop (the reader thread holds only shared state and ends with the process); no unverified `CancelIoEx`/`CancelSynchronousIo` code shipped.
5. (STD-2) stdio request handlers run CONCURRENTLY by default (plan risk R2; migration: `SessionOptions::handlerConcurrency = HandlerConcurrency::kSerial`); the old serialization was the `.get()` park, now gone.
6. (STD-2) Responses may complete out of order (id-correlated JSON-RPC is legal; the output channel serializes bytes; the relative order of a response vs a subscription notification is not deterministic).
7. (STD-2) A dispatch whose completion is not a Response still writes an internal-error response carrying the request id (CM-06 exactly-once).
8. (STD-3) Framing-validated rejects (embedded newlines, invalid UTF-8) emit the gated parse error like the other reject paths - previously they were log-only in `stdio.cpp`. The separate unterminated-EOF inconsistency (log-only in `stdio.cpp` while the runner emits) is recorded in I.5.
9. (STD-3) A response that fails framing validation answers its request with a correlated internal error - previously the peer got an unknown-id parse error and the original request never got its reply.
10. (STD-3) The router's outbound sender is uninstalled and the output channel closed on every exit path of `run()`/`attach()`/`routeIncomingLine()`: a late send writes nothing and a retained writer cannot touch a stream that has ended.
11. (STD-3) `stdio_transport.hpp` no longer documents `run()`/`attach()`/`routeIncomingLine()` as thread-safe: each call owns the streams it is given; concurrent calls on the same streams are not safe (G-67).

### I.5 Residual backlog

- **Unterminated EOF frames** (STD-3 flag, recorded by STD-4): they stay log-only in `stdio.cpp` while the runner emits a parse error - a pre-existing inconsistency between the two read paths, pinned by a test, out of STD-3's scope; STD-4 did not change it (spec ruling). Candidate for a future slice.
- **The 1000 ms join bound** (STD-1): `~StdioServerRunner` gives up safely on a user callback longer than 1 s (the core survives via `run()`'s reference); unbounded waits would violate the CM-02 wrapper discipline. KEEP.
- **Post-getline discard semantics** (STD-1): for custom/substituted streams a line read after the stop flag is set ends the run without dispatch - the named change 1. KEEP.
- **Move-assign/destructor racing a `start()` that has not begun** (STD-1): user-contract ordered; the bounded join covers the ordered case. Documented.
- **Combined move-assign during `runStdio()`** (STD-1): covered by `~StdioServerRunner`'s join, same bounded semantics. Documented.
- **The end-of-run settle join is unbounded** (STD-2, STD-3): the D8 contract - a misbehaving handler past cancellation stalls the settle; the precedent is HSV's ruling D. KEEP.
- **The tryAcquire-failure branch** (STD-2): pure defense (loop and close are sequential on the run thread). KEEP.
- **D5 wiring is transport-shared** (STD-2): `Server::Core::Core` carries the handler-concurrency option for every transport; the HTTP path is unchanged and its tests green. Documented.
- **The sender-invocation window is timing-ordered, no quiesce enforcement** (STD-3): empirically stable x3 + ASan + TSan + the stress witness. KEEP.
- **The allocation-failure injection is intercepted by the ASan allocator** (STD-3): pre-existing, the case passes. Documented.
- **The runner matrix cells** (H.5, re-confirmed by the STD-4 enumeration): 44 timeouts + 11 fails keep their stale H5 reasons and need a fresh diagnosis; the one newly-varying cell (`runner-stateful/request-in-flight/two-origins-at-once/stop`) is marked intermittent (I.2) and joins the same backlog. Out of STD scope.
- **CM-P-231/CM-P-232 stay planned**: their content (StdioServerRunner stop with the peer silent; CombinedServerRunner stop stops both) is covered by the GAP witnesses P-412/P-405; activating or retiring the planned CM entries is not STD-4's spec - noted for the owner.

### I.6 What is open

**M4 gate checklist** (the done definition of section 17, local scope; the GitLab-CI requirement is the owner's - I.6 item 1):

- [x] **CM-10 over stdio** (the M4 observables of section 12: "a tool that awaits sampling works over stdio"): `CM-P-230` active and passing at `3dd94e1b` + this package; the HTTP witness `GAP-P-517` (Appendix H). The other two M4 observables were ticked by HSV: the CM-12 effects (`GAP-P-514/515`) and `ping` keeping answering while every handler thread is blocked (`GAP-P-516`).
- [x] **CM rows acceptance-verified from the named commit**: CM-01/CM-02 (STD-1: stop legal from every thread, bounded destroy), CM-06 (STD-2: exactly-once answers), CM-07/CM-08 (the server-stdio matrix family, 84/84), CM-10 (above), CM-15 (the thread budget of the STD-4 benchmark record), CM-17 (the STD-4 benchmark record, within D12), CM-18 (the policy check at the final state, 7/7). CM-03/CM-12 (HSV); CM-04/CM-05 (L7 policy, run_checks); CM-13/CM-14/CM-16 stay planned (other packages).
- [x] **Every Appendix A row STD-owned closed by a failed-before regression or a recorded reason**: G-04 (server half), G-28, G-63, G-64, G-67 (rest), G-72, G-73, G-77 - all falsified at `6995aaf3` (I.1, `pre-std-falsification.log`); G-11, G-58, G-59, G-61, G-62, G-65, G-66, G-68 closed by the STD client half (Appendix G) or by removal (G-11).
- [x] **Policy record vs the Appendix B target for the STD files**: `stdio_runner.cpp` thread entries DELETED (2 -> 0: no `std::thread` outside `src/runtime/` for the file) and its `this_capture` entry DELETED (1 -> 0); `combined_runner.cpp` mutex 1 (owner-approved STD-1 ruling, leaf-listed with the lock discipline at the site); `stdio.cpp` mutex 2 (the OutputChannel leaf, owner-approved STD-3 fold), thread 2 + this_capture 1 (the Windows stderr-reader leaf, keep). Enforced matches 129 agree with 65 allow-list entries (the STD delta: -1 entry, -1 match; the raise folds, not adds).
- [x] **Benchmark within D12 at the final commit**: the STD-4 record (I.3).
- [ ] **The CI-lane requirement of the done definition** (section 17: "every lane of section 9.1 has a passing record for that commit on GitLab CI"): DEFERRED TO OWNER - `rt/work` is unpushed; the push/CI strategy question is parked with the user (the same deferral as H.6 item 1).
- [ ] **The owner's M4 declaration**: the STD half is complete; M4's remaining blockers are exactly the two unchecked items above.

The remaining done-definition items are not M4's: the thread-safety sections and `docs/concurrency.md` (REL, M5 - STD-3's header rewrite is evidence-backed), the policy record EQUALING the Appendix B target (the final allow-list after AUX/REL; M4 only holds the ratchet, recorded above), and the M5 declaration itself.

**For the owner.**
1. **The CI-lane requirement** cannot be met while `rt/work` is unpushed. The push/CI strategy question is parked with the user.
2. **Gate M4** needs the owner's declaration on top of this record; the STD server half is complete (G-04 server half, G-28, G-63, G-64, G-67 rest, G-72, G-73, G-77 and the server-stdio cells closed; the CM-10 stdio scenario active).
3. **The runner matrix cells** (I.2): 44 timeouts + 11 fails keep their stale reasons; the one intermittent-marked STD-4 cell joins them. Promote after diagnosis, or rewrite their reasons.

**Not run anywhere.** Windows (DEV-1 semantics are reasoned, not executed). GitLab CI. The Linux lane. The sanitizer matrix runs of the non-promoted cells.

**Dispositioned (2026-12-12).** D25 sets the close-out path; the runner-matrix backlog is Appendix M L-2; the ratchet retirement is L-3.

## Appendix J: MSVC portability record (post-STD, 2026-12-11)

The first push of `rt/work` (owner decision: push now, full lane set, record the passing
pipeline for M4) reached the Windows lane for the first time in the rework's life: the
rework-era code had never been compiled by MSVC (the Windows-green pipelines 31878/31902
predate the RT package). Five rounds followed. Commits in order: `ec646a02` (round-1 members
and the router ternary), `f02f3c69` (clause probes), `b92e77ca` (macro, reverted),
`4ce4a238` (fallback-path specializations), `ce378e27` (lambda captures), `6d89d080` (probe
removal). Pipelines: 32671 (diagnosed, cancelled per fail-fast), 32677, 32683, 32686,
32689, 32692; the recording pipeline for the final commit follows in the project's CI history.

### J.1 Root cause 1 - Asio's MSVC/C++17 trait gate
- Asio defines `BOOST_ASIO_HAS_WORKING_EXPRESSION_SFINAE` on MSVC only for
  `_MSC_VER >= 1929 && _MSVC_LANG >= 202000` (asio detail/config.hpp). The SDK is C++17 on
  MSVC, so every detection trait (`query_member`, `require_member`, `prefer_member`,
  `execute_member`, `equality_comparable`) falls back to the user-specialisation path -
  empty for SDK and test executors. `is_executor` is false and `any_io_executor`'s
  polymorphic constructor SFINAE-rejects `OwnedExecutor`/`AdoptedExecutorWrapper`: the
  C2440 on the six executor-return sites.
- Probe round (`f02f3c69`, pipeline 32683): all 17 static_assert clauses FALSE on MSVC,
  TRUE on clang - the whole detection layer was off, not a member issue.
- Forcing the deduced path by macro (`b92e77ca`, pipeline 32686) breaks Asio's own machinery
  on MSVC/C++17 (C3889 strand_executor_service, C2665 io_object_impl, C2664 for io_context's
  own executor) - the C++20 gate is a real workaround. Reverted.
- Fix (`4ce4a238`): explicit trait specializations - the pattern Asio documents in
  std_executors.html ("Traits for Deducing Conformance to the Executor Concept") - guarded
  by `BOOST_ASIO_HAS_DEDUCED_*_TRAIT` (out of the GCC/Clang/MSVC-C++20 builds), for
  `Runtime::State`'s `OwnedExecutor` + `AdoptedExecutorWrapper` (runtime.cpp) and the
  test's `ThrowingExec` + `CountingExecutor` (jsonrpc_router_model_test.cpp). Each mirrors
  exactly what the member it describes does. Ordering trap: an explicit specialization must
  precede its instantiation point - the three executor methods moved after the
  specialization block; `Runtime::State`'s forward declaration is public in runtime.hpp
  (still incomplete there).

### J.2 Root cause 2 - the MSVC legacy lambda processor (C3493)
- MSVC's legacy lambda processor rejects a lambda reference to a function-local
  constexpr/inline variable when the lambda has no default capture mode (C3493) - a known
  MSVC deviation (VS Developer Community: fixed behind `/experimental:newLambdaProcessor`);
  gcc and clang accept it (the reference is non-odr-used per the inline-variable rule).
- Pipeline 32689 - the first MSVC compile of the rework-era test TUs: 8 C3493 sites plus
  2 C2064 cascades across 4 TUs. Fix (`ce378e27`): explicit value captures in the seven
  affected lambdas - the convention those files already used for kStopTimeout/kTermination.
- Deliberately not "fixed": file-scope constants and function-local `static constexpr`
  (static storage - no capture needed per the standard, and explicit capture of a
  non-automatic-storage entity is ill-formed; verified against clang).

### J.3 Named behaviour changes (all portability-only; no intended semantic change)
1. (`ec646a02`) router.cpp `runCallbacks()`: the conditional expression over
   `std::optional<AsyncScope::Invocation>` became if/else + `drainQueuedCallbacks()` -
   MSVC materialises the conditional's result through the deleted copy constructor (C2280).
2. (`ec646a02`) `OwnedExecutor` direct members for the prefer_only/context_as properties;
   the `AdoptedExecutorWrapper` forwarding templates lost their dependent noexcept
   specifiers (annotation-only; nothing in the SDK consumes `is_nothrow_*` on executors).
3. (`4ce4a238`) runtime.hpp: `Runtime::State`'s forward declaration is public (the name
   only; the type stays incomplete in the header).
4. (`4ce4a238`) `ThrowingExec` (test): explicit context_as query member and five identity
   prefer_only members - exactly what the deduced-mode free-dispatch fallback resolved to.

### J.4 Verification
- Local fallback harness: `-DBOOST_ASIO_DISABLE_WORKING_EXPRESSION_SFINAE` reproduces the
  MSVC trait configuration on clang (`build/fallback`): green list 141/141 (the one-test
  delta vs the normal lane is bench_roundtrip, configure-only). Normal clang: green list
  142/142; the four affected test binaries pass; clang-format clean.
- MSVC: pipeline 32689 proved the specialization fix (the library compiled fully - no
  C2440, no probe failures). The recording pipeline for the final commit is the M4 CI-lane
  record once green; the owner reviews it before the declaration.
- Diagnostic technique kept for the record: temporary static_assert probes pushed to the
  failing lane and read from the job trace (~25 min/round), plus a local harness that
  reproduces the failing compiler's trait configuration before spending a pipeline round.

### J.5 M4 state after this appendix
- The CI-lane item of the done definition is met by the recording pipeline for the final
  commit (this appendix's tree) once green - the I.6 unchecked item resolves to that record.
- The only remaining M4 blocker is the owner's declaration.

## Appendix K: CI stabilization record (2026-12-11)

Session record of the fixes that closed the red lanes on `rt/work`, with the verification
that stood behind each; open items are listed at the end. Pipeline numbers cited are the
GitLab instance records that showed the defect or the fix.

### K.1 Closed defects

| Commit | Defect | Root cause | Verification |
|---|---|---|---|
| `0cb3fd72` | MSVC C2065 in `client_model_test.cpp` | Local-struct default member initializer referencing an enclosing constant; MSVC name lookup does not resolve it | MSVC CI: compiles, links, test passes |
| `70f5b822` | GAP-P-318 silent double bind on Windows | Winsock `SO_REUSEADDR` permits a second LISTEN bind; `SO_EXCLUSIVEADDRUSE` is the POSIX-equivalent exclusive option | MSVC CI lane green |
| `7bef6a76`, `c54a673b` | Child-exit SIGSEGV under handler starvation | Armed exit ticket plus heap promise; latency budget instead of a hang guard | Child cases green under coverage and load probes |
| `10c6b622` | CM-P-011 SIGSEGV on x86_64 | Unsequenced operands: the `post()` executor read and the move capture of the same shared_ptr; MSVC and gcc x86_64 evaluate the capture first | WinDbg break-on-AV frame at `runtime.cpp:1368`; 0/20 on the SSH laptop; MSVC CI runtime lane green |
| `05cfa6c2` | Child-exit SIGSEGV on every platform when ctest arms its report env | `BAZEL_TEST`/`XML_OUTPUT_FILE` arm Catch2's bazel writer in the inherited child env; the child's handler-thread `exit(0)` races it | Parent case with the keys set: mac 0/10, arm64 0/5, qemu x86_64 0/10; linux CI child-exit green on pipeline 32747 |
| `1b0d778f` | Teardown matrix hang/timeout on CI | The same armed env hangs the matrix binary before the first cell completes (0 cells in 900 s on mac and qemu x86_64 with the keys; 457/457 in 264 s without); the binary now strips the keys at static initialization, and `collect_ci_evidence` resolves case scenarios at ctest test level for lanes reporting no per-case XML | Matrix with the keys set: 457 cells, rc=0; registry checker and evidence tooling pass |
| `84bb2423` | Windows lane C3861 on `unsetenv`; the attach-interleaving flake | MSVC has no `unsetenv` (the CRT drops a variable on `putenv` with an empty value); the attach test raced the channel close: `attach()` ends at EOF and closes the channel, so under load the close could beat the concurrent sender's lock acquisition and its notification vanished | Windows branch uses `_putenv`; a gated input source holds EOF until the sender's write has landed; 80/80 under load clean |
| `f64932c1` | ASan heap-use-after-free on the pending-request-stream map and a Windows SIGSEGV in the same teardown-matrix cell (pipeline 32774) | The deferred and async answer channels captured the raw Impl (or `impl_.get()`); a drop or stop with an answer pending let the answer run after the Impl died | Impl shared-owned; every cross-thread capture holds a keep-alive reference until the answer has run; matrix 457/457 on Release and ASan with no ASan report |
| `44304eb3` | TSan race on `HttpStatusError` (`client_stateless`); the `stdio_model` tail ending mid-line under TSan; the OpenSSL atexit lock-free races | The sync handoff and the client-layer crossings rethrew or stored an exception object the settling thread could free while the caller's catch bound it; POSIX `waitForExit` reported an exit before the child's last stderr bytes were ingested; OpenSSL frees its global locks from atexit while a runtime thread releases an SSL object | Caller-owned copies at every client-layer crossing (the `CapturedException` precedent) and a caller-thread rethrow at the transport handoff; `markExited` drains the stderr end; the TSan hook suppresses the OpenSSL patterns; targeted TSan runs clean |
| `9744493b` | TSan thread leaks in `mcp_sdk_test_auth_oauth_client_jwt_server` (pipeline 32776) | The test's resume stand-in captured its state strongly: state -> continuation -> the server's secondPass -> the resume function closed the loop, keeping the server Impl, the token verifier and the JWKS caches (with their worker threads) alive at process exit, so no joining destructor ever ran | The stand-in captures the state weakly, mirroring the runtime's resume; the TSan full binary runs clean three consecutive times; the product JWKS cache is untouched - its joins are correct once destruction reaches it |
| `c4410cd9` | the LSan hook's `fun:` specs broke every gcc leak report | gcc-14's libasan rejects the `fun:` syntax in `__lsan_default_suppressions` and fails the run on its first leak; LeakSanitizer's format is `leak:` (probed in an ubuntu 24.04 container) | The hook carries `leak:` specs; probed: parses, wildcards match, exit 0 |
| `32afdc5e` | the runtime exit leaks of `client_model` (discover-vs-shutdown) and `runtime_test` (pending graph, shutdown race) | `OwnedExecutor` held `shared_ptr<State>`; a timer completion queued into a stopped context trapped in the scheduler op queue holding that edge, pinning State, the contexts and the queue for the process lifetime | The executor holds `weak_ptr<State>` (stale copies drop, `contextPtr()` yields an inert context, equality compares locked States); container ASan+LSan: the leak case 0 bytes, `runtime` and `client_model` exit 0, original test coverage kept |
| `6b454c8b` | the address lane died on GCC's vptr check in `gap_router` | the dynamic-type-cache check false-positives under combined ASan+UBSan: a member call through `any_executor`'s impl_base on freshly created objects, single-threaded, ASan silent, fault site moving with the heap layout (GCC sanitizer 67258/67515 class) | The GNU address lane drops `-fsanitize=vptr` with the rationale in `cmake/Sanitizers.cmake`; verified in-container: 131242 assertions pass under ASan with leak detection on; clang keeps the check |
| `3f831e11` | the settle record's resume captured the deferred request strongly: a cycle outliving both kept the request graph and the session's memory to exit (`gap_http_runner` GAP-N-504 and the 26 deferred-token-verification matrix cells) | `DeferredSettleRecord::settleResume` (the runner's resumeThenCleanUp, row G-79) strong-captured the translated ServerRequest while the request's `deferredSettle` points back at the record | weak request capture, locked inside the continuation (skip the eviction when the request is gone); container ASan: `gap_http_runner` 23/23 with 0 leaks, the deferred matrix cells clean |
| `5b397454` | the matrix token-provider lambda captured the rig strongly: a cycle surviving the cell and the process exit | the rig holds the provider and the client's transport options hold it too | weak rig capture with a lock guard; the 26 token cells exit 0 with leak detection on |
| `14e3c190` | the weak request capture made the post-response eviction timing-dependent: under coverage-slowed timing the continuation ran after the request was reclaimed and skipped the eviction and the session close | the settle record must not own the request, so the resume chain holds no request reference at all; the continuation carries the answered method and session header, copied when the resume is built while the request is alive | eviction runs unconditionally whatever the request's lifetime; the cycle stays broken; the affected binaries pass (server runner, combined runner, gap http runner, matrix 457/457) |
| `5800b414` | the coverage lane timed out while still making progress (pipelines 32787, 32792, 32797) | the suite under coverage instrumentation runs 3-4x slower on the 4 GB autoscaler VM than on an unconstrained host (measured: 12.75 min for one legacy mode on a current-code container build versus ~40 min per mode on the VM; pipeline 32773 ran both modes in 79 min with less contention) | the job timeout rises to 150m with the measurements in the lane comment; the container repro of current code completed 135/135 legacy tests in 12.75 min |
| `c54a673b`, `4abeb6ee`, `922b2d62`, `717bf7d2`, `651e6913`, `4fa717f6`, `4ec85b73` | CI cost and wrapper defects | Per-job dependency and compile rebuilds (boost from source every job); whole-suite runs on every push; selection prefix/paste/bash-3.2 defects in the new lane wrapper | Cache upload/restore visible in lane traces; selection verified on synthetic change sets; wrapper verified under `/bin/bash` 3.2 |
| `3489c82e` | GAP-P-513 flaked red in the auth-off lane overnight (pipeline 32837, job `build:linux:auth-off`; two CI runs Dec 12-13; container repro 16/1000 at a 30 s bound and 3/500 at 5 s under a 2-CPU limit) | The case over-specified the stop race: when `stop()`'s step-4 abort removes the in-flight late-request entry before the posted handler start is picked up, the product legitimately answers the peer - an error response or a closed connection - without running the tool handler; the case demanded the handler ran and saw the rejection (gate open), which is unsatisfiable in that ordering, while the hazard it guards (a hang) is covered by both orderings | Probe-instrumented capture: 3 byte-identical red timelines vs the green baseline (missing handler-ping trio; the completion on the stopper thread = the abort path); the fixed case accepts all three stop-legal outcomes; container red->green: 0/1000 iterations and 0/20 full-binary runs on ubuntu 24.04 arm64, auth-off configuration, `--cpus 2` |

### K.2 Verification harnesses added this session

- qemu x86_64 containers (env on/off, 2-CPU vs 8-CPU controls) for platform-shaped defects.
- WinDbg break-on-AV launch mode on the SSH Windows laptop for x86_64 fault frames.
- Starvation and load probes (CPU burners, nice-starvation, concurrent child spawns) for
  starvation-shaped defects.

### K.3 Open items (not closed by this session)

- Residual of the exception-handover class: types the dispatch does not list cross as the
  stored object (dynamic type preserved), so a caller binding them can still race the
  settling thread's release; the jsonrpc router futures and the `HttpClientRuntime` blocking
  wrapper (`src/transport/http/http_client_runtime.cpp:1391`) do not hand over caller-owned
  copies at all. No red lane exercises those sites; recorded, not fixed.
- Address-sanitizer hygiene package completed after the declaration (`c4410cd9`,
  `32afdc5e`, `6b454c8b`, `3f831e11`, `5b397454`): every exit-leak class and the vptr
  false-positive are closed above. Remaining recorded items: `AdoptedExecutorWrapper` (adopted
  mode) still holds `shared_ptr<State>` and captures a strong keep-alive into posted handlers -
  a non-cyclic retention edge, flagged by the executor fix's author, not touched; the unlisted
  -type handover window and the two non-client handover sites above; the pipeline-duration
  exception below.
- Pipeline duration: the owner-approved M3-phase exception (about 40 minutes) stands, and on
  2026-12-13 the owner persisted a standing exception for push pipelines as well: they run
  to the Windows MSVC tail (about 40-50 minutes; the shared laptop runner is the structural
  long pole - pipeline 32845: 8 of 9 lanes green within 12 minutes, the Windows build about
  35). Per-job fail-fast monitoring still applies.
- Matrix lanes on CI: local verification complete; the confirming pipeline runs after the
  next push.
- Client-matrix ~Client-cancellation gap (2026-12-12, drop-cell redefinition): no cell asserts
  that destroying the client cancels a blocked exchange. `CellProbe::markPureDrop` skips effects
  (a)/(c) on every `drop` cell - correct for a drop made while a send thread holds the shared
  reference, since the client is then not destroyed - but the complementary path is untested:
  dropping the last handle while no send thread holds a reference must make ~Client cancel a
  blocked exchange within bound, with callbacks stopped and no leak. The matrix's `cm/pending`
  inbound handler parks an exchange on `pendingHandlerPromise`, yet every teardown fulfils that
  promise before the cleanup stop, so ~Client is never asked to cancel a park. The product side
  has the machinery - `client_core.hpp` documents ~Client as failing what is pending in the
  router, and `Core::destroy` calls `router_.stop` - but no cell proves it unblocks a parked
  exchange within bound. A dedicated destroy cell (park `cm/pending`, drop the last handle with
  nothing in flight, assert that the parked wait returns within the bound) would close this;
  recorded as a gap, not added.
- Shutdown delivery race (2026-12-13, found while closing out GAP-P-513): in some abort
  orderings the peer is answered by a closed connection instead of the error response - the
  abort's completion resume can race the deferred-wait establishment (the resume-dropped
  window documented at `http_server_runtime.cpp:1248-1251`), or the cancelled-defer-close
  path fails the request outright. The peer is notified either way and nothing hangs; the
  fixed case accepts the close as a valid stop answer. The delivery semantics (re-delivering
  a produced answer into a wait established after the resume, or settling before the close)
  are untouched - recorded, not fixed.

### K.4 Record cleanup (owner decision, 2026-12-12)

- The raw evidence captures under `.docs/requirements/concurrency-audit-2026-12-06/evidence-*`
  (20 dirs, ~22 MB) were deleted on the owner's decision: every gate is closed, the product sits
  ahead of the commits they recorded, and each round's conclusions and key numbers are quoted in
  this plan and in the tracked spot-check reports. Citations to those paths in historical
  records are now references to records that existed at the time and no longer do; the six
  audit reports remain (cited as plan inputs) and the directory stays uncommitted per D10.
  Two of the captures (`evidence-hsv-29a0ddfc`, `evidence-std-3dd94e1b`) were tracked on
  `rt/work` - the HSV and STD acceptance commits carry their files - so the untracked
  deletion did not remove them and the consolidation checkout restored them; a follow-up
  commit removes them from the tree under the same decision, and git history retains them.
- Same decision earlier the day: the untracked `tmp/` scratch (11 GB) was deleted, and eight
  stale worktrees with their branches (`t0/runtime-split`, `h0/a`-`h0/d`) were removed.

### K.5 The CI record at the `rt/work` tip, re-read (2026-12-18)

- Pipeline 32845 (`bdd0d146`) is not a full-suite record. Its change set touched one test
  file, so `tools/ci/run_ctest_lane.sh` ran only that test on each lane (the Linux Release
  lane's ctest ran for two seconds), and the interop, conformance, coverage and evidence jobs
  did not start.
- The last full-suite run of every lane is pipeline 32801 (`f4088b48`): green except
  `sanitize:linux:address` (the teardown matrix; fixed by `d9139ddc`, whose address-sanitizer
  lane ran the matrix green in pipeline 32822) and `evidence:collect`. `src/`, `include/`,
  `cmake/` and the build files are unchanged from `f4088b48` to the tip; tests, the evidence
  collector and this plan moved.
- `evidence:collect` never passed on `rt/work`. Replayed locally with the tip's collector over
  the lane artifacts of pipeline 32801, it reported 22 problems: three from the matrix failure
  above, and 19 scenarios that the Windows lane reports as skipped because their tests need a
  POSIX shell child, POSIX descriptors or signals, or the process thread count, which the test
  helper does not measure on Windows.
- Fix: an active registry scenario may name the record lanes on which its test skips itself,
  each with a reason (`"not_applicable": {"L1-unit-windows": "..."}`). The gate accepts
  `skipped` only on a named lane, still requires a pass on another lane, and reports a pass on
  a named lane as a stale declaration. The 19 scenarios carry the declaration. The same replay
  then reports the three matrix problems of `f4088b48` and nothing else.
- No commit of `rt/work` has a green full-suite record on every lane yet; the pipeline of the
  merge to `main` is the first run that can produce one (D27).

## Appendix L: M3 gate declaration (2026-12-12)

The owner declared gate M3 - the concurrency and lifetime model's implementation and
verification items - PASSED on 2026-12-12 for `rt/work` at `c189d2de`.

**Basis of the declaration** (the session record is Appendix K):

- Local gates per the lane definitions: full Release 141/141; auth-off 120/120 under the CI
  lane selection; teardown matrix 457/457 on Release and ASan with no ASan report; targeted
  ThreadSanitizer runs clean (`client_stateless` whole-binary and targeted, `client_model`,
  `http_client_model`, `stdio_model`, the TLS and conformance-streamable binaries); the
  repository checks and the evidence tooling green.
- CI: every lane green across pipelines 32776-32781 except the address-sanitizer
  full-suite selections over the pre-existing exit-leak hygiene classes (bisected to
  `8b499954`, byte-identical set failing since `b92e77ca`; holder chains and fix proposals in
  K.3); pipeline 32781's address-sanitizer lane (test selection) green.
- Residuals and open items: K.3 - the unlisted-type handover window, the router futures and
  the `HttpClientRuntime` blocking wrapper, the address-sanitizer hygiene classes, the
  `gap_router` vptr, and the owner-approved pipeline-duration exception for the M3 phase.

**Scope of the declaration**: it covers M3's implementation and verification items. M4's
declaration items remain future work; the hygiene package for the exit-leak classes was completed on 2026-12-12 after the declaration (K.1 rows `c4410cd9` through `5b397454`), with the recorded residuals in K.3.

## Appendix M: residual ledger (owner dispositions, 2026-12-12)

Decided by the owner on 2026-12-12 (D23, D24), after the convergence rules entered the
planning discipline: findings that do not block the close-out are recorded here with a
disposition and an unlock path. A ledger entry is a scheduled decision, not a silent
demotion, and no entry reopens a closed row by itself.

| ID | Item | Disposition | Unlock path |
|---|---|---|---|
| L-1 | D20: flow control for the messages a server sends to a client. The ordered callback queue (`Router::enqueueCallback`, `src/jsonrpc/router.cpp`) has no bound; remark M3-R4 | Deferred (D23); D20's "in M4" placement is superseded; M4 and M5 close without it | A named follow-up package or a new owner decision |
| L-2 | The 107 runner matrix prefix cells (`cells_server.json`; STD-4 enumeration: 52 pass - 51 intermittent-marked plus one unmarked cell that failed its x5 protocol - 44 timeouts and 11 fails). Their reasons cited pre-HSV mechanisms (G-13, G-74, G-33, G-02) that are closed | Reasons rewritten to ledger pointers in the close-out hygiene commit; the outcomes in `observed`/`intermittent` stand as dated records; diagnosis deferred to the post-merge backlog | A diagnosis session promotes a cell (reason rewritten from findings, status `pass`, x5 protocol) or rewrites its reason; `run_cells.py --status prefix` enumerates |
| L-3 | The CM-P-702 ratchet ("no cell is left to do") | Retired with its registry scenario and test case (D24): exhaustive coverage is backlog, not a done criterion. The active guards remain CM-N-701 (table integrity) and CM-P-701 (the 457 pass cells) | Re-add the ratchet when the L-2 backlog empties or the owner chooses exhaustive coverage as a done criterion |
| L-4 | The K.3 open items: the unlisted-type exception handover window (the router futures, the `HttpClientRuntime` blocking wrapper); `AdoptedExecutorWrapper` strong retention; the `~Client`-cancellation matrix gap; the pipeline-duration exception | Accepted with records (D24); none blocks the close-out | Handover: extend the dispatch table or audit the two sites. Retention: a weak-capture pass on adopted mode. Cancellation gap: the dedicated destroy cell. Duration: per-pipeline owner exceptions |
| L-5 | The H.5/I.5 documented caveats (the frame-hold self-join edge family, the restart race at the skip-join site, synchronous `handleRequest` with a deferrable handler, the in-flight-task gate race, the EOF-frame inconsistency) | Remain documented caveats at their code sites; no owner action | Each names its own follow-up slice in H.5/I.5 |

## Appendix N: merge of the M4 scope, AUX record and the allow-list audit (2026-12-18/19)

### N.1 Merge and the first full-suite CI record

- `rt/work` at `fda34fe0` was merged to `main` as `a4cbd156` (merge request 13) on 2026-12-18, after
  the evidence gate fix of K.5 and local gates on macOS: Release 271 gating tests, auth-off
  120, AddressSanitizer 141, ThreadSanitizer 141, repository checks 7 of 7.
- Pipeline 32968 on `main` at `a4cbd156`: 14 of 14 jobs green in 86.6 minutes. Every lane ran
  its full suite (`run_ctest_lane: full suite (selection: ALL)`); `evidence:collect` wrote and
  verified ten evidence records for the commit - its first green run. This is the full-lane
  record D27 names for the M4 declaration. The declaration is the owner's and is not recorded
  here.
- The merge request started a second pipeline on the merge-request ref (32967); it was
  cancelled at once. The push of `rt/work` itself ran with `ci.skip`.

### N.2 AUX: what was built (branch `aux/work`, from `a4cbd156`)

| Rows | Result |
|---|---|
| G-46, G-55 | `LoopbackRedirectReceiver` is a handle over a shared core; destruction is a `stop()`; one promise per wait; `stop()` wakes a parked waiter. GAP-N-951, P-951, P-952, N-952 promoted |
| G-47 (auth half), G-48, G-49, G-51 | `JwksCache` has no thread of its own. A retrieval runs on the refresh executor when one is set; without one a blocking `resolve()` runs the retrieval it waits for on its own thread and `resolveAsync()` uses the runtime's blocking executor. Each retrieval has a deadline timer; waiters are completions answered exactly once; destruction cancels the retrieval in flight. The server's second verification pass no longer blocks an I/O worker. GAP-P-901 to P-906, P-908, N-902, N-903 promoted (P-901 to P-904 already passed before the change and prove nothing about it) |
| G-50 | Dissolved (D22); GAP-N-901 deleted |
| G-52 | The token and discovery single flights are waiter lists answered outside the lock; followers are answered when the leader ends, on `rebind()` and on `stop()` or destruction; a nested `accessToken()` from the provider's own acquisition runs one nested acquisition, a further one is refused. GAP-P-953 promoted, GAP-N-954 added |
| G-53 | The session's stop reaches the built-in token request and the discovery retrievals (`exchangeHttp` with a stop token). GAP-P-956 now asserts that the connection closes |
| G-54 | The DNS preflights of discovery, registration, token endpoint and server card go through one helper (`src/auth/bounded_exchange`). A lookup runs on one of four lookup threads owned by the runtime, with a deadline for its caller; when none is idle it runs on the calling thread, bounded by the system resolver as before |
| G-57 | Concurrent dynamic registrations through one credentials store for one issuer make one registration. GAP-N-953 promoted |
| G-71 | The compiled-schema cache and the process-wide validators are never destroyed; the jsoncons statics a compile reads are constructed before the first runtime, and a compile that starts once they are being destroyed is refused. GAP-P-806 promoted |
| G-56 | The header comments of the JWKS cache, the verifier, the provider, the session and the loopback receiver were rewritten from the code; `docs/` and Appendix C are REL's |

Scenario fates of D22 carried out: GAP-P-907, GAP-P-909 and GAP-N-901 deleted with their
helpers; GAP-P-905, P-906 and N-953 stand and are promoted. GAP-P-910 stays `prefix` (N.5).

Public additions (none of the changed types exists at `v0.2.5` except
`LoopbackRedirectReceiver`, whose signatures are unchanged): `JwksCacheOptions::runtime`,
`LoopbackReceiverOptions::runtime`, `CachingAccessTokenProvider::stop()` and its
constructor with an acquisition wait timeout. Appendix C does not list them yet.

### N.3 Named behaviour changes

1. A parked request is verified again at most once; a repeated verification that still does
   not match the request is answered 401 `invalid_token`.
2. A re-deferring pass is marked on its own result; an application answer with status 0 is
   answered 500 and never written to the wire.
3. `stop()` waits for a second pass that is already on its way; a pass that starts after
   `stop()` settled its request answers 503 without running the handler.
4. With an asynchronous token verifier and no verification executor, a request whose
   verification had to wait is answered 503 by `stop()` at once, as with an executor.
5. A deferred request whose server is gone when its verification completes is answered 503.
6. `LoopbackRedirectReceiver::stop()` ends a parked wait with a network-failure error; a
   second concurrent waiter is refused; a moved-from receiver behaves like a stopped one.
7. Followers of a token acquisition have no deadline of their own unless the application
   gives one.
8. A schema compile during process exit can be refused with "Schema compilation is
   unavailable while the process exits."; validation against cached schemas keeps working.
9. A runtime that owns its threads starts four lookup threads with its first authorization
   or discovery lookup, and constructs the JSON-schema statics when it is created (measured
   once: about 0.5 ms on the first `Runtime::create`).

### N.4 Review rounds

Four rounds by reviewers that had not seen the implementation; each fix has a regression
that failed on the tree before it.

| Round | Findings | Disposition |
|---|---|---|
| 1 | P1: auth exchanges starved on the shared blocking pool (eight callers, none served). P2: one resolver thread shared with the transports; the re-deferral flag race that sent an empty 200 (older than AUX on the handler path); a retrieval outliving its cache; an exit-time compile reading destroyed statics | All fixed |
| 2 | P2: four stalled lookups starved every lookup; shutdown waited for a queued lookup; a blocking `resolve()` on the blocking pool waited behind itself. P1 remainder: exit-time compiles outside the shared runtime's join | All fixed; the two tests that had been rewritten to assert retrieval off the calling thread (JWV-P-308, JWV-P-404) were restored to their original assertions |
| 3 | P2: a handler could start after `stop()` returned when a pass was already hopped (older than AUX for the executor branch). P2, Windows, reasoned: the exit sentinel's join could hang process exit | Fixed; on Windows the sentinel closes without joining |
| 4 | P1, narrow: a pass handed over after `stop()` closed the scope could start its handler after the deferred-request deadline released the covering hold | Fixed with the reviewer's change; no fifth independent round was run |

### N.5 Open after AUX (for the owner)

1. **Allow-list approvals.** Five entries are new or raised against `main` and carry no
   `approved_by`, so the lint lane's `--against` check fails until they are approved:
   `src/auth/client_registration.cpp` mutex (new), `src/auth/oauth_token_endpoint.cpp`
   future_wait (new) and mutex (1 to 2), `src/auth/resource_authorization_session.cpp`
   future_wait (new) and mutex (new). Four of the five are primitives that moved out of
   public headers, which the check does not scan. The remaining AUX entries were relabelled
   `keep` with justifications; six `jwt_jwks_cache.cpp` entries and three deferred
   `this_capture` entries are gone.
2. **GAP-P-910** (a `resolve()` on the refresh executor's own thread with an unbounded
   `fetchTimeout`) cannot be made to answer without breaking JWV-P-311, which requires
   waited-for retrievals on the refresh executor. It stays `prefix`; the header states the
   restriction. Decision needed: delete it, or change JWV-P-311.
3. **`stop()` and a handler that deferred its answer.** After a deferred verification,
   `stop()` answers 503 at once to a request whose handler is still working on a deferred
   answer, and that answer is dropped. This is the HSV behaviour for the executor branch
   (pinned by a GAP case) and now also applies to the asynchronous verifier. It contradicts
   the sentence in `http_server_runtime.hpp` that `stop()` waits for an in-flight handler.
4. **Stop delivery** to a built-in exchange needs a free I/O thread of its runtime and never
   arrives on a manual runtime nobody drives; the deadline then ends the exchange
   (documented). Changing it means changing `CancelSource`.
5. **A custom `tokenHttpExecutor`**: the SDK's own DNS preflight of the token host ignores the
   session's stop (30 s per hop). The stop would have to pass through
   `detail::validateTokenEndpointHost`, `executeTokenRequestWithPolicy`, `requestToken` and
   the grant closures of both providers.
6. **`Runtime::shared()` after its static is destroyed** is undefined behaviour for every
   caller during late exit; the auth helpers now reach it too. Fix shape: a holder that is
   never destroyed, ended by an `atexit` handler.
7. **Not from AUX, found by the reviewers:** `Validator::validateInstanceAgainstSchema`
   overflows the stack on a self-referencing `$ref` (a peer-supplied schema can crash the
   process) and throws on `{"enum":3}`; the matrix cells
   `token-provider-or-verifier/drop` crash with SIGSEGV although their record says timeout;
   the cell `runner-stateful/request-in-flight-with-timeout/two-origins-at-once/stop` is
   intermittent and not marked so.
8. **Tests that still assert little:** GAP-N-902 checks header text; GAP-P-901 to P-904 use
   the metadata route as "the other request"; GAP-N-951 shows its defect only under
   ThreadSanitizer.
9. **Windows:** the lookup threads, the exit sentinel without a join and the two child-process
   regressions (skipped there) have not run on Windows.
10. **`HttpResumeFunction` called more than once.** Its public comment says only the first call
    counts, but the runtime runs every continuation handed to it while the wait is open. A
    pass over the request is covered by the gate; a continuation that is plain application
    code is not. Not changed, not tested.

### N.6 Audit of the 17 allow-list entries labelled SRV, HSV and STD

Read-only audit by a reviewer agent on 2026-12-18 (code read, nothing built). All 17 entries
are stale under their labels. No fix has been started: starting one is the owner's call.

| # | Finding | Kind |
|---|---|---|
| 1 | The 20 core-handler lambdas of `src/server/server_core_handlers.cpp` capture the server core as a raw pointer. A handler that drops the last `Server` handle on a bare server (no runner) frees the core, and the wrapper then reads it (`respondModernDecorated`, `launchModernToolTask`). Both runners keep the server alive, so only a bare `Server` is exposed; the matrix has no such cell | Defect (use after free), reasoned |
| 2 | `src/server/streamable_http_runner.cpp` still owns two live `boost::asio::thread_pool`s (a 4-thread completion pool per runner and a 2-thread session-stop pool), against rule M1, row CM-01 and the `sharedCompletionPool` row of Appendix C. The "+4 idle threads" of the H.3 and I.3 thread records probably come from here | Work not done |
| 3 | The blocking `loadStatelessServer` path (from `handleNotification` and `handleResponse`) never runs the deferred stateless re-entries, so a request deferred behind it gets 503 after the 30 s deferral timeout and `stop()` waits that long | Defect, reasoned |
| 4 | `waitLocked` in `src/util/tasks.cpp` takes a lock by reference (target: none outside auth) | Work not done, no hazard |
| 5 | Four deferred `this` plus keep-alive captures in the HTTP server POST and legacy paths, the runner's deferred completion, and the live-tail close relay are safe but not in the target form | Work not done, no hazard |
| 6 | Eleven entries are leaf mutexes or immediate lambdas and need only a real justification and the label `keep` (texts drafted in the audit); the transport mutex's current text is wrong, and the relay mutex is not a leaf (order relay, then transport) | Text, owner approval |

The `tasks/result` wait named in section 6.8 is done (`onTaskTerminal`); the condition variable
that remains in `tasks.cpp` serves the task-input wait and the bounded cancellation wait.

### N.7 Local gates of the AUX tree (macOS, 2026-12-19)

Run on the working tree that the AUX commit records, after the last fix: Release with the
interop and conformance lanes 272 of 272 (the nine known-gap tests excluded, as the lanes
expect them to fail); auth-off 120 of 120 plus the disabled-client test; AddressSanitizer 142 of
142; ThreadSanitizer 142 of 142; repository checks 7 of 7; the concurrency policy at 120
enforced matches against 61 entries (129 against 65 on `main`). Not run: Linux, Windows, the
coverage lane, GitLab CI - the branch is not pushed, and the lint lane would refuse the five
unapproved allow-list entries of N.5.

### N.8 The batch of 2026-12-19 (decision D28)

**Owner approvals carried out.** The five entries of N.5 item 1 carry `approved_by`; the 17
entries of N.6 are gone or relabelled `keep` with justifications. The policy record is 83
enforced matches in 55 entries, every one labelled `keep` (129 in 65 on `main`).

**What the batch changed.**

| Area | Change |
|---|---|
| Server core (N.6 row 1) | The use after free was reproduced under AddressSanitizer on five modern request paths. The core handlers are registered after the core is shared and hold it weakly; a handler that drops the last handle is answered with its own result on the threaded and the manual path, and the core is freed when the handler returns |
| HTTP runner (N.6 rows 2, 3, 5) | No thread pool is left: a runner creates no thread (thread-count cases on macOS and Linux semantics). A closed session's server stops asynchronously (`Server::Core::asyncStop`, built on the new `AsyncScope::onIdle`), so no runtime thread waits inside it; the registry keeps the server until it has stopped. Requests deferred behind a stateless creation that a notification started are answered at publication. The runner's state is shared and every registered callback holds it weakly; the request frame holds it for its duration |
| Teardown-matrix crash | Root cause: the last runner handle released inside a token verifier freed the runner's state under the request frame (a product defect, not the rig). Nine `token-provider-or-verifier/drop` cells promoted to `pass` |
| HTTP server | `stop()` waits for a handler that deferred its answer, also when its first call is still running (D28). A resume function delivers its first call and the calls the SDK announced; any other call is dropped. Four deferred lambdas became member functions; the live-tail close relay and its mutex are gone |
| Auth | A session's stop reaches the SDK's DNS check of the token host for a custom token executor and ends the hops of a token request. GAP-P-910 deleted. GAP-P-901 to P-904 use a real authorized request and fail under a server-wide lock |
| Tasks | The helper that took a lock by reference is inlined |
| Schema validator (not concurrency; N.5 item 7) | Both reported cases reproduced: a reference cycle that consumes no instance overflowed the stack inside the pinned jsoncons' evaluation, and a non-array `enum` threw out of the validator. The validator now analyses the reference graph before every compile and refuses what it cannot bound; evaluation runs inside the catch boundary; evaluation depth, JSON nesting (1024), regular expressions (2,048 bytes, 32 nested groups) and deep comparisons (8 levels under `uniqueItems`, `const`, `enum`) are bounded; refusals are cached. At pinned-schema load the generated `JSONValue`, `JSONObject` and `JSONArray` definitions of 2026-07-28 and ext-tasks are replaced by their `schema.ts` meaning, so `null` and fractional numbers in JSON-typed fields validate and plain JSON data is limited only by the nesting limit. An opt-in fuzzer (`MCP_SDK_SCHEMA_FUZZ`) is in `tests/perf/` |

**Review of the batch.** Two rounds by reviewers that had not seen the work. Round 1: a
closed session's stop held a thread of the shared blocking pool that its own task work needed
(deadlock with as many closing sessions as blocking threads) - fixed by the asynchronous stop;
a frame-holding request whose first handler call ran at `stop()` was closed unanswered - fixed.
Round 2: making a second concurrent `stop()` wait, which this batch had added, deadlocked two
stops made inside the work of two servers - reverted; a `stop()` that finds another in progress
returns at once, as before, and the headers now say that only the call that ends the run
carries the guarantee.

**Consequences of D28 that the owner should know.**

1. A `stop()` or a drop of the runner made from inside the tool handler that is to answer the
   request returns only when the deferred-request timeout ends that request (30 s by default,
   never when the timeout is not positive), and the client gets 503. This was already so for
   requests verified without waiting (matrix cells `runner-*/idle/request-handler`, ledger
   L-2); D28 extends it to requests whose verification waited, and four cells
   (`runner-*/deferred-token-verification-pending/request-handler/{stop,drop}`) went from
   `pass` to `prefix`. A reviewer's design to exclude the calling handler's own request: start
   the router's handler inline on the pass's thread in concurrent mode, so the handler runs
   as a frame that `join()` already excludes. Not built.
2. With stops no longer waiting for each other, the matrix cells
   `runner-stateful/request-in-flight-with-timeout/two-origins-at-once/stop` and
   `runner-stateless/task-running/two-origins-at-once/stop` fail intermittently: the matrix
   judges every `stop()` return, while the documented contract gives the guarantee to the
   call that ends the run. Their records say so; the matrix rule and the contract have to be
   brought in line.
3. A handler-executor thread still waits in the runner's stateless creation (the condition
   variable that remains there) for as long as the application's factory runs.
4. Still open from N.5: stop delivery to a built-in exchange (item 4), `Runtime::shared()`
   after static destruction (item 6, next branch), Windows runs (item 9). Closed by the
   batch: items 1, 2, 3, 5, 10 and the matrix crash of item 7.
5. The schema validator's graph analysis mirrors how the pinned jsoncons 1.7.0 resolves
   references. Two security reviews each found inputs the mirror accepted and jsoncons then
   recursed on without end (eight classes in all); each class is closed, where possible by
   refusing the construct, and the last fuzz runs (about 3.2 million schemas, Release and
   AddressSanitizer, 512 KiB stack) found no crash, hang or escaped exception. This is evidence,
   not a proof: a jsoncons upgrade must re-run the fuzzer, and a sound alternative would be to
   accept only reference forms the SDK resolves itself. Known limits left as they are, bounded
   only by the message size: quadratic `uniqueItems` on large arrays (4 s for 50,000
   integers) and backtracking patterns on long strings (48 s for `a*b` on 50,000 characters).
   New refusals a legitimate schema could meet: member names with a percent triplet beside
   pointer references, identifiers with a pointer fragment, duplicate identifiers or anchors,
   mixed dialects, patterns over 2,048 bytes, `const`/`enum`/`uniqueItems` values nested deeper
   than 8, recursion deeper than the default depth of 192 (about 63 levels of a recursive JSON
   value). Validation of a cached schema costs about 3 to 6 percent more than on `main`, a first
   compile 7 to 15 percent.

**Local gates of the batch tree (macOS, 2026-12-19/20, on an otherwise idle machine).** Release
with the interop and conformance lanes 272 of 272 (the nine known-gap tests excluded);
auth-off 120 of 120 plus the disabled-client test; AddressSanitizer 142 of 142;
ThreadSanitizer 142 of 142; repository checks 7 of 7. In the last full run one case failed in
all four configurations - an exit-time schema test that expected a compile diagnostic for a
schema the validator now refuses before compiling; the test was corrected and its binary
re-run green in all four. An earlier full run under the load of three reviewers (load average
above 50) failed three client stop-table timing cases; they passed five of five when re-run
and in every later full run. Not run locally: Windows, coverage, auth-off on Linux.

**Linux gates of the batch tree (ubuntu 24.04 arm64 container, gcc-14, 8 CPUs, 2026-12-20).**
Release 156 of 156. The AddressSanitizer and ThreadSanitizer lanes, which no local macOS build
replaces (macOS has no LeakSanitizer; clang's instrumented frames are smaller), each failed two
of 142 on the first run; all four are closed and re-run green there:

- `gap_auth_jwks`: a leak cycle in the test's resume log (a stored continuation keeps the second
  pass, which keeps the log's resume function). The log is now held weakly, as in the JWT
  server test.
- `schema_validation`: under GCC's AddressSanitizer the evaluation at the depth limit overflowed
  the 512 KiB worker stack at 96 levels. That lane's worker gets 2 MiB; the 512 KiB guarantee
  is stated for uninstrumented builds and holds in the Release run.
- `auth_bounded_exchange`: both callers of one failed registration read the same exception
  object; ThreadSanitizer does not see the reference count that orders its destruction. The
  test keeps the exception until both callers are joined.
- `gap_auth_flow`: the loopback receiver threw a copy of the error it still held, and copies of
  a `std::runtime_error` share one message buffer. It now throws a new error (product change,
  `loopback_receiver.cpp`).

After the fixes the four auth binaries passed 15 of 15 runs each under ThreadSanitizer. GCC also
reported the runner's own default-options constructor initialising its deprecated pool fields;
it now value-initialises through the options' constructor.

**Branch name.** `aux/work` is pushed as `auth-aux/work`. `AUX` is a reserved device name on
Windows: the Windows runner could not create `refs/remotes/origin/aux/` and its job ended in
`get_sources` before any build step (pipeline 33029, cancelled on that job). Where this plan
says `aux/work`, the pushed branch is `auth-aux/work`.

**What the pipelines of the branch found (2026-12-20).** Pipeline 33030 (first push, full suite):
MSVC refused five test constants that lambdas read without capturing them (C3493); they are
`static` now. Pipeline 33032 was started through the API to get a full-suite run on that fix and
did not give one: `tools/ci/select_tests.py` fell back to `HEAD~1..HEAD` whenever a pipeline had
no base commit, so its lanes ran four tests and the evidence gate reported the rest as not run.
The twelve other jobs that finished were green (coverage was cancelled), Windows on its full suite. A pipeline
without a base commit now runs everything, as the lane comments always said. The same gate run
showed GAP-P-806 skipped on Windows without a declaration; it carries `not_applicable` now.

**Record of the branch: pipeline 33033 on `075451e3`.** 14 of 14 jobs green, every lane on its
full suite, evidence gate green. Wall time 143 minutes, all of the excess in the coverage lane:
8,583 s against 5,098 s in pipeline 32968, seven minutes under its 150-minute job timeout (the
legacy mode alone took 64 minutes). Every other job had finished after 47 minutes. This is over
the 90 minutes accepted in D27 and is open for the owner: the lane needs a shorter run or a
longer timeout before the suite grows again.

## Appendix O: M4 gate declaration (2026-12-19)

The owner declared gate M4 - server core and tasks, the HTTP server runtime, transport and
runner, and the stdio server half - PASSED on 2026-12-19 (D28) for `main` at `a4cbd156`.

**Basis:** pipeline 32968 on that commit (N.1): 14 of 14 jobs green, every lane on its full
suite, ten evidence records written and verified; the M4 observables of section 12 as
recorded in I.6.

**Open against the declaration, by the owner's choice to declare first:** the findings of the
audit N.6 lay in the M4 scope and were not visible to any lane at `a4cbd156`; they are fixed
on `aux/work` (N.8), together with the two consequences of D28 that N.8 lists, and reach
`main` with the next merge. The runner matrix backlog (ledger L-2) stands as before.

## Appendix P: second merge and the M5 branch (2026-12-19)

### P.1 Merge

`auth-aux/work` was merged to `main` as `34626cd5` (merge request 14). `main` had not moved since
the branch was created, so the merge commit has the tree of the branch; its pipeline was skipped
and pipeline 33033 (N.8) is the record of that tree. The GitHub mirror was fast-forwarded to
`34626cd5` (D29 g). Work towards M5 is on branch `m5/work`.

### P.2 The M5 branch (decision D29)

| Area | Change |
|---|---|
| Coverage lane | The lane spent 56 to 65 percent of its time in `lcov`: without `libjson-xs-perl`, lcov 2.0 parses gcov's JSON in pure Perl on one core, and the initial capture ran once per mode with identical output. The driver takes `--mode`, captures the initial state once, passes `--parallel` to lcov 2.x and prints step durations; the job is a matrix over the two modes with a 60 minute timeout. Measured in a 4-CPU container on one build, mode stateless: 1863 s before, 664 s after. The percentages of two runs differed by 13 lines on timing-dependent paths (89.41 against 89.38 percent); capturing one data set under both settings gave byte-identical tracefiles |
| Runner and `HttpServerRuntime` stop rule (D29 b) | A `stop()` from outside the work returns only when the run has ended, also as a second caller; one from inside the work - a frame of any server or session of the runner, an HTTP handler frame, an I/O thread of the runtime - returns at once while another stop is in progress. The destructors follow the rule; `start()` waits for a stop in progress and throws from inside the work. The combined runner always calls the inner `stop()` |
| Requests the runner's stop finds | Before the HTTP runtime stops, each server takes no new inbound request and answers every request whose handler is not running, a legacy handler's pending future included; servers published during the stop are covered. This was the cause of the 26 `legacy-handler-future-pending` cells: the stop waited for a deferred answer that only the later server stop produced |
| Teardown matrix | All 102 `prefix` cells of the runner pass 15 of 15 (5 Release, 5 AddressSanitizer, 5 ThreadSanitizer) and are promoted: 50 + 1 that only needed the protocol, 26 by the change above, 22 under DEV-5 with the rig's `deferredRequestTimeout` at one second, 3 by the stop rule. The table reads 254 `pass`, 340 `na`. CM-P-702 is restored in its strict form; ledger rows L-2 and L-3 are closed |
| `Runtime::shared()` at process exit | The shared runtime and the retired-worker registry live in one object that is never destroyed; an exit handler registered at first creation shuts the runtime down. Afterwards `shared()` returns the shut-down runtime and calls made on it fail at once |
| Stop delivery to a built-in exchange | `CancelSource::Token::subscribeInline` for SDK leaf callbacks (section 6.3); both sites of `bounded_exchange.cpp` use it; the exchange no longer needs the shared runtime |
| Scenario registry (D29, re-pointing) | Of the 35 planned CM scenarios 21 are bound to existing cases, 6 are written (`http_server_model_test.cpp` and two model files), 2 are retired (CM-P-062: the retry branch cannot fire in the shipped client; CM-P-250: a fact about history, not a test). Six stay planned: CM-P-252, CM-N-253, CM-N-255 (lane L7 writes no evidence record) and CM-P-256, CM-P-901, CM-N-902 (lanes L8 and L9, local). Rows CM-01 to CM-16 are `required`; CM-17 and CM-18 are not, for the lanes just named. GAP-N-902 is deleted |
| Smaller defects found on the way | A server configured with `ServerConfiguration::runtime` alone started the shared runtime (process threads 4 to 30); a moved-from `StdioServerRunner` dereferenced null; a session whose last reference an application thread dropped after its runner freed the runtime under its own members |
| REL | `docs/concurrency.md` (80 active scenarios cited), `docs/migration_0.3.md`, thread-safety sections in seven headers, the stale statements of the analysis corrected, changelog, `[[deprecated]]` on `Server::applySharedThreadPools`; sections 6, 11 (DEV-1 invoked, DEV-5 to DEV-9) and Appendix C of this plan |

### P.3 Reviews

Two reviewers that had not seen the work, then one narrow review of the fixes. Every finding was
reproduced by its reviewer unless marked reasoned, and each fix has a regression that failed
first.

Round 1, stop rule: an error reporter called after a route handler threw still held the HTTP
handler frame but not the runner's, so its `stop()` joined a stop that waited for it (deadlock);
the stop answered a request whose handler was just being started, and the handler then ran with
its answer dropped (`handlerRunning` is now set where the start is taken); a server published
during the stop missed the new step. Round 1, exit: `stop()` of an HTTP server hung once its
runtime was shut down (the acceptor close stayed queued in a strand nothing ran any more), also
with a request in flight; a streaming `HttpClientRuntime::execute()` in flight at shutdown never
ended. Round 2, on the fixes: the stop on a shut-down runtime joined the runtime's threads while
one of them waited for that stop (deadlock); a shut-down runtime with an open connection was
never freed (found by LeakSanitizer in the Linux container as well); `start()` reassigned state
that a session of the previous run still read.

The HTTP server now closes its acceptor on the stopping thread under its lifecycle lock, keeps
its state per run, and its sessions hold the runtime only until the runtime is shut down.

### P.4 Open after the branch

1. Calls of `Client` and `Router` that are in flight when their runtime shuts down are not ended,
   also not by their timeout (the timer no longer runs). Documented; the order "stop clients,
   servers and runners before their runtime" is the contract. A fix must fail the requests
   without running application completions on the thread that calls `shutdown()`.
2. A continuation resumed in the instant its runtime shuts down stays queued in a strand and,
   when it owns the runtime (the runner's does), keeps the runtime allocated: a leak, neither a
   hang nor a use-after-free. Proposed: shut the strand service of each owned context down in
   the runtime's shutdown; not done because that service is internal to Boost.Asio.
3. On an adopted runtime `shutdown()` cannot join the application's threads, so the socket
   shutdown of a stop on a dead adopted runtime is not proven race-free.
4. `routerOptionsOverride->runtime` wins for the router while task work uses the server's
   runtime; `StdioServerRunner`'s move assignment drops the assigned-to runner without stopping
   it. Both read from code, not fixed.
5. Windows: the bounded child wait in `tests/runtime_test.cpp` was written without a Windows
   host; the exit cases and the descriptor-count cases skip there (DEV-9).
6. From N.8 and the ledger, unchanged: the handler-executor thread waiting in the runner's
   stateless creation, L-1 (DEV-8), L-4, L-5, the schema validator's stated limits.

### P.5 Local gates and the L8 and L9 records (2026-12-20)

On the tree of `db1ba5e1` plus one test-rig correction (below):

| Lane | Result |
|---|---|
| macOS Release with the interop and conformance lanes | 273 of 273 (the nine known-gap tests excluded) |
| macOS auth-off | 121 of 121, plus the disabled-client test |
| macOS AddressSanitizer / ThreadSanitizer | 143 of 143 each |
| Linux container, gcc-14, Release | 157 of 157 |
| Linux container, AddressSanitizer with LeakSanitizer | 143 of 143 (first run of the branch: two binaries leaked, P.3 round 2) |
| Linux container, ThreadSanitizer | 143 of 143 |
| Repository checks | 7 of 7; concurrency policy 83 matches in 55 entries, every entry approved |

**L9 benchmark** (`mcp_sdk_bench_roundtrip`, full run, Release, macOS, load average 7.5; record
kept uncommitted beside the audit reports), 8 scenarios, 0 background errors:

| Scenario at 64 | req/s at T0 | req/s now | p50 ms at T0 | p50 ms now |
|---|---|---|---|---|
| stdio `ping` | 47185 | 110312 | 1.277 | 0.582 |
| stdio `tools/call` | 37064 | 97933 | 1.696 | 0.651 |
| HTTP `ping` | 5780 | 21848 | 10.979 | 2.836 |
| HTTP `tools/call` | 5645 | 19366 | 11.330 | 3.167 |

Within the threshold of D12 on every scenario. Idle thread budget: 26 threads of the shared
runtime, none added by an idle client, an idle HTTP runner or an initialized HTTP client.

**L8 soak** (ThreadSanitizer, macOS, four at a time): the twelve binaries this branch changed,
200 runs each. Eleven passed 200 of 200 with no report. `gap_http_runner` failed once, at run 56,
in a test rig: the 202 for `notifications/initialized` reaches the peer before the server has
handled the notification, and the rig sent a server request in that gap. The rig now waits
until the session operates (the matrix rig already did); with it the binary passed 200 of 200
again. The whole `concurrency` label takes
eleven minutes per pass under ThreadSanitizer since the matrix belongs to it, so the lane's
original form (the label, 200 times) is no longer practical; the soak is scoped to the changed
binaries, as at M2 and M3.

### P.6 Pipelines of the branch

Pipeline 33054 (first push, full suite) stopped at the Windows build: MSVC rejects a local
struct whose member initialiser names a local enumeration (C2280); the two types are at
namespace scope now. Pipeline 33056 (full suite) had thirteen jobs green - the two coverage
jobs took 34 and 41 minutes, against 143 minutes for the single job of pipeline 33033 - and
the Windows lane failed one binary: two new cases build an order of events that needs a
readiness reactor (a request or an accept found between two tasks on the only I/O thread and
delivered after the second); a completion port delivers it before, so the request is served
within the first run, correctly. Both cases skip on Windows with that reason.
Pipeline 33058 stopped at the stateless coverage job: a lifetime case asserted that a runtime is
gone the instant its last application-held reference is dropped, while the connection's
cancelled operations may still finish on the runtime's threads for a moment after `stop()` has
returned. The case now waits for that (bounded). The five changed binaries then passed 12 of 12
runs each in a Linux container limited to two CPUs with two busy loops beside them.

**Record of the branch: pipeline 33064 on `e78e796c`.** 15 of 15 jobs green, every lane on its
full suite, evidence gate green, 49 minutes wall (the Windows build and the Linux
ThreadSanitizer lane are the long poles at 47 minutes; the two coverage jobs took 23 and 33
minutes). This commit, with the L8 and L9 records of P.5 taken on its code, is the candidate for
gate M5; the declaration is the owner's.

### P.7 The open items of P.4 (owner instruction of 2026-12-20: "resolve the still open things")

Work on `m5/work` after pipeline 33064. The candidate named above no longer is one: the product
code changed, so the M5 record is the pipeline of this batch's commit, and the L8 and L9 records
of P.5 have to be taken again on it.

| P.4 item | Result |
|---|---|
| 1. Calls in flight at a runtime's shutdown | Closed. The shutdown ends every outbound request of a router (client, server) on the runtime with "Runtime shut down before response was received."; futures are ready when `shutdown()` returns, for every caller of it (a second caller waits for the delivery). Response callbacks are queued and run at the next drain, not inside `shutdown()`. A probe ended by the shutdown leaves the protocol era unresolved. The idle continuation of a router (a runner's asynchronous server stop) is handed to the next drain as well |
| 2. Continuation queued in a strand at shutdown | Closed without Boost internals: work handed to a connection's strand is owned by the run's registry, the strand queue holds a ticket; owned and manual runtimes release it at shutdown, an adopted runtime leaves it to the application's context, and a closure destroyed unrun releases it |
| 3. Stop on a dead adopted runtime | Closed: a real race existed. Connections are shut down directly only where no other thread can still run them (threads joined, or inside a manual runtime's `poll()`); otherwise they stay with their context |
| 4. Router runtime override; `StdioServerRunner` move assignment | Closed: one runtime per server, a conflicting `routerOptionsOverride->runtime` is refused at construction; move assignment stops the replaced runner (GAP-P-415) |
| 5. Windows child wait | Corrected against the Microsoft documentation (path quoting, report variables, flush, bounded wait after `TerminateProcess`); a case runs both paths on every platform. First executed by the Windows lane of this batch's pipeline |
| 6. Stateless creation wait | Closed: no thread waits. Messages arriving during a creation are deferred in one first-in-first-out queue (at most 1024 notifications) and handed on by the creator; a failed creation settles every deferred message with the failure after one factory call; a server whose creation ends after the stop began is never published (stateless and single-server form) |
| Six planned scenarios | Active: CM-P-252, CM-N-253, CM-N-255 from the lint job's policy record (lane L7, against the T0 allow-list of `69bf20e2`; `moved_from` for a moved site); CM-P-256, CM-P-901, CM-N-902 as milestone scenarios (`lane_kind`), verified when a local L8/L9 record is present and reported as not run otherwise. Rows CM-17 and CM-18 are required |

Unchanged by decision: L-1 (DEV-8), L-4, L-5 and the schema validator's stated limits.

**Reviews.** Two rounds by reviewers that had not seen the work, each followed by fixes with
regressions that failed first. Round 9: a leak and use-after-free when an adopted runtime's
context is destroyed with work parked (P1); a second concurrent `shutdown()` returning early;
unbounded and reordered deferred notifications; nested creation retries. Round 10, on those
fixes: an adopted runtime's shutdown dropping answers its running context would have delivered
(P1); a failing factory called once per queued message (P2); two deadlocks of a server or
runner destroyed inside the shutdown's delivery; a stopping stateless server left published.
No third round was run on the round-10 fixes. Fixing them turned up two more defects, both
fixed with regressions: the single-server form of the runner published a stopping server like
the stateless form did, and the code that keeps an overtaken stateless server waited for that
server's handlers, which deadlocked a `stop()` made by the handler of a message the creator had
handed on.

**What the Linux lanes found (container, before any push).** macOS was green; the three Linux
lanes were not. (1) Tests compared the id of a shutdown thread that had already exited with the
id of a later thread; glibc reuses the id. The shutdown thread is now kept parked until the
case ends, and the mutation check (guard disabled) fails the reworked cases on Linux. (2) A
real leak: an HTTP exchange in flight at the runtime's shutdown held its completion, the
completion the client, the client the runtime. The transport now drops such completions at
`stop()` after a shutdown and at destruction (LeakSanitizer; regression with a bounded
`weak_ptr` wait). (3) A stdio test wrote `initialize` and `notifications/initialized` back to
back and lost the notification once in 150 runs under load. (4) Thread-count cases that fail
under load on the base tree too (9 and 22 of 60 there, 0 of 60 now): joined threads still in
kernel exit are no longer counted, and cases that left a runtime to retire on its own thread
shut it down before they end.

**Local gates (2026-12-20).** macOS: Release with interop and conformance 273 of 273, auth-off
121 of 121 plus the disabled-client test, AddressSanitizer 143 of 143, ThreadSanitizer 143 of
143, repository checks 7 of 7. Linux gcc-14 container: Release 157 of 157, AddressSanitizer
with LeakSanitizer 143 of 143, ThreadSanitizer 143 of 143. Ten changed binaries, 12 runs each
in a container limited to two CPUs beside two busy loops: 0 failures.

**L8 and L9 on this code (2026-12-20, macOS, local).** Soak: the thirteen changed binaries under
ThreadSanitizer, `ctest --repeat until-fail:200`, four at a time. Eleven passed 200 of 200 with
no report; `gap_http_server` passed 184 in the run (the one-hour job limit ended it) and 20
more afterwards; `server_streamable_http_runner` failed run 185 of 200 in an older case that
is timed by sleeps (a 1500 ms idle timeout against 500 ms steps; that run took 34 s instead of
6 s). The case now spans more than one timeout with a two-second margin. Not a full 200 for
those two binaries. Benchmark on `435f8c02`, 0 background errors: HTTP `ping` at 64 concurrent
requests 21,215 req/s (T0 5,780), HTTP `tools/call` 17,551, stdio `ping` 108,236, stdio
`tools/call` 93,119 (T0 37,064).

**Pipelines of this batch.** Pipeline 33075 (full suite) was cancelled at the Windows build: a
test executor of the new order case was not recognised as an Asio executor on MSVC/C++17
(C2440; Appendix J's trait gap). It carries the fallback members and trait specializations now.
This class of error can be checked locally: compiling a file with
`-DBOOST_ASIO_DISABLE_WORKING_EXPRESSION_SFINAE` takes Asio's fallback trait path on any
compiler; the unfixed file fails there at the same line, and every C++ file this batch changed
passes.
Pipeline 33077 (full suite): eleven jobs green; two failed. (1) Linux ThreadSanitizer reported
one race in `gap_http_runner`, both stacks inside Boost.Asio's `shared_target_executor`
destructor: Asio orders the delete after the other thread's decrement with an acquire fence,
which ThreadSanitizer does not model. Suppressed by that destructor's name with the reason in
`tests/support/sanitizer_default_suppressions.cpp`; 25 runs of the binary in the Linux
container did not show it. (2) Windows compiled, and failed three new adopted-runtime cases of
`gap_http_server`: their posted task handed the work over and then stopped the context, and a
completion port still runs what was queued before the stop packet (a reactor does not). The
task stops the context first now. Reasoned from the Asio source, not run on Windows.

**Record of this batch: pipeline 33083 on `f5e78788`.** 15 of 15 jobs green, every lane on its
full suite, evidence gate green (the L7 policy record included; L8 and L9 reported as not run in
the pipeline), 49 minutes wall. The product code of this commit is that of `435f8c02`, on which
the L8 and L9 records above were taken. This commit is the candidate for gate M5; the
declaration and the merge to `main` are the owner's.

**Policy.** 82 enforced matches in 54 entries (83 in 55 before): the runner's condition
variable is gone.

**Open after this batch.**

1. On an adopted runtime that is shut down while its HTTP server still serves, only the first
   piece of work waiting on a connection runs; a second goes unrun with the context (the
   runtime's executor wrapper drops the strand's re-post). Also on the base tree. Documented.
2. A handler that waits for a response callback (not a future) holds a shutdown that joins its
   thread for as long as it waits. Also on the base tree. Documented.
3. Objects the shutdown lets go of are destroyed on the thread inside `shutdown()`; a router,
   client or server destroyed there is stopped there and runs its queued callbacks there. Their
   destructors must not wait for the runtime nor call its `shutdown()`. Documented.
4. At process exit a thread waiting on a future of the shared runtime resumes during static
   destruction. Documented: stop clients and servers before `main` returns.
5. `stop()` on a shut-down runtime leaves connections open in three cases until the runtime or
   the application's context is destroyed. Documented in the stop table.
6. Windows: the exit cases and descriptor-count cases still skip (DEV-9).

## Appendix Q: M5 gate declaration (2026-12-20)

The owner declared gate M5 - the auth helpers (AUX), the documentation and API clean-up (REL)
and the close-out of the model - PASSED on 2026-12-20 (D30) for `m5/work` at `f5e78788`.

**Basis:** pipeline 33083 on that commit (P.7): 15 of 15 jobs green, every lane on its full
suite, evidence gate green with the L7 policy record; the L8 soak and L9 benchmark records of
P.5 and P.7, taken locally on the same product code.

**Known at the declaration, by the owner's choice to declare:** the soak is short for two
binaries (`gap_http_server` 184 plus 20 runs instead of 200 in one run;
`server_streamable_http_runner` failed once at run 185 in a sleep-timed case whose margin was
then widened, and was not soaked again); the last fixes of P.7 had no further review round; the
open items of P.7 stand, each documented; the unbounded ordered callback queue stays deferred
(D23).

**Merge.** `m5/work` merges to `main` under the same decision. `main` had not moved since the
branch was created, so the merge commit has the tree of the branch; its pipeline is skipped and
pipeline 33083 is the record of that tree (the commits after `f5e78788` change this file only).
Merging is not a release (D26).
