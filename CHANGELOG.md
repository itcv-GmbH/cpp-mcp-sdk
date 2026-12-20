# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- **Execution runtime (`mcp::runtime::Runtime`, `RuntimeOptions`)**: shared, owned-pool (`Runtime::create`), single-threaded
  stepwise (`Runtime::manual`), and executor-adopting (`Runtime::adopt`) runtimes separating I/O, request-handler, and
  blocking hook execution, plus `runtime` configuration fields on `SessionOptions`, `ServerConfiguration`,
  `RouterOptions`, `HttpClientOptions`, `HttpServerOptions`, `StreamableHttpServerRunnerOptions`, `JwksCacheOptions`
  and `LoopbackReceiverOptions`. Empty means `Runtime::shared()`; a `Server` takes `ServerConfiguration::runtime`
  before `sessionOptions.runtime`, and `Server::create()` builds its session on the server's runtime unless
  `sessionOptions.runtime` names one. `docs/concurrency.md` describes where application code runs, what `stop()` and
  destruction guarantee, and the known limits; `docs/migration_0.3.md` lists what an application written against
  0.2.5 has to check.
- **`Server::registerAsyncRequestHandler()`** and `Server::registerRequestHandler(method, jsonrpc::AsyncRequestHandler)`:
  a request handler that answers through a `Responder`, now or later, without holding a thread.
- **HTTP server**: `StreamableHttpServer::setSessionDirectory()` (`SessionDirectory`, `SessionAdmission`) admits each
  request of a session through a registry; `StreamableHttpServerRunner` attaches its own. With
  `StreamableHttpServer::setDeferrableRequestHandler()` a request handler may answer later without holding a thread;
  `HttpServerRuntime::setFrameHoldingDeferrableRequestHandler()` makes `stop()` wait for such a later answer;
  `HttpServerRuntime::setGuardedSecondPassHop()` runs the continuation of a deferred request on the handler executor;
  `HttpServerRuntime::effectiveRuntime()` returns the runtime a running server uses.
- **Auth helpers**: `CachingAccessTokenProvider::stop()` releases the callers that wait for a token acquisition and
  refuses later calls; a constructor with an acquisition wait timeout bounds how long a caller waits for an
  acquisition another caller runs.
- **Asynchronous JSON-RPC routing (`jsonrpc::AsyncRequestHandler`, `jsonrpc::Responder`)**: non-blocking request handlers
  with move-only, exactly-once `Responder` completion, `Router::registerAsyncRequestHandler()`, `Router::dispatchInbound()`,
  callback-based `Router::sendRequest(…, callback)`, `Router::stop()`, `Router::abortAllInboundRequests()`, and
  `Router::waitForActiveCallbacks()`.
- **`HttpClientRuntime::asyncExecute(request, completion)`**: starts an exchange and returns; the completion gets the
  response or the failure on the I/O executor of `HttpClientOptions::runtime`. Any number of exchanges run side by
  side without a thread each.
- **`sessionTerminationTimeout`** (`StreamableHttpClientOptions`, `HttpClientOptions`; 2 s by default): how long the
  transport's `stop()` waits for the server to answer the HTTP DELETE that ends the session. On `Runtime::manual()`
  `stop()` sends no DELETE, because it does not poll the runtime.
- **`reconnectDelay`** (`StreamableHttpClientOptions`, `HttpClientOptions`): says how long the GET listen loop pauses
  after its n-th failure in a row before it tries again, for example for a backoff that grows; unset, the pause is
  `defaultRetryMilliseconds` each time (one second with `HttpClientOptions`). It is called on the blocking executor of
  the runtime the transport runs on (for a `Client`: `SessionOptions::runtime`), and the pause keeps no thread.
- **`Client::stop(std::chrono::milliseconds)`**: `stop()` that waits no longer than the timeout for the handlers,
  callbacks and HTTP transport hooks of the application that are running. It returns `false` when one was still
  running then: the transport and the session have stopped, every pending request has its error and no request
  handler starts any more, while the call that runs goes on and `stop()` or the destructor waits for it. The timeout
  does not bound the `stop()` of a transport of the application nor the shutdown of a stdio child.
- **`jsonrpc::HandlerConcurrency`** (`SessionOptions::handlerConcurrency`, `RouterOptions::handlerConcurrency`): with
  `kSerial` the handlers of the requests a peer sends to a `Client`, and those that `Router::dispatchInbound()`
  starts, run one at a time, in the order the requests arrived, in one queue with the notification handlers and
  response callbacks. The default, `kConcurrent`, runs handlers of different requests side by side.
  `Client::handleRequest()` and `Router::dispatchRequest()` run their handler on the calling thread in either case
  (on `Runtime::manual()`: when the runtime is polled, with `kSerial` in that queue).
- **`Router::waitForActiveCallbacks(timeout)`**: `waitForActiveCallbacks()` that gives up after the timeout and says
  whether router work was still running. **`Router::stopInboundRequests()`**: refuses inbound requests from then on
  and answers those whose handler has not started with an error; those handlers do not run.
- **`Session::handleInitializeResponse(response, onInitializedSent)`**: accepts the answer to `initialize` like the
  one-argument form and sends `notifications/initialized` through `Transport::asyncSend()` instead of waiting for
  the transport; the handler gets the outcome of that send, exactly once.
- **Concurrency evidence**: the policy check (`tools/checks/check_concurrency_policy.py`) writes a record of named
  checks (`--record`) and accepts `moved_from` for allow-list entries whose sites moved; the CI lint job writes lane
  L7's evidence record. Lanes L8 and L9 are milestone lanes: the evidence gate checks their records when present
  and reports them as not run otherwise.

### Fixed

- **Synchronous HTTP client calls** (`send()`, `openListenStream()`, `pollListenStream()`,
  `terminateSession()` and the blocking exchanges): the exception they hand over is now an
  object the caller owns. The operation that stored it can end on a thread of a runtime while
  the caller's catch frame binds it - a thread sanitizer found the caller copying an
  exception object a worker thread was freeing - so the transport now rethrows a fresh object
  The listed types - the SDK's own error types (the auth error types,
  `transport::http::HttpStatusError`), `std::invalid_argument`, `std::logic_error`,
  `std::runtime_error` and `std::system_error` - reach the caller as themselves, matched by
  exact type only; every other type, the application's own included, crosses as it is so its
  dynamic type reaches the caller, and keeps the residual window the client-layer handover
  documents.
  The same handover now covers the client-layer crossings a synchronous call waits on: the
  era probe's verdict that `start()` and the first requests wait for, `discover()`, the
  response futures of `sendRequest()`, `initialize()` and `callTool()`, and the future of
  `subscriptions/listen`. There, an exception of a listed type - the ones above, plus the
  client's internal `AuthorizationFailure` wrapper, whose original exception is copied with
  it - reaches the waiting caller as a fresh object the settling thread no longer references;
  a type the SDK does not list - the application's own provider error, say - keeps reaching
  the caller as itself.
- **HTTP server authorization**: when `tokenVerificationExecutor` drops a verification task,
  `StreamableHttpServer::handleRequest()` refuses the token (401) instead of waiting forever, and a task the executor
  runs late no longer writes to freed memory.
- **`StreamableHttpServerRunner::stop()`** no longer hangs when a handler waits, without a timeout, for a reply from
  the client. It cancels the in-flight tasks first, so they end `cancelled`, then fails the pending server-to-client
  requests with "Server is shutting down."; a server created while `stop()` runs is covered as well.
- **Moved HTTP servers**: a moved `StreamableHttpServerRunner` keeps serving; a moved-from runner or
  `HttpServerRuntime` can be queried and destroyed; move-assigning over a running runner or runtime stops it first.
  Each of these used to crash or terminate the process.
- **`HttpServerRuntime::start()`** throws when the server cannot start, for example when the port cannot be bound,
  instead of terminating the process, and leaves neither `isRunning()` set nor a listening socket bound; a later
  `start()` succeeds.
- **Tasks**: a task-augmented `tools/call` or a `2026-07-28` task-backed `tools/call` (`execution.taskSupport` or
  `CallToolResult::runAsTask`) whose worker cannot be started under a single-shot failure (`std::system_error` or
  `std::bad_alloc`) is answered with an internal error (or a future holding `std::bad_alloc` if constructing that error
  response itself runs out of memory) and its task is recorded `failed`, instead of terminating the process or leaving
  the task `working` (on legacy sessions with `emitTaskStatusNotifications` enabled, recording that failure still emits
  `notifications/tasks/status` for the unreturned task id; if a tool is unregistered mid-call and 16 or more further
  `unregisterTool` calls evict its retired definition before an unspawned call unwinds, or under multi-allocation
  sustained OOM, destroying an already-constructed nested `jsoncons::json` value still triggers `jsoncons`'s `noexcept`
  destructor allocation). `Server::registerTool` keeps its internal tool tables consistent on `std::bad_alloc`, both
  `registerTool` and `unregisterTool` report `notifications/tools/list_changed` send failures via `errorReporter`
  instead of throwing after mutating the registry, and a task whose creation is reported as failed no longer stays
  `working` in the task store.
- **`Router`**: moved onto `Runtime` with zero private thread pools or detached threads; its state is guarded by one
  internal lock that is never held while user code runs. Pending legacy `std::future` handlers await on
  `Runtime::blockingExecutor()` without stalling ready or async
  requests on the same or sibling routers; `Router::stop()` and `Server::stop()` immediately fail pending inbound requests
  instead of waiting for `~Router()`; concurrent `stopOutboundRequests()` calls wait until all stopped promises are
  completed; in-flight `OutboundMessageSender` calls finish before `stopOutboundRequests()` completes their futures and
  post-stop `sendRequest()` calls never invoke the sender; dropping the last `Router` owner inside a handler is memory-safe;
  `2026-07-28` stateless outbound and inbound request ids can be reused once answered while legacy duplicate-id sets are
  bounded; without an error reporter, an unsent `tasks/cancel` or `notifications/cancelled` no longer throws
  `std::bad_function_call`; and when a request timeout cannot be armed, `sendRequest()` completes the future with an
  internal error without leaking an in-flight slot.
- **Streamable HTTP client transport**:
  - With `Client::connectHttp(HttpClientOptions)` every exchange waited for the one before it. A request the server
    kept open therefore held back its own `notifications/cancelled` after a timeout and every later request, and a
    GET listen stream the server kept open held back every POST. Exchanges now run side by side.
  - `stop()` no longer waits without a bound for a server that does not answer the session DELETE, nor for a token
    request that DELETE needs: after `sessionTerminationTimeout` (or at the end of the timeout of
    `Client::stop(timeout)`, when that comes first) it gives the DELETE up. A call of the token provider, of a
    `RequestExecutor`, of `dnsResolver` or of `addressFilter` for that DELETE that is still running then goes on until
    it returns; nothing of the application is called for the DELETE after it. A `Client` asks for the token of the
    DELETE with `accessToken()` alone, and once it has stopped it makes no second call of the provider for a message.
  - The GET listen stream is opened again after a failure (`limits.maxRetryAttempts` times in a row,
    `defaultRetryMilliseconds` apart or as far apart as `reconnectDelay` says), after the server ended the session and
    the client initialized again, and after `stop()` and `start()`. Before, one failure ended it for the lifetime of
    the transport.
  - A GET that was in flight when a POST learned that the session had ended (HTTP 404) no longer installs a listen
    stream of that session.
  - In legacy HTTP+SSE mode `hasActiveListenStream()` no longer waits for a POST that is in flight.
  - On 2026-07-28 a `notifications/cancelled` that names a `subscriptions/listen` request still in flight ends the
    response stream of that request and is not posted, whoever sends it through the transport or
    `StreamableHttpClient::send()`. A transport of an application that sends through the SDK's transport posted it
    before: under `serializeExecutorCalls` that send waited for the server's answer to the listen, and
    `Client::stop()`, `cancelSubscription()`, `ClientSubscription::cancel()` and a `listen()` that had timed out
    waited with it; and the SDK's server kept the stream open.
  - Listen-loop failures reach `errorReporter` also when moving the options into the client empties
    `options.errorReporter` (always on libstdc++ and MSVC; on libc++ when the reporter exceeds the small-object buffer
    of `std::function`).
