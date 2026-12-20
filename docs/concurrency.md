# Concurrency and Lifetime

This page says on which threads the SDK runs your code, what may run at the same time, which calls
block, and what `stop()` and destruction guarantee. The headers hold the details. Identifiers in
square brackets, such as [GAP-P-516], name the test scenario that checks a statement; the scenarios
are listed in `tests/extensions/registry/`. CM-P-252, CM-N-253 and CM-N-255 are proved by the
policy record of each pipeline (lane L7); CM-P-256, CM-P-901 and CM-N-902 by the soak and
benchmark records taken at milestone gates (lanes L8 and L9).

Coming from 0.2.5? See [Migrating to 0.3](migration_0.3.md).

## The runtime

The SDK starts threads only inside a `mcp::runtime::Runtime` (`include/mcp/runtime/runtime.hpp`):
clients, servers, runners and transports create none of their own. Two exceptions: the stdio client
transport reads each child process on one thread of its own, and on Windows a second thread reads
the child's stderr when it is captured. Neither runs your code [CM-N-233]. Your code runs on a
thread of a runtime, or on a thread of yours that calls into the SDK.

A runtime has three executors:

| Executor | Size (`RuntimeOptions`) | What runs there |
|---|---|---|
| `ioExecutor()` | `ioThreads`, default 2 | Sockets, connection strands, timers, request timeouts |
| `handlerExecutor()` | `handlerThreads`, default 0 = `max(4, std::thread::hardware_concurrency())` | Request and notification handlers, response and progress callbacks, task work |
| `blockingExecutor()` | `blockingThreads`, default 8 (an upper bound) | Work that may block: the wait for a legacy handler's pending `std::future`, the hooks of the HTTP client transport's asynchronous sends and listen loop, JWKS retrievals of `JwksCache::resolveAsync()`, stdio writes a child does not take at once |

A runtime that owns threads also starts four lookup threads with its first host name lookup for an
authorization or discovery request. When all four are busy, the lookup runs on the calling thread.

| Runtime | Threads | Use |
|---|---|---|
| `Runtime::shared()` | Created on first use with default options | The default of every object that names no runtime |
| `Runtime::create(options)` | Owns its threads | A component that must not share threads with the rest of the process |
| `Runtime::manual()` | None. The three executors are one queue that `poll()` and `runOne()` run on the calling thread | Tests and single-threaded hosts [CM-P-007, CM-N-015] |
| `Runtime::adopt(io, handlers, blocking)` | None of its own. It runs on the executors you pass | Hosts with their own `io_context` or thread pools |

These options name a runtime; empty means `Runtime::shared()`: `SessionOptions::runtime` (a
`Client`, or a `Server` built from session options), `ServerConfiguration::runtime`,
`RouterOptions::runtime`, `HttpClientOptions::runtime`, `HttpServerOptions::runtime`,
`StreamableHttpServerRunnerOptions::runtime`, `JwksCacheOptions::runtime` and
`LoopbackReceiverOptions::runtime`. `StdioServerRunnerOptions::runtime` and
`CombinedServerRunnerOptions::runtime` are not used. A `Server` runs on
`ServerConfiguration::runtime` when it is set, else on `sessionOptions.runtime`, else on
`routerOptionsOverride->runtime`. The server's router always runs on the server's runtime: a
`routerOptionsOverride->runtime` that names another one is refused with `std::invalid_argument`.
The session that `Server::create()` builds runs on the server's runtime unless
`sessionOptions.runtime` names one. With no runtime given, `HttpServerOptions::workerThreadCount`
greater than zero makes a `StreamableHttpServerRunner` create a private runtime with that many I/O
threads.

Your code does not run on an I/O thread [GAP-P-516, CM-P-066]. The exceptions are stated in their
headers: the completion of `HttpClientRuntime::asyncExecute()`, and the continuation of a deferred
request of a standalone `HttpServerRuntime` that has no hop installed
(`HttpServerRuntime::setGuardedSecondPassHop()`). Both must return quickly. On `Runtime::manual()`
everything runs on the thread that polls, and on an adopted runtime the executors are yours.