- **Stdio client transport and `StdioSubprocess`** (POSIX systems unless noted):
  - `Client::stop()` and `StdioSubprocess::shutdown()` no longer wait for the end of the child's output, which a
    process the child started can hold open for as long as it lives; `waitForExit()` keeps its timeout then.
  - `Client::stop()` returns while a send waits for a child that has stopped reading its stdin.
  - A write to a child that has closed its stdin fails with an error; before, SIGPIPE ended the host process.
  - A child started later no longer inherits the pipes of an earlier one, so closing a child's stdin ends it also
    while a later child lives.
  - Move-assigning over a `StdioSubprocess` that runs, and `Client::start()` after the child of a stdio client
    exited early, no longer call `std::terminate` (all platforms): the replaced child is shut down.
  - A message of the child that exceeds `limits.maxMessageSizeBytes` was dropped without a word, and the request it
    answered waited forever. Now it is reported, the transport counts as closed, and every request in flight ends
    with an error that names the limit (all platforms).
  - The child's stderr output was kept whole, without bound. `StdioSubprocess::capturedStderr()` now returns the
    last 64 KiB (all platforms).
  - `stdio_subprocess.hpp` no longer calls `isRunning()` and `exitCode()` thread-safe, which they were not, and
    says which calls may run at the same time.
- **Client subscriptions**: when the cancellation of a `subscriptions/listen` stream cannot be sent
  (`Client::cancelSubscription()`, `ClientSubscription::cancel()`, or a listen that timed out), the stream still ends
  on the client's side: the future of `dispatchSubscriptionListen()` resolves, the handler is removed, the slot is
  free and nothing of the request stays in flight. The failed send goes to the error reporter. Before, the exception
  left the subscription cancelled but registered, and every later cancel returned without effect.
- **Session accessors**: `Session::negotiatedParameters()` and `Session::negotiatedProtocolVersion()` returned a
  reference and a view into state that the handling of `initialize` wrote on another thread. They now refer to a
  value that never changes and lives as long as the session: a negotiation publishes a new value, so a reference
  taken before it still shows the state of then. In legacy mode `Client::selectedProtocolVersion()` returns such a
  view too: it is valid for as long as the session lives.
- **Server handlers that release the server**: a request handler of a `Server` used without a runner that dropped
  the last `std::shared_ptr<Server>` made the SDK read freed memory once it returned. The request is now answered
  with the handler's own result and the server is freed when the handler has returned. Releasing the last
  `StreamableHttpServerRunner` handle inside a token verifier no longer frees the runner under the request either.
- **Server runtime**: a `Server` whose `ServerConfiguration::routerOptionsOverride->runtime` named another runtime
  than its own ran its request handlers on that runtime and its task work on its own; such a configuration is now
  refused with `std::invalid_argument` when the server is constructed. An override that names no runtime, or the
  server's own, is accepted; when neither `runtime` nor `sessionOptions.runtime` is set, the override's runtime is
  the server's.
- **Stdio server**:
  - A tool handler that waits for the client's reply, for example to `sampling/createMessage`, no longer deadlocks
    the server, and neither does `tasks/result` for a task whose work waits for the client.
  - `StdioServerRunner::stop()` makes a `run()` that waits for stdin return also when the peer keeps its end open
    and sends nothing (POSIX systems); `CombinedServerRunner::stop()` stops the stdio half too.
  - Destroying a `StdioServerRunner` while `run()` reads on another thread no longer lets that loop use the
    destroyed runner; dropping the last handle on the thread inside `run()` ends `run()` cleanly.
  - A moved-from `StdioServerRunner` no longer dereferences a null pointer: its `stop()` does nothing, and `run()`
    and `options()` throw `std::logic_error`, as for a moved-from `StreamableHttpServerRunner`.
  - Move-assigning a `StdioServerRunner` left the replaced runner's `run()` reading and its server running with no
    handle to stop it; the assignment now stops the replaced runner first, as its destructor does.
  - Frames written by the read loop and by the server's sender no longer interleave in attach mode, and a send after
    `run()` or `attach()` returned writes nothing to the stream it was given.
  - A `CombinedServerRunner` no longer leaves the HTTP half running when the stdio half fails to start, and no longer
    builds servers of both halves at the same time with one factory.
- **HTTP runner sessions**: a `DELETE`, an idle timeout or an eviction no longer ends a session while one of its
  requests is in flight, and a request that spans a `DELETE` no longer re-creates stream or queue state for the
  deleted session. Two concurrent `initialize` requests with `maxSessionCount` 1 leave exactly one session and no
  orphan. A blocked `ServerFactory` no longer holds back the requests of other sessions. Messages of the stateless
  server no longer reach a session-less legacy `GET`. A stateless notification that arrives while the stateless
  server is being created is answered `202` at once and delivered when the server is published; no thread waits for
  the creation. At most 1024 such notifications wait; the next one is refused with `400`. The requests and
  notifications that wait are handed to the server in the order they arrived, after the message that started the
  creation, and none arriving later overtakes them (formerly the requests went first and the starting message last);
  their handlers then run as other handlers do, side by side with more than one handler thread. A failed creation
  calls the factory once: the waiting requests are answered with an error, and the waiting notifications are reported
  to the error reporter and dropped (formerly `400`); the next message that arrives starts a new creation. Once the
  runner's stop has begun, the creation hands nothing more to the server: a request is answered "Server is shutting
  down.", a waiting notification is dropped, and the notification that started the creation is refused with `400`
  (formerly it was still delivered). A stateless server, or the single server of a runner with `requireSessionId`
  false, whose creation ends after the runner's `stop()`, for example one called inside the factory, is no longer kept
  for the next `start()`, after which every request it got was answered "Server is shutting down."; the creation no
  longer deadlocks when that `stop()` is called by the handler of a message it handed on. A stateless response no
  longer creates the stateless server.
- **HTTP server callbacks**: the scopes resolver, the token verifier and the stream-opened handler run without the
  transport's lock, so one that calls back into the transport no longer deadlocks, and a verification that waits no
  longer holds back every other request of the server. A `409` for a stream id in use, and a throwing stream-opened
  handler, no longer leak the stream's registry entries. A token verification task the executor kept no longer calls
  the verifier after the runner's `stop()` returned, and a kept resume function or verification task runs nothing
  after `stop()` and destruction.
- **`HttpServerRuntime::stop()`** of an idle server returns at once instead of after about 2 s, and with one I/O
  thread a second connection is answered while another connection's handler blocks.
- **Deferred HTTP answers**: a request whose verification was deferred could be answered with an empty `200`; an
  application answer with status 0 is now answered `500`. A request handler no longer starts after `stop()` has
  returned when its request's second pass was already on its way.
- **HTTP server on a shut-down runtime**: a continuation, handler answer or second-pass result still queued for a
  connection when its runtime shuts down is destroyed on the thread that shuts the runtime down; a continuation that
  holds the runtime no longer keeps a shut-down runtime allocated. On an adopted runtime the shutdown leaves such work
  to the application's `io_context`, which still runs it (work queued behind other work of the same connection goes
  with the context unrun); on one that is never shut down, such work goes with the `io_context` when it is
  destroyed, and with it the connection and the runtime. A `stop()` on a shut-down runtime no longer shuts a
  connection down while another thread may still run it (see Changed).
- **HTTP client on a shut-down runtime**: a `Client` connected with `connectHttp()` whose request was in flight when
  its runtime shut down was never freed, and neither was the runtime: the exchange, left in the runtime's stopped I/O
  context, held the request's operation, which held the client and the runtime. The client's `stop()` now ends such
  operations and lets go of what they hold, and so does the end of its transport.
- **Server subscriptions and notifications**: a `notifications/cancelled` from the client reaches the server's
  handler for that method. `Server::stop()` is no longer held back by a subscription whose peer stopped reading
  before it cancels tasks and fails outbound requests. A `subscriptions/listen` opened during or after `stop()` is
  not left open, a notification no longer follows the final response of its stream, and the final response no
  longer precedes the acknowledgment.
- **Authorization helpers**:
  - Destroying a running `LoopbackRedirectReceiver` without `stop()` no longer uses destroyed state; `stop()` wakes
    a parked `waitForAuthorizationCode()`, and two waiters no longer share one result.
  - A JWKS retrieval that never ends no longer blocks every later lookup: `fetchTimeout` bounds each wait for it.
    Releasing the last owner of a `JwksCache` inside a lookup callback while the next retrieval starts no longer
    hangs or ends the process.
  - A token provider's `accessToken()` called from inside the provider's own acquisition no longer waits for
    itself, and the transport's `stop()` no longer waits for a token or discovery request in flight.
  - The host name lookups of discovery, token, registration and Server Card requests are bounded by the request's
    deadline.
  - Two concurrent dynamic client registrations for one issuer and one credentials store make one registration,
    and every caller uses the client the store holds.
- **Schema validation at exit**: a task worker that validates while the process exits no longer reads the
  destroyed compiled-schema cache.
- **Schema validator** (security): a schema whose `$ref` refers to itself without consuming any of the instance
  overflowed the stack, so a peer-supplied schema could crash the process; a non-array `enum` threw out of the
  validator. Both now end in a diagnostic, and the validator refuses every schema it cannot evaluate within bounded
  recursion (see Security).
- **Runtime tests**: on Windows the child-process helper of the runtime tests quotes the program path, strips the
  Catch2 report variables, flushes before spawning and bounds the wait after `TerminateProcess`. On POSIX systems it
  no longer reports a child that ends at its limit as killed, and a read interrupted by a signal no longer leaves the
  wait for the child without a limit.

### Deprecated
- `RouterOptions::completionPool`, `RouterOptions::timeoutPool`, and `Router::applySharedPools()` are deprecated no-ops;
  configure `RouterOptions::runtime` instead.
- `StreamableHttpServerRunnerOptions::sharedCompletionPool` and `sharedTimeoutPool` are deprecated no-ops: the runner
  creates no thread pool; configure `StreamableHttpServerRunnerOptions::runtime` instead.
- `Server::applySharedThreadPools()` is a deprecated no-op (it still refuses exactly one pool with
  `std::invalid_argument`); configure `ServerConfiguration::runtime` instead.

### Removed

- Unreleased `Router::stopTimeoutWorker()`, `Router::isCurrentThreadTimeoutWorker()`, and
  `Router::isCurrentThreadAnyTimeoutWorker()` (superseded by `Router::stop()` and `Runtime` timers).
- Unreleased `Client::waitForDeferredDeletions()`: a `Client` is destroyed by the thread that drops its last
  `std::shared_ptr<Client>`, and no reaper thread exists.
- Unreleased `transport::Transport::closeStreams()` and `transport::Transport::closeRequestStream()`: a transport is
  stopped with `stop()`, which ends its response streams, and only the SDK's own Streamable HTTP transport cancels a
  `subscriptions/listen` by ending its response stream. A transport written by an application gets
  `notifications/cancelled`, as before; when it hands that notification to the SDK's Streamable HTTP transport, the
  stream ends too (see Fixed). `StreamableHttpClient::closeLiveStreams()` and `closeRequestStream()` stay.
- `mcp::detail::InboundLoop` and its header `mcp/detail/inbound_loop.hpp`: no transport of the SDK starts a thread
  of its own for the peer's messages any more.
- `StdioServerRunner::startAsync()`, which returned a `std::thread` that ran the runner: run `run()` on a thread of
  the application; `stop()` makes it return (on Windows when the next line or the end of the input arrives).

### Changed

- `StreamableHttpServerRunner::start()` and `HttpServerRuntime::start()` wait for a `stop()` that is in progress
  before they start again; called from inside the server's own work while a `stop()` is in progress they throw
  `std::logic_error`, and called on another thread of their runtime, or inside that runtime's `shutdown()`, once that
  runtime is shut down they throw `std::runtime_error`.
- `HttpServerRuntime::stop()`, `StreamableHttpServerRunner::stop()` and their destructors return, and release the
  port, when their runtime has been shut down, also when that happens while they wait. Before, they waited forever.
  They then shut open connections down, without an answer, only where no other thread can still run them: a runtime
  with threads stopped from outside them, or a manual runtime stopped from inside its `poll()`. On an adopted
  runtime, from a thread of the runtime, or outside `poll()`, a connection stays with its context, and a handler
  still running there may still answer. It is closed at the latest when that context is destroyed: when the last
  reference to the runtime goes, so for `Runtime::shared()` when the process exits, or when the application destroys
  the `io_context` of an adopted runtime. A `stop()` or destructor called inside the runtime's `shutdown()` (in code
  the shutdown runs or in an object it destroys) while another `stop()` is in progress returns at once, because that
  one waits for the shutdown.
- `HttpClientRuntime::execute()` of a response that stays open (`streamResponse`) throws `std::runtime_error` when
  its runtime shuts down while the exchange is in flight, instead of waiting forever. A direct `asyncExecute()`
  exchange no longer keeps its runtime alive: when the runtime is destroyed while the exchange runs, its completion
  is called once with the dropped outcome.
- `Runtime::shutdown()` ends every outbound request of a `Router`, `Client` or `Server` in flight on that runtime,
  with or without a timeout, with the error "Runtime shut down before response was received."; a send the router
  still holds queued is not made. Futures become ready when `shutdown()` returns, also when another thread's
  `shutdown()` ends the requests, so a shutdown no longer waits forever for a handler blocked on such a future or on
  a typed call of a `Client`. The shutdown does not run response callbacks (`Router::sendRequest()` with a callback,
  `Client::sendRequestAsync()`) itself: it queues them, and each runs once on the next thread that stops, waits for
  or destroys the router or client, or queues another callback on it - the thread inside `shutdown()` only when the
  shutdown lets go of the last reference to that router or client there, so keep a reference past the shutdown or
  stop it first. A handler that waits for such a callback still holds a shutdown that joins its thread for as long
  as it waits. A `Server` that a `StreamableHttpServerRunner` stops for a session it closed is not stopped or
  destroyed on the thread inside `shutdown()` when the shutdown ends its last request: its stop finishes on the next
  thread that stops it or waits for its work, at the latest in the runner's `stop()`. Requests refused after a
  shutdown carry the same message. A `server/discover` probe that the shutdown ended leaves the server's protocol era
  unresolved instead of falling back to the legacy handshake. An application thread that waits for such a future
  when the exit handler shuts the shared runtime down resumes while the process exits instead of staying blocked.
  Other calls that are in flight when their runtime shuts down are not ended by the shutdown: stop clients, servers
  and runners before their runtime.
- Request handlers dispatched via `Router::dispatchInbound()` run on `Runtime::handlerExecutor()`, and `Router`
  progress callbacks and asynchronous response callbacks run one at a time, in order, on
  `Runtime::handlerExecutor()` (synchronous `Router::dispatchRequest()` and `Router::dispatchNotification()` method
  handlers continue to run inline on threaded runtimes and when polled on `Runtime::manual()`). Once the handler
  executor has stopped, callbacks still queued run on the next thread that queues one or waits for them:
  inside `Router::stop()`, `Router::stopOutboundRequests()`, `Router::waitForActiveCallbacks()` or the call that
  produced the callback, such as `Router::dispatchResponse()`. `Runtime::shutdown()` itself runs none of them: it
  leaves them queued, and its thread runs them only when it destroys the router's last reference.
- `Client` request handlers and notification handlers run on `Runtime::handlerExecutor()` of the client's runtime
  (`SessionOptions::runtime`; the shared runtime when unset) instead of the thread the transport reads on: request
  handlers concurrently, notification handlers one at a time, in the order of arrival. A handler may therefore wait
  for the server's reply to a request it sent, also over stdio, and may call `Client::stop()`. The handlers of
  `subscriptions/listen` streams (`listen()`, `listenTasks()`, `dispatchSubscriptionListen()`,
  `registerSubscriptionHandler()`) are notification handlers in this sense; what one of them throws goes to the
  error reporter.
- `Client::sendRequestAsync()` no longer occupies a worker thread per outstanding request, and its callback runs on
  `Runtime::handlerExecutor()`, one at a time with the notification handlers, in the order the responses arrived.
  The callback of a request that is still pending when `Client::stop()` or `~Client()` runs is called once with an
  error response before the stop returns; before, it was dropped without a call. A response callback may call
  `Client::stop()`.
- `Client::sendRequest()` and `Client::sendRequestAsync()` do not wait for a `server/discover` probe that is
  running: the request is sent when the probe has ended. On `Runtime::manual()`, `Client::start()` does not wait for
  the probe either; it runs when the runtime is polled.
- `Client::stop()` is legal on every thread and never throws `std::logic_error`. When several threads call it, the
  transport is stopped once and each call returns when the client has stopped. It waits for a hook of the HTTP
  transport that is being called (token provider, `waitBeforeReconnect`, `reconnectDelay`, a `RequestExecutor`,
  `dnsResolver`, `addressFilter`), also when the runtime's blocking executor makes the call, and an exchange that
  was cancelled calls neither `dnsResolver` nor `addressFilter` again. A `stop()` made from inside a handler, a
  callback or such a hook while another `stop()` is waiting waits for no call into the application: the other
  `stop()` waits for them and for the call this one was made from.
- `Client::stop()` gives up a request of the peer whose handler has not started yet: the handler does not run, also
  not after `stop()` has returned. Handlers that run are waited for, as before. The work of a task-augmented request
  that has not started is given up the same way, and a client that is stopping sends no `notifications/tasks/status`.
  A request handed to `Client::handleRequest()` after `stop()` is answered with an error and reaches no handler.
- The error reporter of a `Client` (`SessionOptions::errorReporter`) is called on `Runtime::handlerExecutor()`, in the
  queue of the notification handlers, whatever thread found the error, and it may call `Client::stop()`. A report
  whose turn comes after `stop()` has begun is dropped. Two exceptions: what `Client::create()` reports is reported
  on the calling thread, and once the runtime has been shut down a report is made on the thread of the application
  that ran into the error (what a thread of the stdio transport finds is then not reported). The error reporter of
  the Streamable HTTP client transport (`StreamableHttpClientOptions::errorReporter`,
  `HttpClientOptions::errorReporter`) is called on the handler executor too.
- `StreamableHttpClient`: the calls of a `RequestExecutor` under `serializeExecutorCalls`, and the sends of the legacy
  HTTP+SSE fallback, take turns instead of waiting on a mutex. A call or send that the runtime drives holds no thread
  while it waits for its turn; a call of the synchronous API waits on the calling thread and is never kept waiting by
  one that waits for a thread of the runtime. The turn of the executor calls is held while the executor runs. A call
  that waits on its thread for its turn ends with an error when its request is cancelled or the transport is stopped,
  so a `stop()` made inside the executor is not kept waiting by a handler that sends; a call the executor itself
  makes on its thread fails instead of waiting for the call it is made in. A legacy send is blocking code, as
  before: one that the runtime drives keeps one thread of the blocking executor from the moment it has its turn
  until it has ended (on `Runtime::manual()` it runs inside `poll()`).
- `Client::connectHttp(HttpClientOptions)`: the exchange of a notification that `Client::sendNotification()` sends, and
  the exchanges of a legacy HTTP+SSE send, are made on the thread that waits for them when the response is read whole,
  as `HttpClientRuntime::execute()` does, with `dnsResolver` and `addressFilter` on that thread. No thread of the
  runtime takes part in such an exchange, so it does not depend on what the runtime's threads are busy with. Requests
  (`sendRequest()`, the typed methods) are sent through the runtime as before.
- A request whose send was still due on the blocking executor when `Runtime::shutdown()` was called ends with an
  error at the shutdown instead of at `Client::stop()`.
- Dropping the last `std::shared_ptr<Client>` inside a handler or callback stops the client there; what the client
  holds is destroyed once that call has returned. The handler of a `subscriptions/listen` stream that ended is
  destroyed on `Runtime::handlerExecutor()`, not on the thread that read the end of the stream.
- A token provider whose `accessToken()` stopped the client is not asked for `authorizationContext()` afterwards.
- A `Client` owns no thread of its own: its pool of four workers and the thread per `subscriptions/listen` stream are
  gone. (A client connected with `connectStdio()` has, in its transport, the one thread that reads the child.)
  `listen()` and `dispatchSubscriptionListen()` send their request on the calling thread, like every other request.
  A transport whose `send()` returns only when the response stream of the request has ended therefore holds
  `listen()` for as long; such a transport implements `asyncSend()`.
- `ClientSubscription::cancel()`, `Client::cancelSubscription()` and `Client::unregisterSubscriptionHandler()`
  remove the handler and do not wait for a call of it that is in progress; only `Client::stop()` waits. Dropping the
  last `ClientSubscription` leaves the subscription open. Both are now stated in the headers; `client.hpp` no
  longer says that `cancelSubscription()` keeps the handler, which it removes.
- `Client`: the thread that delivers the answer to `initialize` no longer waits until `notifications/initialized`
  has been sent. `Client::initialize()` is still answered only after that notification has been sent, so a request
  that follows never overtakes it. When the notification cannot be sent, the request ends with the internal error
  "Failed to send notifications/initialized: …"; before, a `send()` that threw left it pending and the exception
  went to the caller of `Client::handleMessage()`.
- `Client`: after an `initialize` request that ended without an answer from the server (a timeout, a transport
  that closed), every later request of that client, a second `initialize` included, fails at once with a
  `LifecycleError` that names the reason, and a late answer no longer completes the handshake. The server may still
  process the first `initialize`, which the specification does not allow to cancel. Before, the session stayed in
  the initializing state and later requests failed with "Client can only send 'ping' requests …". An `initialize`
  that could not be sent at all may still be sent again; `Client::stop()` is not such an ending.