Dropping the last reference to a private runtime on one of its own threads is allowed; it then
does not join that thread [CM-P-011].

## Where your code runs

| Code | Thread | Order |
|---|---|---|
| Server request handlers (tools, resources, prompts, completion, `registerRequestHandler()`) served by a runner | Handler executor of the server's runtime | Side by side; one at a time with `kSerial` [GAP-P-414] |
| A handler that `Server::handleRequest()` runs | The calling thread (on `Runtime::manual()`: when the runtime is polled) | — |
| Task work (`CallToolResult::runAsTask()`, task-augmented `tools/call`) | Handler executor of the server's runtime | Side by side [CM-P-122] |
| Server notification handlers, `StdioServerRunner` | The thread inside `run()` | One at a time, in arrival order; reading waits meanwhile |
| Server notification handlers, `StreamableHttpServerRunner` | Handler executor, after the `202` | Each on its own; two notifications of one session may run at the same time [GAP-P-518] |
| The `ServerFactory` of `StreamableHttpServerRunner` | The thread of `start()` for the first server; a handler thread for every later one | Other sessions are answered meanwhile [GAP-P-509, GAP-P-510, GAP-P-511] |
| Bearer-token verifier and `requiredScopesResolver` of the HTTP server | The handler thread that handles the request, or the caller of `StreamableHttpServer::handleRequest()`; the verifier on `tokenVerificationExecutor` when one is set | — [GAP-P-303, GAP-P-304, GAP-N-301] |
| Client request handlers (roots, sampling, elicitation, `registerRequestHandler()`) | Handler executor of the client's runtime | Side by side; one at a time with `kSerial` [GAP-P-604, GAP-P-605, GAP-P-606] |
| Client notification handlers, `listen()` handlers, `sendRequestAsync()` callbacks, the client's error reporter | Handler executor of the client's runtime | One at a time, in arrival order [GAP-P-712] |
| `Router` progress callbacks and response callbacks | Handler executor of the router's runtime | One at a time, in arrival order |
| `AccessTokenProvider`, `RequestExecutor`, `waitBeforeReconnect`, `reconnectDelay` of the HTTP client transport | The calling thread for a synchronous send (`send()`, `Client::sendNotification()`); the blocking executor for requests and the listen loop | — |
| `dnsResolver`, `addressFilter` of `HttpClientRuntime` | The calling thread of `execute()`; the blocking executor for `asyncExecute()` | — |
| Token acquisition of the built-in token providers, with `identityAssertion()` and a custom `tokenHttpExecutor` | The thread that asked for the token; other callers wait on their own threads | One acquisition at a time [GAP-P-953, GAP-N-954] |
| JWKS retrieval, with a custom `httpFetcher` | `refreshExecutor` when set; else the thread inside `JwksCache::resolve()`, or the blocking executor for `resolveAsync()` | One retrieval at a time [GAP-P-905, GAP-P-906] |
| `SchemaValidationOptions::resolver` | The thread that calls the validator | — |

None of this code runs while the SDK holds one of its locks, so it may call back into the object
that called it [GAP-P-303, GAP-P-304, GAP-P-305]. One exception: a `CombinedServerRunner` calls its
`ServerFactory` under the runner's factory lock, so the factory must not call the runner.