- `transport::Transport::asyncSend(message, completion)`: what the SDK sends with. The default calls `send()` on the
  calling thread and completes before it returns, so a transport that only implements `send()` works unchanged. A
  transport that overrides it and reports a failure later fails the request the message carried
  (`Router::failOutboundRequest()`); for a notification or a response the failure goes to the error reporter.
- The Streamable HTTP client transport owns no thread. `send()` still waits for its exchange on the calling thread
  and calls the request executor, the access token provider, `waitBeforeReconnect` and the inbound message handler
  there. For `asyncSend()` and for the GET listen stream the executor and the two hooks are called on
  `Runtime::blockingExecutor()`, and the inbound message handler of `makeStreamableHttpClientTransport()` on
  `Runtime::handlerExecutor()`, one message at a time in the order of arrival. `stop()` returns only when no call
  of the inbound message handler is in progress or will start.
- `serializeExecutorCalls` concerns a `RequestExecutor` of the application only. The exchanges of
  `Client::connectHttp(HttpClientOptions)` are never serialized.
- `HttpClientRuntime`: the live part of a streamed response (`ServerRequest::streamResponse`) is read on the I/O
  executor of `HttpClientOptions::runtime` (the shared runtime when unset) instead of a thread per stream.
  `execute()` of a response that is read whole still runs on the calling thread alone.
- A moved-from `HttpServerRuntime` or `StreamableHttpServerRunner` throws `std::logic_error` from `start()`, from the
  handler setters and from `options()`.
- Stdio client transport: the thread that reads the child's output hands every message to the runtime's I/O
  executor and runs nothing else. A send writes on the calling thread what the child takes at once and fails there
  when that fails; what a child with a full pipe does not take is written by `Runtime::blockingExecutor()`, and a
  failure then fails the request (for a notification or a response it goes to the error reporter). On Windows a
  send still waits for the child on the calling thread.
- `StdioSubprocess` on POSIX systems starts no thread for the child's stderr: with
  `StdioClientStderrMode::kCapture` it is taken in by the thread that is inside `readLine()`, `waitForExit()` or
  `shutdown()`. A child that writes more than a pipe holds while nobody is in one of them waits until somebody is.
- Documentation: `client.hpp` no longer names a `SessionOptions::threading` option, which never existed.
- Task work of a task-augmented `tools/call` no longer runs on a thread of its own: it runs as scope-tracked work on
  `Runtime::handlerExecutor()` of the server's runtime (the shared runtime when unset) and keeps occupying the handler
  thread it runs on; `ToolTaskContext` calls that wait by design (`requestInput()`, `waitForCancellation()`) are woken
  by cancellation. `Server::stop()` closes the task epochs and joins them: a `stop()` made from inside a task work
  function returns without waiting for its own frame, two task works that stop at the same time do not wait for each
  other, and a `stop()` from outside waits for task work that is not itself stopping. A task whose work was posted but
  never ran — the runtime was shut down first — ends `failed`. A task-augmented `tools/call` after `stop()` is
  refused: its task ends `cancelled` at once and its work never runs.
- `tasks/result` for a task that is still running no longer occupies the thread that handles the request while it
  waits: the handler registers a completion with the task store and returns, and the answer arrives when the task
  reaches a terminal state. The new `TaskStore::onTaskTerminal()` hook delivers that completion; its default blocks on
  `waitForTaskTerminal()`, so a store that does not override it keeps the behaviour of a blocking wait.
- The request handlers of a `Server` run side by side on `Runtime::handlerExecutor()` of the server's runtime on
  every transport, stdio included, and each answer is sent when its handler is done, so answers may leave in another
  order than the requests came. Before, the stdio server handled one request at a time. With
  `ServerConfiguration::sessionOptions.handlerConcurrency = jsonrpc::HandlerConcurrency::kSerial` they run one at a
  time, in arrival order. `Server::handleRequest()` still runs the handler on the calling thread.
- `StdioServerRunner`: the thread that reads stdin never waits for a handler. `stop()` cancels the server's tasks and
  fails its outbound requests before it returns; on POSIX systems it interrupts the read of stdin. A line read after
  `stop()` ends the run without being handled. A request whose handler produced no response is answered with an
  internal error. A line rejected by the framing checks (an embedded newline, invalid UTF-8) is answered with a parse
  error, like the other rejected lines, and a response that fails the framing checks answers its request with an
  internal error. On Windows the read of stdin is not interrupted: `run()` returns when the next line or the end of
  the input arrives, and `~StdioServerRunner` waits for it at most 1 s.
- `HttpServerRuntime`, `StreamableHttpServer` and `StreamableHttpServerRunner` create no threads: connections are
  served on the I/O executor of `HttpServerOptions::runtime` and request handlers run on its handler executor, also a
  handler set with `HttpServerRuntime::setRequestHandler()`. `HttpServerOptions::workerThreadCount` only sizes the
  private runtime a runner creates when no runtime is given (0, the default, uses `Runtime::shared()`). The runner
  owns no thread pool, and a session it closes has its `Server` stopped without a wait on the thread that closed it.
- HTTP server `stop()` (`HttpServerRuntime`, `StreamableHttpServerRunner`) may be called on every thread, also from a
  handler. A `stop()` called from outside the server's work returns when the run has ended; a second such call, and
  the destructor, wait for the first. A `stop()` called from inside the server's work while another one is in
  progress returns at once. `isRunning()` is false from the moment a `stop()` begins; it does not tell that the stop
  has finished. Once `HttpServerRuntime::stop()` has begun (the runner's `stop()` includes it), a request is answered
  `503` without reaching its handler. Before that, when the runner's `stop()` begins, a request whose handler has
  not started, also one whose legacy `RequestHandler` returned a future that is still pending, is answered at once
  with the error "Server is shutting down.", and a request that reaches one of its servers later is refused the same
  way; a running handler is waited for. `stop()` waits for a handler that answers its request later, also after a
  token verification that waited; a `stop()` or the release of the last runner handle inside the handler that is to
  answer a request returns only when `HttpServerOptions::deferredRequestTimeout` has answered that request with
  `503`. A request still parked for its token verification is answered `503` at once.
- HTTP runner sessions: a request for a session that is being closed gets `404`; after `stop()` and `start()`, a
  session id of the earlier run gets `404` instead of the JSON-RPC error "Session not initialized". A legacy handler
  whose future does not become ready is answered `503` after `deferredRequestTimeout` while the runner runs.
- The `202` of an HTTP notification confirms that the notification was routed: its handler runs afterwards on the
  handler executor. A stateless notification that comes while the stateless server is being created is the
  exception: it is answered `202` before it is routed, or `400` when 1024 wait already (see Fixed). What a
  notification handler throws goes to the error reporter instead of turning into a `400`.
- HTTP server authorization: the token verifier and `requiredScopesResolver` run on the thread that handles the
  request (a handler thread of the runtime), with no lock of the server held, and may call back into the server. A
  parked request is verified again at most once when its verification no longer matches it; if it still does not
  match, it is answered `401` with `error="invalid_token"`. With an asynchronous verifier and no verification
  executor, a request whose verification had to wait is answered `503` by `stop()` at once. A deferred request whose
  server is gone when its verification completes is answered `503`.
- `JwksCache` starts no thread: a key retrieval runs on `refreshExecutor`, on the thread inside `resolve()`, or for
  `resolveAsync()` on the blocking executor of `JwksCacheOptions::runtime`. Each retrieval has a deadline, and
  destroying the cache ends the retrieval of the built-in fetcher in flight without waiting for it.
- Host name lookups of authorization and discovery requests run on four lookup threads that a runtime owning threads
  starts with its first lookup; when all four are busy, the lookup runs on the calling thread. Stopping or destroying
  an auth helper ends the SDK's own token, discovery and JWKS exchanges in flight without needing a free thread of
  the runtime.
- `LoopbackRedirectReceiver::stop()` ends a parked `waitForAuthorizationCode()` with a network-failure error; a
  second concurrent waiter is refused; a moved-from receiver behaves like a stopped one.
- Callers that wait for a token acquisition another caller runs have no deadline of their own unless the
  application gives one (`CachingAccessTokenProvider` constructor with an acquisition wait timeout).
- `Runtime::shared()` is never destroyed and never returns an empty pointer, also while the process exits: an exit
  handler shuts it down, and afterwards `shared()` returns that runtime, shut down, on which calls fail at once
  instead of waiting (`HttpServerRuntime::start()` and `HttpClientRuntime::execute()` of a response that may stay
  open throw `std::runtime_error`). A schema compile that starts while the process exits is refused with
  "Schema compilation is unavailable while the process exits."; validation against schemas compiled before keeps
  working.

### Security

- The schema validator analyses every schema before it compiles it and refuses, with a diagnostic, what it cannot
  evaluate within bounded recursion: reference cycles that apply subschemas to the same instance location,
  references nested deeper than `SchemaValidationBudget::maxSchemaDepth` (192), and reference and identifier forms
  whose resolution it does not reproduce (percent-encoded member names beside JSON pointer references, identifiers
  with a JSON pointer fragment, duplicate identifiers or anchors, mixed dialects). It refuses instances nested deeper
  than 1024 levels, `pattern` expressions over 2048 bytes or with groups nested deeper than 32, and `const`, `enum`
  or `uniqueItems` values compared deeper than 8 levels. Evaluation runs inside the validator's error boundary. A
  legitimate schema that uses one of these forms is refused too; `docs/concurrency.md` lists the bounds.

## [0.3.0] - 2026-12-05

Every extension below is off until the application enables it. Identifiers, pinned specification commits,
protocol revisions and known limits are in [docs/extensions.md](docs/extensions.md); examples are in
[examples/](examples/README.md).

### Added

- **Extension framework**: `ext::ExtensionRegistry` binds methods, `Mcp-Name` header sources and `resultType` values to
  an extension id; `ServerCapabilities::setExtension()`, `ClientCapabilities::setExtension()`,
  `SimpleServer::extension()` and `Client::declareExtension()` opt in; `ext::clientDeclaresExtension()` and
  `ext::clientExtensionSettings()` read the caller's declaration (current request on `2026-07-28`, `initialize`
  otherwise); `Client::serverExtensions()` reads the server's advertisement; `RequestContext` carries
  `clientExtensions` and the raw request `_meta` (`requestMeta`); `ext::makeMissingExtensionError()` builds `-32021`.
- **HTTP routes**: `HttpRoute`, `StreamableHttpServer::addRoute()` and `StreamableHttpServerRunnerOptions::routes`
  serve extra `GET` routes next to the MCP endpoint, optionally before authorization. The HTTP runtime passes
  `OPTIONS` requests on: routes answer `204`, the MCP endpoint `405`.
- **Tasks** (`io.modelcontextprotocol/tasks`, `2026-07-28`): `CallToolResult::runAsTask()` with `ToolTaskContext`
  (status message, TTL, poll interval, in-task input with `requestInput()`, cooperative cancellation) and
  `ToolCallError` for the `failed` state; `ServerConfiguration::defaultTaskTtl`; `Mcp-Name: <taskId>` sent and checked
  on `tasks/get`, `tasks/update` and `tasks/cancel`. Client: `callToolOrTask()`, `fetchTask()`, `provideTaskInput()`,
  `requestTaskCancellation()`, `waitForTask()` (polls at `pollIntervalMs`, at most `TaskWaitOptions::maxPollInterval`,
  default 1 minute, and answers input requests), `listenTasks()`, a persistable `TaskHandle`, and
  `MissingRequiredCapabilityError` for `-32021`.
- **MCP Apps** (`io.modelcontextprotocol/ui`, stable revision `2026-01-26`): `apps::kStableRevision`,
  `apps::isValidCspDomain()`, `enableApps()` (for capabilities, a `SimpleServer` or a created `Server`),
  `registerUiResource()`, `linkTool()`, `registerAppTool()` (also for tools that answer `runAsTask()`), a start-time
  check that every linked UI resource is readable (`validateToolUiLinks()`, `requireReadableUiLinks()`), and
  `clientSupportsApps()` on the server; `declareAppsSupport()`, `serverSupportsApps()` and
  `resolveToolUiResourceUri()` on the client. `ext::ExtensionRegistry` pre-registers the `io.modelcontextprotocol/ui`
  descriptor (`knownRevisions = {"2026-01-26"}`) without enabling Apps. `ResourceDefinition::listed` keeps a resource
  out of `resources/list`.
- **Skills** (`io.modelcontextprotocol/skills`, beta): `SkillCatalog` (from a directory, from memory or generated;
  hard directory-walk caps `SkillCatalogOptions::maxDirectoryFiles` default `8192` and `maxDirectoryBytes` default
  `256 MiB`), `SkillsServer` (`skills/list`, `skills/get`, `resources/read`, optional `resources/directory/read`, also
  on `initialize`-based sessions) and `SkillsClient` (with `SkillsClientOptions::maxDynamicSkillFiles` default `512`
  and `maxDynamicSkillBytes` default `16 MiB`), which verifies size, SHA-256 digest and frontmatter before it hands
  out a file, never prefetches, and reports rejected listing entries in `SkillListPage::problems`
  (`SkillEntryProblem`). `SkillCatalogOptions::maxMessageSizeBytes` and `kRequiredMaxMessageSizeBytes` (24 MiB) size
  the transports for skills of up to 16 MiB; `SkillMarkdown::parseRemote()` reads a server's `SKILL.md`. New build
  option `MCP_SDK_ENABLE_SKILLS` (Conan `with_skills`), on by default.
- **Server Cards** (`io.modelcontextprotocol/server-card`, beta): `ServerCardBuilder`, `ServerCardPublisher` (card at
  `<endpoint>/server-card` with CORS, `Cache-Control`, strong `ETag` and `304`; optional AI Catalog; refuses cards that
  contradict `server/discover` or disclose credentials or internal addresses) and `ServerCardClient` (fetch, cache of
  at most `maxCachedCards` cards, revalidate, catalog discovery that fetches at most `maxCatalogEntryFetches` entries
  and returns the rest as `UnresolvedCatalogEntry` for `fetchCatalogEntry()`, trusted `extensionsInfo` only from the
  remote's HTTPS origin, `RemoteInputValues::allowLoopbackHttp`, `kMaxServerCardDocumentBytes` 1 MiB,
  `kMaxServerCardJsonNestingDepth` 64).
- **OAuth Client Credentials** (`io.modelcontextprotocol/oauth-client-credentials`): `OAuthClientCredentialsProvider`
  with `client_secret_basic`, `client_secret_post` or `private_key_jwt`, `connectOAuthClientCredentials()`, and the
  declare/advertise helpers. `OAuthResourceAuthorizationOptions::bindCredentialsOnFirstDiscovery` (default off) lets a
  client secret without a pinned issuer bind to the first authorization server the resource names;
  `tokenRequestTimeout` (default 30 s) bounds each request of the built-in token executor.
- **Enterprise-Managed Authorization** (`io.modelcontextprotocol/enterprise-managed-authorization`):
  `EnterpriseManagedAuthorizationProvider` (RFC 8693 token exchange for an ID-JAG at the IdP, then the jwt-bearer grant
  at the authorization server; the identity assertion comes from an application callback),
  `connectEnterpriseManagedAuthorization()`, and the declare/advertise helpers.
- **OAuth foundation**: token endpoint client (`requestToken()`, typed success and error responses), client
  authentication including `private_key_jwt` client assertions, JWS primitives for RS256 and ES256
  (`mcp::auth::jose`, with a `JwsSigner` interface for HSM or KMS keys), `AccessTokenProvider` (including optional
  atomic `accessTokenWithContext()` / `TokenWithContext`) and `CachingAccessTokenProvider` plugged into the HTTP client
  (`accessTokenProvider`), new authorization server metadata fields (`token_endpoint_auth_methods_supported`,
  `token_endpoint_auth_signing_alg_values_supported`, `grant_types_supported`,
  `authorization_grant_profiles_supported`, `jwks_uri`; `authorization_endpoint` is optional),
  `AuthorizationDiscoveryRequest::allowAuthorizationServerFallback` (default `true`),
  `OAuthHttpSecurityPolicy::allowPrivateAndLocalAddresses` (default `false`) and `dnsResolver`,
  `ResolveClientRegistrationRequest::securityPolicy` and `requestTimeout` (default `30 s`), and the default-off
  `allowLoopbackHttp` opt-in on `DiscoverySecurityPolicy` and `OAuthHttpSecurityPolicy`.
- **Built-in JWT access-token verifier** (`mcp::auth::jwt::AccessTokenVerifier`, an `OAuthTokenVerifier` and
  `OAuthAsyncTokenVerifier`) with a `JwksCache` (refresh, fetch throttle, bounded use of cached keys while the JWKS
  endpoint is unreachable) and an optional RFC 9068 profile. `JwksCacheOptions::fetchTimeout` (default 10 s) bounds
  every key retrieval; the optional `JwksCacheOptions::refreshExecutor` chooses where retrievals run. Opt-in;
  application verifiers keep working unchanged.
- **Token verification that does not hold an HTTP I/O worker.** A request whose bearer token cannot be verified at
  once is parked: its connection stays open, the worker serves other requests, and the request continues on a worker
  when the result is in. This applies to the built-in JWT verifier while it retrieves keys
  (`JwksCache::resolveAsync()`; retrievals run on `refreshExecutor` or on a thread the cache starts), to application
  verifiers that implement the new `auth::OAuthAsyncTokenVerifier`, and to any verifier behind
  `tokenVerificationExecutor`. `StreamableHttpServerRunner` does this by itself. The pieces for other setups:
  `HttpServerRuntime::setDeferrableRequestHandler()` (`HttpDeferrableRequestHandler`, `HttpResumeFunction`),
  `StreamableHttpServer::handleRequestDeferrable()` and `HttpServerOptions::deferredRequestTimeout` (30 s, then
  `503`).
- **Limits, cancellation, and egress filtering**: `RuntimeLimits::maxSseBufferedBytes` (default 4 MiB) caps what one
  live SSE stream holds for a slow reader, on the server and on the client. `Client::kDefaultMaxConcurrentSubscriptions`
  (default `64`), `Client::setMaxConcurrentSubscriptions()`, and `Client::maxConcurrentSubscriptions()` bound concurrent
  active `subscriptions/listen` streams per client. `HttpClientOptions::connectTimeout` (default 30 s), `requestTimeout`
  (default zero, no deadline), `maxResponseBodyBytes` (zero keeps 8 MiB), `dnsResolver`, `addressFilter`, and
  `HttpClientAddressBlockedError` (exported from `<mcp/transport/all.hpp>`). `mcp::transport::http::RequestCancellation`
  (`ServerRequest::cancellation`, including `waitFor()` for interruptible waits) and `HttpClientRuntime::cancelInFlight()`
  for thread-safe cancellation of in-flight HTTP client exchanges and SSE reconnect/listen-poll backoff waits.
  `DiscoverySecurityPolicy::requestTimeout` (default 30 s), passed to a custom fetcher as `DiscoveryHttpRequest::timeout`
  together with `DiscoveryHttpRequest::maxResponseBytes`, and a `maxResponseBytes` parameter on
  `fetchDiscoveryResource()`. Defaults are listed in [docs/security.md](docs/security.md).
- `Server::validateStart()` runs a server's start validators without starting it, including those registered for the
  extensions it advertises with `Server::setExtensionStartValidator()`.
- `Client::waitForDeferredDeletions()` waits for any `Client` whose last `std::shared_ptr<Client>` was dropped on a
  client- or router-owned thread to finish destruction and joins the deferred-deletion reaper thread (throws
  `std::logic_error` if called from a client- or router-owned thread).
- Lower-level transport, MRTR, and server APIs: `StreamableHttpServer::streamCount()`, `pendingSessionCount()`, and
  `setStreamClosedHandler()`, `StreamableHttpServerRunner::streamCount()` and `pendingSessionCount()`,
  `Transport::closeRequestStream()` and `StreamableHttpClient::closeRequestStream()`,
  `SseStreamChannel(maxBufferedBytes, maxBufferedWrites)` and `bufferedBytes()`,
  `mcp::http::sse::EventStreamParser` (including `EventStreamParser(std::size_t maxMessageSizeBytes)`),
  `jsonrpc::Router::stopOutboundRequests()`, `abortInFlightRequest()`, `abortAllInFlightRequests()`,
  `stopTimeoutWorker()`, `isCurrentThreadTimeoutWorker()`, and `isCurrentThreadAnyTimeoutWorker()`,
  `util::TaskReceiver::setErrorReporter()`, `TaskRecordResult::revision` and `TaskInputUpdateResult::revision`,
  `mrtr::makeInputFetcher(InputHandlerSet, ClientCapabilityKinds, RequestContext)` and
  `ClientCapabilityKinds::samplingTools`, and `SubscriptionScope`, with which `SubscriptionRegistry` keys a
  subscription by stream and records its owner (optional `stream` arguments, `cancelOwned()`, `cancelStream()`).
- Build options `MCP_SDK_CONFORMANCE_TESTS` (official conformance suite lane), `MCP_SDK_TS_INTEROP_TESTS`
  (TypeScript SDK interop lane), both off by default, and `MCP_SDK_CATCH2_JUNIT_DIR` (directory for per-executable
  Catch2 JUnit XML files produced by `ctest`, empty by default).
- Build option `MCP_SDK_SANITIZER` (`address` for AddressSanitizer with UndefinedBehaviorSanitizer, `thread` for
  ThreadSanitizer), off by default.
- Build option `MCP_SDK_IDP_E2E_TESTS` (off by default) and the `idp_e2e` tests: the `oauth_client_credentials`,
  `enterprise_managed_authorization` and `jwt_resource_server` examples run end to end against a Keycloak in Docker
  (`tests/idp_e2e/README.md`). The `consumer_find_package` example is built against the installed SDK and run under
  `ctest -L examples`, and so are the server examples `stdio_server`, `simple_stdio_server`, `dual_transport_server`
  and `http_server_auth`, driven by `examples/smoke_test_servers.py` (not on Windows). Every example now runs in CI.
  `dual_transport_server` takes its HTTP port as an optional first argument.
- Examples `tasks_extension`, `apps_extension`, `skills_extension`, `server_card`, `oauth_client_credentials`,
  `enterprise_managed_authorization` and `jwt_resource_server`; documentation in `docs/extensions.md`.

### Changed