No thread waits for the creation of the runner's stateless server: a stateless request or
notification arriving meanwhile is deferred, and the creating thread hands it on.
The deferred messages are handed on in the order they arrived, after the message that started
the creation, and none arriving later overtakes them: a request is dispatched at once, a
notification is posted to the handler executor, where its handler runs. With more than one
handler thread their handlers then run side by side; with `kSerial` the request handlers run one
at a time in the order the requests were handed on, and a notification's handler is not ordered
with them. A creation that fails calls the factory once: the message that started it fails (a
request is answered with an error, a notification is refused with `400`), each deferred request
is answered with an error, and each deferred notification is reported to the error reporter and
dropped. The next message that arrives starts a new creation. At most 1024 notifications wait for
a creation; the next one is refused with `400`. Once the runner's `stop()`
has begun, the creation hands nothing more to the server, by one rule for the message that
started it and the waiting ones: a request is answered "Server is shutting down.", and a
notification is not delivered - refused with `400` when it started the creation, dropped when it
waited, its `202` sent already.

## Handler concurrency

Request handlers of one client or one server run side by side by default, on every transport,
stdio included. An answer is sent when its handler is done, so answers may leave in another order
than the requests came; JSON-RPC ids pair them up [GAP-P-414]. A handler that blocks occupies one
handler thread and holds back nothing else: `ping` keeps answering while twice `handlerThreads`
handlers block [GAP-P-516].

A handler may wait for the answer to a request it sends to the peer, over stdio and over HTTP:

- A tool handler of a legacy session may call `Server::sendRequest(...).get()`, for example for
  `sampling/createMessage` [CM-P-230, GAP-P-517, GAP-P-401].
- A client request handler may wait for the server's reply [GAP-P-403, GAP-P-411].
- On `2026-07-28` a server sends no requests: `Server::sendRequest()` answers `-32600` at once. A
  handler asks for input with `CallToolResult::inputRequired` or, in task work, with
  `ToolTaskContext::requestInput()`.

Give such a request a timeout (`OutboundRequestOptions::timeout`, `RequestOptions::timeout`; the
default 0 means none). Without one, a peer that never answers holds the handler thread until
`stop()` ends the request with an error [GAP-P-501], or the shutdown of the runtime does.

To get one handler at a time, in arrival order, set `jsonrpc::HandlerConcurrency::kSerial`:

| Object | Option |
|---|---|
| `Client` | `SessionOptions::handlerConcurrency` |
| `Server` | `ServerConfiguration::sessionOptions.handlerConcurrency`, or `SessionOptions::handlerConcurrency` for `Server::create(SessionOptions)`; `routerOptionsOverride` does not set it |
| `Router` | `RouterOptions::handlerConcurrency` |

With `kSerial` the handlers share one queue with the notification handlers and callbacks of that
object. A handler that blocks then holds back everything behind it, including the
`sendRequestAsync()` callback it may wait for; the future of `sendRequest()` is not held back.

## Calls that block