- `OAuthServerAuthorizationOptions::tokenVerificationExecutor`: behind `StreamableHttpServerRunner` the I/O worker
  that received a request no longer waits for the verification task. The request is parked and handled when the
  task has run, so everything the server does before authorization (origin, header and session checks, parsing the
  body) runs once more at that point. A task the executor drops refuses the token. Without a response within
  `HttpServerOptions::deferredRequestTimeout` (30 s) the request is answered `503`.
  `StreamableHttpServer::handleRequest()` still waits on the calling thread.
- Removed `SessionOptions::threading` with `SessionThreading`, `HandlerThreadingPolicy` and
  `lifecycle::session::Executor` (headers `session_threading.hpp`, `handler_threading_policy.hpp`, `executor.hpp`).
  The runtime never read them; handlers run where the router, client, server and transports put them. Delete the
  assignment in code that set the option.
- The embedded `2025-11-25` schema is the current upstream file (`c4c367f9`): `Task.ttl` may be `null`, and
  `NumberSchema` `minimum`, `maximum` and `default` are numbers. `PinnedSchemaMetadata::sha256` changes accordingly.
- `PinnedSchemaMetadata::upstreamSchemaUrl` of the two embedded MCP schemas names the upstream commit whose file
  the embedded copy is (same SHA-256), instead of a `main` branch URL that no longer matched it.
- On `2026-07-28` connections, `tasks/cancel` for a task that already finished returns an empty acknowledgement
  instead of `-32602`. Sessions on `2025-11-25` keep `-32602`.
- `notifications/tasks` are delivered to `subscriptions/listen` streams whenever the tasks extension is enabled. The
  subscription acknowledgement lists only the caller's own tasks; it no longer echoes unknown or foreign task ids.
- `tools/list` for `2026-07-28` peers no longer carries `execution` (it is not part of that revision's `Tool`
  schema); `2025-11-25` sessions keep it.
- The `-32021` error for undeclared input kinds carries `data.requiredCapabilities` as a ClientCapabilities object
  (for example `{"elicitation": {"form": {}}}`) instead of an array of method names.
- Authorization server discovery compares the metadata `issuer` exactly (RFC 8414 section 3.3). A trailing slash,
  different letter case or an explicit default port is no longer tolerated, and an issuer with surrounding whitespace
  is refused. The `issuer` is kept exactly as published.
- `private_key_jwt` requires the authorization server to list the signer's algorithm in
  `token_endpoint_auth_signing_alg_values_supported`, including when `private_key_jwt` is selected explicitly; a server
  that omits the list is refused for that method.
- A bearer token that was presented but rejected (by any `OAuthTokenVerifier`, or because the verifier threw) gets
  `401` with `error="invalid_token"` in `WWW-Authenticate`. A request without credentials still gets no error code.
- `subscriptions/listen` responses stream live over SSE instead of being delivered when the stream closes.
- On `2026-07-28`, an HTTP error response (status 400 or higher) that carries a JSON-RPC error body is returned to the
  caller as that error instead of a transport exception.
- yaml-cpp (0.9) is a new default dependency, required while Skills is on. Because Skills needs OpenSSL, configuring
  `MCP_SDK_ENABLE_AUTH=OFF` or `MCP_SDK_ENABLE_TLS=OFF` now also needs `MCP_SDK_ENABLE_SKILLS=OFF`; with Conan,
  `with_auth=False` (or `with_tls=False`) now also needs `with_skills=False`.
- README and AGENTS.md state the language level as C++17, which the build has always pinned.
- `apps::linkTool()` takes the `Server` the definition is registered on (`linkTool(server, definition, link)` instead
  of `linkTool(definition, link)`) and installs the start-time link check there. All three `apps::enableApps()`
  overloads (`ServerCapabilities&`, `SimpleServer&`, `Server&`) register the process-wide check
  (`Server::setExtensionStartValidator()`), so every server that advertises Apps is checked, including one that writes
  `_meta.ui` itself and uses only core `registerTool()`. The check also covers the deprecated flat `ui/resourceUri`
  key, and its error messages name the tool and the key.
- `apps::isUiResourceUri()` now requires lowercase `ui://`, a non-empty authority (not `.` or `..`), RFC 3986
  characters without whitespace, control bytes, backslashes, or malformed percent-escapes, and no raw or
  percent-decoded `..` path segments. `UiResourceMeta::toJson()` and `apps::registerUiResource()` now throw
  `std::invalid_argument` on CSP origin tokens failing `apps::isValidCspDomain()` (empty strings, `;`, `,`, whitespace,
  control characters, or quotes), while `UiResourceMeta::fromJson()` drops peer CSP lists containing invalid entries.
- `OAuthClientCredentialsProvider` and `EnterpriseManagedAuthorizationProvider` refuse a client secret without
  `client.issuer` at construction (`OAuthClientError`, `kInvalidInput`, nothing sent). Set the issuer the secret is
  registered with, or set `bindCredentialsOnFirstDiscovery`. `OAuthClientCredentialsProvider` (and
  `client_credentials` token requests) always reject `ClientAuthenticationMethod::kNone`, even when a secret or signer
  is configured, and `OAuthClientCredentialsProvider` never falls back to a second listed authorization server.
  `EnterpriseManagedAuthorizationProvider` falls back across listed authorization servers only for unpinned portable
  Client ID Metadata Document clients without a client secret or `bindCredentialsOnFirstDiscovery`, and validates the
  resource authorization server's `token_endpoint` (URL, HTTPS, and `OAuthHttpSecurityPolicy` host/address rules) and
  authentication method before calling `identityAssertion` or contacting the IdP. Direct unpinned
  `discoverAuthorizationMetadata()` tries usable listed `authorization_servers` in order unless
  `allowAuthorizationServerFallback` is set to `false` (failing closed on `kSecurityPolicyViolation`).
- `AccessTokenProvider::authorizationContext()` is a new pure virtual function, so custom provider classes must
  implement it. The client scopes private cached results by it, so a result fetched with one token is never served for
  another (the scope used to follow only the static bearer token). `Client` calls
  `AccessTokenProvider::accessTokenWithContext()` when overridden (as by the built-in providers) for atomic token and
  cache-key pairing, and skips private-cache storage (fail-closed) if a concurrent `401` rotation overlaps a non-atomic
  custom provider read. While a provider is set, a static `bearerToken` on the same options is no longer sent.
- HTTP client connects, the MCP transport's included, give up after 30 s (`HttpClientOptions::connectTimeout`; zero
  waits as before). The built-in discovery fetcher gives up after 30 s and throws `AuthorizationDiscoveryError`
  (`kNetworkFailure`) instead of raw Boost errors; the providers' built-in token executor gives up after 30 s and stops
  reading a response at 1 MiB.
- The loopback-HTTP opt-ins of the authorization providers and of `discoverAuthorizationMetadata()` are ignored unless
  the MCP endpoint is itself a loopback host. Dynamic client registration (`resolveClientRegistration`) narrows
  `securityPolicy.allowLoopbackHttp` to loopback `http` or `https` `authorizationServerMetadata.issuer` hosts, so a
  remote issuer cannot use it to reach loopback HTTP or HTTPS `registration_endpoint` URLs. `JwksCache` rejects
  `jwksUri` values containing `#fragment` at construction with `std::invalid_argument`, narrows `allowLoopbackHttp` to
  loopback `jwks_uri` hosts so remote endpoints cannot redirect to plain loopback HTTP, and no longer admits plain
  `http` via `requireHttps = false`. The JWKS size limit applies while the body is read.
- `StreamableHttpServerRunner::start()` calls the server factory once and runs that server's start validators before
  it binds. When one refuses (for example an MCP Apps tool linking an unreadable UI resource), `start()` reports the
  reason to `transportOptions.http.errorReporter` and throws, and the runner stays stopped; before, the first request
  failed instead. The validated server serves the first session or the stateless requests, so the number of factory
  calls is unchanged. `CombinedServerRunner` behaves the same.
- `tasks/update` refuses an outstanding key whose value is not a valid `InputResponse` (`-32602`, nothing applied) and
  ignores keys that are not outstanding, whatever their value. Before, any invalid value was refused at parse time with
  `-32600` (HTTP 400 over Streamable HTTP). An update that applied nothing notifies no subscriber, and neither does one
  that answered the last outstanding request: the status change that follows is what subscribers see.
- `SkillsClient::listSkills()` and `listAllSkills()` report invalid entries, and every copy of a URI listed more than
  once, in `SkillListPage::problems` instead of throwing; the other entries are returned.
- Skills message size: a skill may hold 16 MiB and each file travels whole in one `resources/read` response, so a
  Skills host and server need `limits.maxMessageSizeBytes` of at least `kRequiredMaxMessageSizeBytes` (24 MiB) instead
  of the 1 MiB default. Set it on the client transport (`HttpClientOptions::limits`, `StdioClientOptions::limits`), on
  the server transport (`StreamableHttpServerOptions::http.limits`, `StdioServerOptions::limits`) and in
  `SkillCatalogOptions::maxMessageSizeBytes`. The defaults are unchanged; a catalog now warns (through `onWarning`, else
  on standard error) about each file and skill whose response would exceed its limit, and server pages end before they
  would, so a page can hold fewer than `pageSize` entries.