| Call | Blocks until |
|---|---|
| Typed client methods (`listTools()`, `callTool()`, ...), `future.get()` on `sendRequest()` | The answer, an error, the request's timeout or `stop()`; in stateless mode first the `server/discover` probe (at most 5 s) |
| `Client::start()` in stateless mode, `discover()`, `listen()` (until the acknowledgment), `waitForTask()` | The probe, the acknowledgment or the task's end |
| `Client::sendNotification()` over HTTP | The exchange, made on the calling thread |
| `StdioServerRunner::run()`, `CombinedServerRunner::start()` with stdio, `runStdio()` | The end of the input or `stop()` |
| `StreamableHttpServer::handleRequest()` | The token verification and a deferred answer, on the calling thread |
| `HttpClientRuntime::execute()` | The exchange |
| `JwksCache::resolve()`, `AccessTokenVerifier::verify()` and `verifyToken()` | A key retrieval, at most `fetchTimeout` (10 s) |
| `accessToken()` of the built-in token providers | The token acquisition |
| `LoopbackRedirectReceiver::waitForAuthorizationCode()` | The redirect, its timeout or `stop()` |
| `ToolTaskContext::requestInput()`, `waitForCancellation()` | The input, the cancellation or the timeout |
| `stop()` of every object below, `Runtime::shutdown()` | See [stop() and destruction](#stop-and-destruction) |

Do not make these calls on the thread that drives a `Runtime::manual()`: what they wait for runs
only when that thread polls. The same holds for `HttpClientRuntime::execute()` with
`streamResponse` on a thread of its runtime's I/O executor.

Inside a handler they are allowed with the default concurrent handlers on a runtime with threads.
With `kSerial`, a handler that waits for its own `sendRequestAsync()` callback waits for a callback
queued behind itself; wait for the future of `sendRequest()` instead.

## stop() and destruction

**General rule.** When `stop()` returns, nothing of that object starts any more, and nothing of it
is still running except calls on the stack of a thread that is itself inside a `stop()`. A
`stop()` called from inside the object's own work (a handler, a callback, task work) does not wait
for the call it is made from. Every `stop()` may be called on every thread and more than once, and
none throws `std::logic_error` for the calling thread [CM-N-065, CM-P-070, CM-P-701]. The
exceptions: `StdioServerRunner::stop()` does not wait for `run()` to return, and a
`Client::stop(timeout)` that returns `false` has left the call that was still running.

**Several stops.** For `Client`, `StreamableHttpServerRunner` and `HttpServerRuntime`, a second
`stop()` called from outside the object's work waits until the first has ended the run; the
destructor of the runner and of `HttpServerRuntime` waits the same way. A `stop()` called from
inside the object's work while another `stop()` is in progress returns at once; the other one
waits for the call it was made from [CM-P-113, CM-P-117, CM-P-121]. For the runner and
`HttpServerRuntime`, a second `stop()` made on a thread of their runtime, or inside that runtime's
`shutdown()` (in code the shutdown runs or in an object it destroys), returns once that runtime is
shut down: the first one then waits until the runtime's threads are joined, or for that
`shutdown()`. `isRunning()` of the runner and of `HttpServerRuntime` is false from the moment a
`stop()` begins; it does not tell that the stop has finished.

**Waiting for your code.** `stop()` waits for the handlers and callbacks that are running, without
a limit: a handler that ignores cancellation and blocks holds `stop()` for as long.
`Client::stop(timeout)` gives up after `timeout` and returns `false`; everything else has stopped
then, and the next `stop()` or the destructor waits for the rest [CM-P-111, CM-P-115, CM-P-119].

**Answering handler.** A `stop()` of the HTTP server, or dropping the last runner handle, from
inside the handler that is to answer a pending HTTP request ends that request only when
`HttpServerOptions::deferredRequestTimeout` (30 s by default, no limit when not positive) answers it
with `503`; `stop()` returns then. Stop from another thread, or set a shorter
`deferredRequestTimeout`.

**Requests the HTTP runner's stop finds.** When `stop()` of a `StreamableHttpServerRunner` begins
(also the HTTP half of a `CombinedServerRunner`), its servers take no request any more. A request
whose handler has not started, also one whose legacy `RequestHandler` returned a future that is
still pending, is answered at once with the error "Server is shutting down.", and a request that
arrives later is refused. A request whose handler is running is answered by that handler, and
`stop()` waits for it.

**On a shut-down runtime.** `stop()` of `HttpServerRuntime` and of the runner shuts open
connections down only when no other thread can still run them: the runtime has threads and the
stop is made outside them, or it is made inside a manual runtime's `poll()`. Otherwise - on an
adopted runtime, on a thread of the runtime, or outside a manual runtime's `poll()` - the stop
leaves a connection open: it stays with the context it runs on, where a handler still running may
still answer, and is closed at the latest when that context is destroyed. That is when the last
reference to the runtime goes, so for `Runtime::shared()` when the process exits, and on an
adopted runtime when you destroy your `io_context`. Work handed
to a connection that the shut-down runtime no longer runs (the continuation passed to an
`HttpResumeFunction`, a handler's answer) is destroyed unrun on the thread that calls
`shutdown()`; handed over later, on the thread that hands it over.
On an adopted runtime, work handed to a connection before the shutdown stays with your
`io_context`: it still runs it, and the request gets that answer, or destroys it with itself. Work
that waits there behind other work of the same connection goes with the context unrun, because the
connection goes on to it through the shut-down runtime's executor. On an adopted runtime that you
never shut down, work your `io_context` did not run goes with the context when you destroy it, and
with it the connection and the runtime it held.

| Object | When `stop()` returns | Destructor |
|---|---|---|
| `Client` | The transport and the session have stopped, every pending request has an error, pending `sendRequestAsync()` callbacks have run once, and the handlers and callbacks that were running have returned. Request handlers that had not started never run [GAP-P-712, CM-P-060] | `stop()`, also on a thread inside the client's own callback [CM-P-068] |
| `Server` | No handler or task work starts any more, tasks are cancelled, outbound requests have an error, subscriptions are closed, and the running handlers and task work have returned. A request whose handler is running is answered by that handler; the other pending requests get an error. A stopped server cannot start again [CM-P-123, CM-P-124, GAP-P-103] | `stop()`; dropping the last handle in a handler or task work is allowed |
| `StdioServerRunner` | The server's tasks are cancelled, its outbound requests have an error, and its running handlers have returned. On POSIX systems the read of `run()` is interrupted at once; `run()` then stops the server and returns. `stop()` does not wait for `run()` [GAP-P-404, GAP-P-412] | `stop()`, then a wait of at most 1 s for a `run()` on another thread; on the thread inside `run()` it returns at once [GAP-P-413]; move assignment shuts the replaced runner down the same way first [GAP-P-415] |
| `StreamableHttpServerRunner` | The run has ended: no connection is accepted, the servers' tasks are cancelled, their outbound requests have an error, and their handlers and task work have returned. A session id of this run gets `404` after a restart [GAP-P-501, GAP-P-512, GAP-P-513, GAP-P-506, GAP-N-502] | `stop()` |
| `HttpServerRuntime` | No connection is accepted, idle connections are closed (on a shut-down runtime only where the paragraph above says), and the running request handlers have returned [GAP-P-309, GAP-P-312, GAP-P-319, GAP-P-320] | `stop()`; move assignment stops the replaced server first [GAP-P-311] |
| `CombinedServerRunner` | The stdio half and then the HTTP half have stopped [GAP-P-405, GAP-P-011, GAP-P-012] | Stops both halves; waits at most 1.5 s for a `start()` on another thread |
| Streamable HTTP client transport | No call of its inbound handler or its hooks is running or will start. The session `DELETE` waits at most `sessionTerminationTimeout` (2 s); on `Runtime::manual()` no `DELETE` is sent [CM-P-104, GAP-P-206, GAP-P-210, GAP-P-211] | `stop()` |
| Stdio client transport | The child has been shut down. On POSIX systems `stop()` does not wait for the end of the child's output, nor for a send to a child that stopped reading [GAP-P-001, GAP-P-005] | `stop()` |

**Exactly once.** Every request ends exactly once: with its response, or with an error response
for a timeout, a failed send, a stop, the shutdown of its runtime or a destruction. After `stop()`
every future obtained before it is ready [CM-P-033, CM-P-701]. A `Responder` that answers twice is
refused [CM-N-036], and a request sent after `stop()` writes nothing and holds the stop error
[CM-N-034].

## Cancellation

- **Timeouts.** When a request's timeout expires, its future gets the error response `-32603`
  "Request timed out.", and `notifications/cancelled` is sent separately: it never waits behind the
  request it cancels [CM-P-032, CM-P-100, GAP-P-201, GAP-P-202]. No cancel is sent with
  `cancelOnTimeout = false`, nor for `initialize`. For a task-augmented request whose
  `CreateTaskResult` arrives after the timeout, the SDK sends `tasks/cancel` instead. A response
  that arrives after the timeout reaches nobody [CM-N-037, CM-N-106].
- **`notifications/cancelled` from the peer.** The SDK does not interrupt a running handler, and
  the handler's answer is still sent. The notification ends the `subscriptions/listen` stream it
  names, stops progress notifications for the request, and reaches a handler registered for
  `notifications/cancelled` [GAP-P-801].
- **Tasks.** `tasks/cancel` marks the task cancelled and wakes `ToolTaskContext::requestInput()`
  (which returns `std::nullopt`), `waitForCancellation()` and the `onCancel()` callbacks. A late
  result of the work is dropped. `Server::stop()` cancels every task before it waits for the work
  [GAP-P-408, GAP-P-512, CM-P-123].
- **Auth helpers.** Destroying a built-in token provider (`OAuthClientCredentialsProvider`,
  `EnterpriseManagedAuthorizationProvider`) ends the token and discovery requests it has in flight,
  and destroying a `JwksCache` ends its key retrieval; neither needs a free thread of the runtime
  for that [GAP-P-956]. A custom `httpFetcher`, `dnsResolver` or `tokenHttpExecutor` is not
  interrupted; its own deadline applies. `CachingAccessTokenProvider::stop()` releases the callers
  that wait for its acquisition.

## Process exit

- `Runtime::shared()` never returns an empty pointer, also while the process exits; the shared
  runtime is never destroyed. An exit handler (`std::atexit`), registered by the first
  `Runtime::create()` or `Runtime::shared()` of the process, shuts it down, and a process that
  exits with work pending on it ends normally [CM-P-009]. Afterwards `shared()` returns that
  runtime, shut down, and what needs it from then on fails at once instead of waiting: work
  posted to it is destroyed without running and its completion reports the drop [CM-N-012],
  requests are answered with an error, `HttpServerRuntime::start()` (and so the `start()` of a
  runner on it) and `HttpClientRuntime::execute()` of a response that may stay open
  (`streamResponse`) throw `std::runtime_error`, and `asyncExecute()` completes with that failure.
  A runtime that `shutdown()` ended behaves the same way.
- A shutdown ends every outbound request of a router, client or server on the runtime, with or
  without a timeout, with the error "Runtime shut down before response was received.". Its future
  is ready when `shutdown()` returns, also when another thread's `shutdown()` ended it, so a
  handler that waits for the future, or for a typed call of a client, is not held. The shutdown
  does not run the request's response callback: it queues it, and the callback runs once, at the
  latest in the `stop()` or the destructor of the router or client - on the thread that calls
  `shutdown()` only when the shutdown lets go of the last reference to that router or client (see
  below). A handler that waits for the callback holds a shutdown that joins its thread for as long
  as it waits. Any other call in flight is not ended by the shutdown: its timeout timer no longer
  runs. The one exception is `HttpClientRuntime::execute()` of a response that may stay open,
  which throws `std::runtime_error`. The completion of an `asyncExecute()` in flight gets the drop
  only when the runtime is destroyed, so never on the shared runtime.
- When the exit handler shuts the shared runtime down, an application thread that waits for the
  future of such a request resumes while the process exits, after the static objects constructed
  after the first runtime have been destroyed; one blocked in another call stays blocked until the
  process ends. Stop your clients and servers, and join the threads that wait for their requests,
  before `main` returns.
- The thread that calls `shutdown()` runs none of your handlers or callbacks by itself, but it
  destroys the objects of yours whose last reference the shutdown lets go of: functions posted to
  the runtime that never ran, copies of the response callbacks of the requests it ends, and the
  continuations and answers of deferred HTTP requests still queued for a connection (a
  continuation of the runner holds its servers; on an adopted runtime the shutdown leaves these to
  your `io_context`). A router, client or server whose last reference goes there is stopped on
  that thread, and its stop runs there the response callbacks queued on it, those of the requests
  the shutdown ended included: keep a reference to it past the shutdown, or stop it first, to keep
  its callbacks off that thread. The destructors of these objects must not wait for the runtime:
  not for work on it, for its threads, nor for a `shutdown()` on another thread, which waits until
  this one has ended the requests. Neither they nor other code that runs inside the shutdown may
  call that runtime's `shutdown()` while one of the runtime's own threads may be inside
  `shutdown()` too: called on a thread that is not one of the runtime's, that call joins the
  runtime's threads, and that one waits for this one. The `stop()` that ends the run of an
  `HttpServerRuntime` or runner on a shut-down runtime makes that call: stop them before the
  shutdown, or keep a reference to them past it. A server that the runner stops for a session it
  closed is neither stopped nor destroyed there when the requests the shutdown ends were that
  server's last work: its stop finishes on the next thread that stops it or waits for its work,
  at the latest in the runner's `stop()` or destructor.
- `exit()` called from a handler thread ends the process normally [CM-P-010].
- Stop your clients, servers and runners before `main` returns, and before you shut down a
  runtime they use. A runtime that shuts down joins a thread that is inside one of your handlers
  only when that handler returns.
- A schema compile that starts during exit, once the schema library is being torn down, is refused
  with "Schema compilation is unavailable while the process exits."; validation against schemas
  compiled before keeps working [GAP-P-806].

## Known limits

- **The ordered callback queue has no bound.** Notification handlers, progress callbacks and
  response callbacks of a client, server or router wait in one queue per object. A peer that
  floods notifications while a callback blocks grows that queue, and memory, without a limit.
- **Notification handlers of the HTTP server** for one session may run at the same time and in
  another order than they arrived.
- **Windows, stdio server.** A read of stdin cannot be interrupted. After `stop()`, `run()` returns
  when the next line or the end of the input arrives; `~StdioServerRunner` stops waiting for it
  after 1 s.
- **Windows, stdio client.** A read or write in progress ends only when the child ends.
- **Windows paths without a test run.** These have not run on Windows: the lookup threads, the
  exit-time schema guard (which on Windows does not wait for compiles in progress), and the
  regression tests that start a child process (the stdio stop and exit-time cases skip there).
- **Schema validator.** It analyses every schema before it compiles it and refuses, with a
  diagnostic, what it cannot evaluate within bounded recursion and the reference forms whose
  resolution it does not reproduce. `include/mcp/schema/validator.hpp` describes each refusal; the
  bounds are:

| Bound | Value |
|---|---|
| Size of a schema with its referenced documents (`maxSchemaBytes`) | 1 MiB |
| Nesting of a schema document | 128 |
| Subschemas (`maxSubschemas`), references (`maxRefCount`) | 4096, 1024 |
| Nesting of external references (`maxRefDepth`), external reference cycles (`maxRefCycles`) | 64, 4 |
| Subschema applications nested by references, during compile and evaluation (`maxSchemaDepth`) | 192 |
| Nesting of a validated instance | 1024 |
| `pattern` and `patternProperties` | 2048 bytes, groups nested 32 deep |
| Values compared by `const`, `enum` and `uniqueItems` | nested 8 deep |

Refused as well:

- a reference cycle that applies subschemas to the same instance location;
- a `$schema` below a document root that is not the document's dialect identifier, and a
  referenced document of another dialect;
- a URI that identifies more than one schema (duplicate `$id`, `$anchor`, `$dynamicAnchor`);
- in drafts 4, 6 and 7, identifiers with a JSON pointer fragment, with a fragment of another
  document, or in the content of an unknown keyword;
- member names with a percent-encoded octet in a schema whose references use JSON pointer
  fragments;
- keywords whose value has another JSON type than the evaluator reads, and external references
  with a query component.

Bounded only by the message size: `uniqueItems` on a large array costs time quadratic in its
length, and a backtracking `pattern` on a long string can take seconds.