- Skills: skill paths, manifest resource URIs, dynamic skill requests (with single-pass canonical percent-decoding,
  including the `SKILL.md` directory-read guard), and client directory listings (requiring direct-child entries) now
  reject empty, `.`, or `..` segments, `\`, `:`, NUL, invalid UTF-8, trailing dots or spaces, and Windows reserved
  device names; invalid dynamic requests are answered as unknown resources without invoking callbacks.
  `SkillCatalog::addDirectory()` now enforces hard walk caps `SkillCatalogOptions::maxDirectoryFiles` (default `8192`)
  and `maxDirectoryBytes` (default `256 MiB`), throwing `std::invalid_argument` if exceeded; `SkillsClient::readSkillFile()`
  enforces `SkillsClientOptions::maxDynamicSkillFiles` (default `512`) and `maxDynamicSkillBytes` (default `16 MiB`) on
  `"dynamic"` skills, throwing `SkillVerificationError` (`kSize`) if exceeded (raise those options if a directory or
  dynamic skill legitimately exceeds the defaults). `SkillsClient` accepts the YAML core-schema tags (`!!str`, `!!int`
  and so on) in a server's `SKILL.md`.
- Server Cards: `ServerCard::parse()` now caps documents at `kMaxServerCardDocumentBytes` (1 MiB) and JSON nesting
  depth at `kMaxServerCardJsonNestingDepth` (64, shared with `discoverCatalog()`). `websiteUrl` and `repository.url`
  require `http`/`https`, and `icons[].src` requires `http`/`https` or base64-encoded `data:image/*`.
  `ServerCardClient::discoverDomain()` now accepts bare DNS host names only (rejecting ports, schemes, userinfo, paths,
  queries, fragments, brackets, trailing dots, and numeric/`inet_aton` IPv4 host forms). `resolveRemote()` now expands
  URL templates per URI component: templates declare a literal `http://`/`https://` scheme or start with a leading
  base-URL variable (`{baseUrl}`, `{baseUrl}/mcp`) requiring `https://` unless `RemoteInputValues::allowLoopbackHttp`
  opts in for loopback hosts; whole-host variables accept multi-label ASCII DNS names while partial or literal-adjacent
  host variables stay single labels; path and query variables are RFC 3986 percent-encoded; fragments, userinfo,
  backslashes, unexpanded placeholders, raw or percent-encoded dot segments, malformed or variable-spliced `%` escapes,
  literal `%2f`/`%5c` in paths, empty collapsed path segments, numeric/`inet_aton` IPv4 host forms, and trailing DNS
  dots are refused across caller values and card `default`/`value`/`choices` alike. A catalog discovery fetches at most
  16 `url` entries by default (`maxCatalogEntryFetches`); the rest come back in `CatalogDiscoveryResult::unresolved`.
  The card cache holds at most 64 cards (`maxCachedCards`). Header names must be RFC 9110 tokens and `resolveRemote()`
  refuses hop-by-hop and framing headers. The publisher also refuses literal values or defaults of the variables a
  credential header refers to, credential queries in URLs that start with a template or have a templated port, and
  internal hosts written with a trailing dot. The card client honours `allowLoopbackHttp` when the top-level card or
  catalog URL is loopback.
- A slow reader of a live `subscriptions/listen` stream is disconnected once the server holds `maxSseBufferedBytes`
  (default 4 MiB, never less than one message of `maxMessageSizeBytes`) or `maxSseBufferedMessages` (1024; zero sets
  no event limit) unread for it, and its subscription ends, instead of growing server memory. The notifications a
  stateless request emits while it is handled are held under the same limits. A live stream also ends at
  `maxSseStreamDuration`. The client stops reading while it holds `maxSseBufferedBytes` unread, so TCP flow control
  slows the server down.
- Subscriptions are keyed by the request's stream and record their owner: `notifications/cancelled` cancels only the
  caller's own subscription, and on a shared stateless HTTP server an anonymous caller's cancellation is ignored
  (closing the stream cancels). On Streamable HTTP `ClientSubscription::cancel()` closes the listen stream and sends
  no `notifications/cancelled`. The server ends the subscription and frees the stream as soon as the client goes away
  or the runtime ends the stream at `maxSseStreamDuration`, not at the next delivery.
- `HttpClientOptions::requestTimeout` also bounds a streamed request (`ServerRequest::streamResponse`) until its
  response header arrives, and the whole read of a plain response. A `connectTimeout` or `requestTimeout` too large
  for the clock means no deadline instead of one already passed.
- On `2026-07-28`, `Server::sendRequest()` answers `-32600` (servers send no requests in that revision; use
  `InputRequiredResult` input requests), and a response stream carries only notifications while its request is
  handled.
- A tasks declaration counts only with a settings object and a known `revision`, as for other extensions (`true` or
  `{"revision": "9"}` declares nothing). `Mcp-Name` is required only when the request carries the mapped `params`
  member; a header that is sent must still match. A `2026-07-28` notification no longer falls back to the extensions
  negotiated by a legacy `initialize`.
- `waitForTask()` waits at most `TaskWaitOptions::maxPollInterval` (1 minute) between polls, whatever `pollIntervalMs`
  the server sends, and polls once more at its `timeout`.
- An authorization failure on a `2026-07-28` request is reported as such: HTTP 401 and 403 reach the caller as
  `transport::http::HttpStatusError` (status code and `WWW-Authenticate` values), and an exception thrown by an
  `AccessTokenProvider` reaches the caller with its own type. `Client::start()` can therefore throw when its
  `server/discover` probe is refused. Before, these failures made the client fall back to the `initialize` handshake
  and surfaced as `-32603`.
- Extension declarations made with `Client::declareExtension()` survive a later `setInitializeConfiguration()`; use
  `withdrawExtension()` to remove one.
- `Client::stop()` and `~Client()` serialize teardown, cancel open subscriptions, unconditionally shut down the
  transport (including shutting down the stdio subprocess and joining its reader thread even during concurrent
  unexpected disconnects), abort in-flight requests, stop and join the router's outbound timeout worker
  (`Router::stopTimeoutWorker()`), join subscription and internal worker pools (including task-augmented
  `elicitation/create` handlers), and release internal locks before invoking or destroying user callbacks, so no client
  or router thread calls into the client after `stop()` returns. Calling `Client::stop()` from inbound
  request/notification handlers, `listen()` handlers, task-augmented async workers, or router timeout callbacks now
  throws `std::logic_error` without modifying client or transport state (move `stop()` to an application thread; calling
  `Client::stop()` from a `sendRequestAsync` response callback remains allowed: it completes shutdown and defers only
  the callback-pool join to the next external `stop()` or `~Client()`, or returns at once when another thread is
  already stopping the client). Dropping the last
  `std::shared_ptr<Client>` on any client- or router-owned thread defers destruction to an on-demand reaper thread
  (shared by each `Client` deleter so static-storage clients tear down cleanly at exit); call
  `Client::waitForDeferredDeletions()` from an external thread to join deferred destructions deterministically before
  exit (`waitForDeferredDeletions()` throws `std::logic_error` on any client- or router-owned thread).
- `Client::listen()` and `Client::listenTasks()` no longer start detached threads or occupy the client's bounded
  request worker pool: non-blocking transports use completion-driven stream tracking and streaming sends run on
  dedicated joined subscription workers, so opening concurrent streams no longer starves other requests. Concurrent
  active `subscriptions/listen` streams are capped at `Client::kDefaultMaxConcurrentSubscriptions` (`64`, throwing
  `std::runtime_error` when exceeded; call `Client::setMaxConcurrentSubscriptions()` with a positive limit to adjust the
  cap). Cancelling a subscription (`ClientSubscription::cancel()`, `Client::cancelSubscription()`, or a listen timeout)
  frees its cap slot immediately so an immediate replacement `listen()` at the cap succeeds on both Streamable HTTP and
  stdio; a cancelled or timed-out listen request is never sent afterwards, and cancelling before send starts sends
  neither `closeRequestStream()` nor `notifications/cancelled`. A `listen()` on a stopped client fails at once with
  "client is stopping".
- OAuth token requests now unconditionally refuse cross-origin redirects regardless of
  `OAuthHttpSecurityPolicy::requireSameOriginRedirects`. OAuth token endpoints (including redirect hops) and dynamic
  client registration (`resolveClientRegistration`, with a 30 s default `requestTimeout` and 1 MiB body limit in the
  built-in executor) now block private and local addresses by default; authorization servers on private networks
  require setting `OAuthHttpSecurityPolicy::allowPrivateAndLocalAddresses = true` (while `allowLoopbackHttp` continues
  to exempt loopback hosts, narrowed on `resolveClientRegistration` to loopback issuers). Outbound SSRF filtering across
  discovery, JWKS, Server Cards, token endpoints, and dynamic
  registration also blocks IPv6 transition, special-purpose, site-local, and scoped ranges (`::/96`, `::ffff:0:0:0/96`,
  NAT64 `64:ff9b::/96` and `64:ff9b:1::/48`, `100::/64`, `100:0:0:1::/64`, `2001::/23`, `2002::/16`, `3fff::/20`,
  `5f00::/16`, `fec0::/10`, ISATAP with private IPv4), IPv4 `192.88.99.0/24`, trailing-dot `localhost.`/`*.localhost.`
  names, and IPv6 zone IDs. Built-in HTTP clients resolve DNS once per hop at connect time and connect to any allowed
  address of a dual-homed host (refusing hosts with no allowed addresses); custom fetchers retain strict pre-flight DNS
  checks.
- `HttpServerRuntime` now enforces `limits.maxMessageSizeBytes` on incoming plain and TLS request bodies (returning
  HTTP `413 Payload Too Large` and closing the connection; raise `limits.maxMessageSizeBytes` if clients send bodies
  above 1 MiB) and enforces a fixed 64 KiB request header limit (returning HTTP `431 Request Header Fields Too Large`).
  Streamable HTTP request validation now rejects duplicate `MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name`, and
  `Mcp-Param-*` headers as well as comma-joined `MCP-Protocol-Version` or `Mcp-Method` values with HTTP `400` and
  JSON-RPC `-32020` (`HeaderMismatch`) on `2026-07-28` requests, and rejects duplicate `MCP-Protocol-Version` headers
  with HTTP `400` on legacy requests and in `validateServerRequest()`.
- `Server::stop()` and `~Server()` now close open subscriptions, cancel in-flight legacy and modern tasks before
  aborting in-flight outbound requests (so workers released by an aborted server-to-client request find their task
  already cancelled instead of recording a normal completion), and join all task workers before returning (avoiding
  deadlock if called from inside a worker, and reporting cancellation or teardown exceptions through the error reporter
  without skipping joins). A tool task handler that ignores cancellation and blocks indefinitely in user code will block
  `Server::stop()` and `~Server()` indefinitely; handlers should check `ToolTaskContext::isCancelled()` /
  `waitForCancellation()` or register `onCancel()`. `ToolTaskContext` mutators (`setStatusMessage()`, `setTtl()`,
  `setPollInterval()`, `requestInput()`) return `false` / `std::nullopt` without touching the `TaskStore` after the
  owning `Server` has been destroyed. `StreamableHttpServerRunner` closes each session's outbound path before clearing
  transport state and offloads per-session `Server::stop()` calls triggered by HTTP `DELETE`, 404 cleanup, or idle/LRU
  eviction onto a background pool so unrelated sessions are not stalled; `StreamableHttpServer::enqueueServerMessage()`
  refuses session-targeted messages for inactive or removed sessions (and when `maxSseBufferedMessages == 0`),
  preventing unbounded queue growth and stale delivery if a session ID is reused.
- `InMemoryTaskStore` now requires exact `authContext` equality (`storedTask.authContext == callerAuthContext`):
  anonymous (`std::nullopt`) tasks are no longer visible to authenticated callers, and authenticated tasks remain
  invisible to anonymous callers; anonymous-to-anonymous access (such as stdio) still works.
- URL-mode elicitation now restricts target URLs to absolute `http://` and `https://` URLs without userinfo,
  whitespace, or control characters (rejecting `javascript:`, `file:`, `data:`, `ftp:`, and relative URLs) across both
  direct `elicitation/create` requests and `2026-07-28` MRTR/task `inputRequests`. `Client` MRTR and task
  `inputRequests` now enforce declared client capabilities (`elicitation.form`, `elicitation.url`, `sampling`,
  `sampling.tools`, `roots`), form-mode `requestedSchema` and `content` validation, and sampling request/result
  validation before invoking user callbacks or sending `tasks/update`. Form-mode elicitation now accepts untitled and
  titled multi-select enum schemas (`type: "array"` with `items.enum` or `items.anyOf[{const, title}]`), `string[]`
  answers, and finite fractional numbers (`NumberSchema`), while refusing `$ref`/`$defs`/unsupported-keyword or
  uncompilable schemas before running handlers (returning `-32602` on direct requests and declining the round on
  MRTR/task flows).
- Live Streamable HTTP SSE streams now discard unterminated trailing bytes at stream EOF per the WHATWG Server-Sent
  Events specification instead of failing with a JSON parse error (`sse::parseEvents()` keeps EOF flush for whole-body
  compatibility). `EventStreamParser` and `StreamableHttpClient` also discard data-less `event:` blocks per WHATWG SSE
  (retaining only `id`/`retry` metadata), clear `Last-Event-ID` on an empty `id:` field so no empty `Last-Event-ID`
  header is sent, and apply `maxMessageSizeBytes` to the combined `id` + `event` + `data` size of each event, however
  the event is framed or split across reads; a single line that grows past the limit is refused as well.
- Cancelling a Streamable HTTP request (`closeRequestStream()`) or stopping `StreamableHttpClientTransport` /
  `HttpClientRuntime` now aborts in-flight exchanges immediately even before response headers arrive and interrupts SSE
  reconnect and listen-poll backoff waits at once (`RequestCancellation::waitFor()`). `closeRequestStream()` remembers a
  bounded set of modern request IDs cancelled before `send()` starts (cleared on `closeLiveStreams()` and `stop()`),
  late cancellations after completion do not abort a subsequent request reusing that ID, and a new `send()` reusing that
  ID registers its live cancellation state immediately so cancellation during request preparation or execution still
  aborts it. `RequestCancellation::cancel()` runs its hook at most once and destroys captured hook state before
  unblocking `clearHook()`, and `clearHook()` is safe to call reentrantly from inside a hook.
- `jwt::verificationFailureName()` now returns the full set of stable `snake_case` failure names even when built with
  `MCP_SDK_ENABLE_AUTH=OFF`.

### Fixed

- `StreamableHttpServerRunner` ended a session on every HTTP `DELETE` that named it, also one the server refused
  (`401` without a valid token, `403`, `405` with `allowDeleteSession = false`), and on every `404`, also one for
  an unknown path. Knowing a session id was therefore enough to end the session without a token. The runner now
  ends a session only when the transport no longer holds it: after an accepted `DELETE`, and after a `404` for an
  unknown, expired or terminated session. A `GET` that resumes with an unknown `Last-Event-ID` stream still gets
  `404` but no longer ends its session. New: `StreamableHttpServer::sessionState()`.
- Examples: `http_listen_example` proposed `2026-07-28` in an `initialize` handshake and failed; it now uses
  `2025-11-25`, the revision its session-based GET listen belongs to. It also waited exactly one second for the
  client's answer and failed on a slow machine; it now continues when the answer arrives. `http_client_auth` decoded the hex digits
  `a` to `f` of a percent-encoded redirect wrongly and stopped with "HTTP endpoint URL must be a valid absolute URL".
  The examples that end on their own now run under `ctest` (label `examples`).
- A `Router` that uses a shared timeout pool (`RouterOptions::timeoutPool`, `applySharedPools()`, and therefore every
  session of a `StreamableHttpServerRunner`) could be destroyed while one of its timeout handlers was still running
  on that pool, for example while it sent the cancellation that follows a timeout. The destructor now waits for
  those handlers, as it already did with a dedicated timeout worker, and a timer that fires later no longer touches
  the router.
- A `Router` with its own timeout worker that was destroyed from inside its timeout handling (for example by the
  outbound sender, while it sent the cancellation that follows a timeout) destroyed the worker's thread pool on that
  worker: a use-after-free on POSIX, a hang on Windows. The pool is now destroyed on a helper thread once the worker
  has left the handler. (`Client` was not affected; it already defers its own destruction.)
- `Client::discover()` on a client in legacy mode sent `server/discover` without the `MCP-Protocol-Version` and
  `Mcp-Method` headers, so a Streamable HTTP server refused it (HTTP 400, `-32020`). The probe is now sent as a
  `2026-07-28` request in either mode; when it fails, a legacy client gets its previous header state back.
- `server/discover` retried without limit when a peer answered every attempt with `-32022` and another supported
  version. It now retries once, and only with a stateless revision (`2026-07-28` or later): a `-32022` that names
  only handshake revisions such as `2025-11-25` is reported (`UnsupportedProtocolVersionError` from `discover()`,
  the `-32022` error from other requests) instead of re-sending a `2026-07-28`-shaped request under that name.
  A version that a failed probe tried is no longer kept, and `setProtocolMode(ClientProtocolMode::kStateless)`
  starts again from the `2026-07-28` revision.
- Stateless request ids: a `2026-07-28` request that reused the JSON-RPC id of an earlier, finished request was
  refused with `-32600` (HTTP 400), because the router remembered every id and counted all stateless requests as
  one sender. An id is now refused only while an earlier request with that id is still in flight, and each stateless
  HTTP request is its own sender. `initialize`-based sessions still refuse any reused id.
- Stream routing: stateless HTTP requests had no `streamId`, so notifications a handler sent while answering a request
  never reached that request's response. They are now written to the response as SSE, ahead of the result.
- Modern task methods: `tasks/get`, `tasks/update` and `tasks/cancel` from `2026-07-28` peers were rejected at parse
  time (the pinned core schema has no task types; over HTTP the request got 400). Task messages and results are now
  validated against the vendored ext-tasks schema, which is embedded in the library.
- Schema refresh: the pinned `2026-07-28` core schema is refreshed to upstream `d1671b88` (three `description`
  strings changed, no validation keyword), and the digest the validator reports matches the embedded bytes.
- Stateless Streamable HTTP streams are freed once their response is built; they used to accumulate for the life of
  the server.
- Tools with a static task policy (`execution.taskSupport`) validate their arguments before a task is created.
- A completed task's inlined `CallToolResult` carries `resultType: "complete"`, which `2026-07-28` requires; the
  ext-tasks client rejected such tasks.
- A `2026-07-28` request that fails schema validation is answered with its own id when the id is readable, instead of
  `null`. Legacy requests keep `null`.
- MCP Apps tools that answer `runAsTask()` create a task or run inline instead of returning an error result.
- JWKS cache: a hung or failing retrieval, a refresh executor that drops its task, or a throwing clock no longer
  blocks later lookups; the outage rule applies instead.
- `jose::verifyJwsCompact()` refuses a header with duplicate members, comments or invalid UTF-8.
- JWT timestamp clamping and JWKS cache: fixed floating-point-to-integer overflow when converting far-future or
  far-past RFC 7519 `NumericDate` values (`exp`, `nbf`, `iat`), clamping out-of-range timestamps to
  `std::chrono::system_clock::time_point` limits; fixed a `JwksCache` race with `refreshExecutor` where a lookup whose
  background fetch completed before relocking could wait for a subsequent fetch, and fixed overflow on very large
  `refreshInterval`, `maximumAge`, `minimumFetchInterval`, and `fetchTimeout` durations.
- Token provider concurrency and lifetime clamping: `CachingAccessTokenProvider`, `OAuthClientCredentialsProvider`, and
  `EnterpriseManagedAuthorizationProvider` now coalesce concurrent token acquisitions and `401` discoveries without
  holding locks across HTTP I/O or callbacks; `CachingAccessTokenProvider::rebind()` wakes waiting callers atomically
  with leader commits and waiters re-check the binding before returning, so concurrent callers are never left parked and
  never receive a token or error from a replaced authorization server; concurrent waiters on a failed acquisition or
  discovery receive independent exception instances (falling back to the original `std::exception_ptr` if cloning throws
  instead of terminating the process); oversized or non-positive token, assertion, and ID-JAG lifetimes clamp safely
  instead of overflowing.
- URL parsing now terminates paths and queries at `#`, preventing fragment text after `?` from leaking into request
  targets.
- Live Streamable HTTP SSE parsing and exchange teardown: fixed streams failing when an initial event spans the HTTP
  header read and subsequent stream reads, and ensured `HttpClientRuntime` releases an exchange's cancellation hook
  before destroying its connection on every path; SSE parsing discards `:` keep-alive comments without counting them
  toward `maxMessageSizeBytes`, strips an optional leading UTF-8 BOM across chunk boundaries, supports CR/LF/CRLF line
  endings, ignores `id:` fields containing NUL, ignores invalid `retry:` values without clearing earlier delays,
  preserves `Last-Event-ID`/`retry`/`responseStreamOpen`, and resumes pre-`2026-07-28` streams on clean EOF before the
  final response.
- HTTP server SSE and TLS teardown: live SSE responses now track per-write `connectionIoTimeout` deadlines
  independently of disconnect-watch reads; TLS error-drain teardown stops immediately on cancellation or TLS shutdown
  timeout; `SseStreamChannel` invokes availability callbacks outside its mutex, serializes concurrent writers with
  wake-up coalescing, prevents replacement callback overlap, and releases its stored callback once closed or finished.
- `StdioServerRunner` now serializes all stdout writes (responses, outbound notifications, subscription fan-out, and
  error responses) through one closed-on-exit output channel.
- `StreamableHttpServerRunner` and `SubscriptionRegistry` now buffer notifications emitted between
  `subscriptions/listen` acknowledgment queuing and activation in FIFO order (capped at 4096 messages per subscription;
  overflowing terminates the subscription with a JSON-RPC internal error and closes the HTTP SSE stream, including when
  `SubscriptionRegistry::close()`, `closeAll()`, or `Server::stop()` closes an overflowed subscription before activation
  drains it), `SubscriptionRegistry::close()` waits for any in-progress drain so no buffered notification follows the
  final response, and re-entering `SubscriptionRegistry::activate()` from a `SubscriptionSink::write()` callback on the
  draining thread no longer self-deadlocks.
- `TaskReceiver` status notifications now track monotonic per-task store revisions (with full-field fingerprint and
  sticky-terminal fallback for custom stores leaving `revision == 0`), delivering sub-second metadata updates (`ttl`,
  `pollInterval`, `statusMessage`, `inputRequests`) without delivering stale states after newer ones.
- `SimpleServer::build()` now infers `tools`, `resources`, `prompts`, and `tasks` capabilities from registrations added
  inside `SimpleServer::configure()` hooks as well as direct builder calls.
- Disk-backed `SkillCatalog` walks, reads, and re-hashing are hardened against symlink/reparse-point TOCTOU escapes
  (POSIX pinned root fd with `openat(..., O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)`, clearing `O_NONBLOCK` after `S_ISREG`;
  Windows absolute roots and non-delete-shared pinned directory handles with final-path verification), FIFO hangs, and
  unbounded reads past a file's registered size.
- `ServerCardClient` `304 Not Modified` revalidation now evicts entries when stored or revalidation `Cache-Control`
  headers contain `no-store`, combines multiple `Cache-Control` headers, updates `max-age`/`no-cache` per RFC 9111
  §4.3.4, refuses mismatched `ETag`s by refetching unconditionally, prevents an in-flight `304` from resurrecting a
  concurrently evicted entry or overwriting a newer `200`, and deducts `Age` and request delay when computing
  freshness.
- Client caching, startup probe, and paginated tool schemas: `listTools()`, `listResources()`, `readResource()`,
  `listResourceTemplates()`, and `listPrompts()` now store private responses under the authorization context that
  actually obtained the response (including after mid-call HTTP 401 token binding or rotation, skipping cache storage if
  a concurrent `401` rotation overlaps a non-atomic custom provider read); all high-level stateless `Client` operations
  (`callTool`, `callToolOrTask`, `getPrompt`, `listen`, `listenTasks`, `waitForTask`, list/read helpers, `sendRequest`,
  `sendNotification`) wait for a single coalesced `server/discover` probe, calls before `start()` or after `stop()` fail
  without latching legacy mode, and stdio inbound handlers running on the stdio reader thread skip waiting on an
  in-flight probe so sending notifications during startup does not stall or misclassify a modern server as legacy;
  paginated `listTools()` calls retain `x-mcp-header` tool input schemas across continuation pages while still clearing
  disappeared tools on a fresh first-page listing.
