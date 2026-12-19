# Migrating from 0.2.5 to 0.3

This note lists what an application written against 0.2.5 has to check. The threading model
itself is described in [Concurrency and Lifetime](concurrency.md); the full list of changes is in
the [changelog](../CHANGELOG.md).

## Request handlers run side by side, on stdio too

In 0.2.5 a stdio server handled one request at a time: the thread that read stdin waited for each
answer. Now the handlers of a client and of a server run side by side on every transport, on the
handler threads of the runtime, and each answer is sent when its handler is done. Answers may
therefore leave in another order than the requests came.

Check handlers that share state without a lock, and handlers that keep state in thread-local
variables: two requests may be handled at the same time, and one request's handler runs on any
handler thread.

To get the old behaviour, one handler at a time in arrival order, set
`jsonrpc::HandlerConcurrency::kSerial`:

```cpp
mcp::server::ServerConfiguration configuration;
configuration.sessionOptions.handlerConcurrency = mcp::jsonrpc::HandlerConcurrency::kSerial;
auto server = mcp::Server::create(std::move(configuration));
```

For a `Client` set `SessionOptions::handlerConcurrency`, for a `Router`
`RouterOptions::handlerConcurrency`. A serial handler that blocks holds back the notifications and
callbacks behind it.

A handler may now wait for the answer to a request it sends to the peer, also over stdio; in 0.2.5
that deadlocked there. Give such a request a timeout.

## Threads and thread pools

The SDK runs on a `mcp::runtime::Runtime` and creates no thread pool of its own. The 0.2.5 options
that injected thread pools still compile, are ignored, and warn as deprecated. Replace them with a
runtime:

| Deprecated (ignored) | Use instead |
|---|---|
| `RouterOptions::completionPool`, `RouterOptions::timeoutPool`, `Router::applySharedPools()` | `RouterOptions::runtime` |
| `StreamableHttpServerRunnerOptions::sharedCompletionPool`, `sharedTimeoutPool` | `StreamableHttpServerRunnerOptions::runtime` |
| `Server::applySharedThreadPools()` | `ServerConfiguration::runtime` |

They will be removed in a later minor version. `Server::applySharedThreadPools()` still throws
`std::invalid_argument` when exactly one of its two pools is set.

`HttpServerOptions::workerThreadCount` no longer sizes a thread pool of the server. When it is
greater than zero and no runtime is given, a `StreamableHttpServerRunner` creates a private runtime
with that many I/O threads; its default 0 now means the process default runtime
(`Runtime::shared()`, two I/O threads), not `std::thread::hardware_concurrency()` threads.

## Removed: `StdioServerRunner::startAsync()`

`startAsync()` returned a `std::thread` that ran the runner. Run `run()` on a thread of your own
instead; `stop()` makes it return:

```cpp
mcp::server::StdioServerRunner runner(makeServer);
std::thread stdioThread([&runner] { runner.run(); });
// ...
runner.stop();
stdioThread.join();
```

On POSIX systems `stop()` interrupts the read of stdin at once. On Windows a read of stdin cannot be
interrupted: `run()` returns when the next line or the end of the input arrives.

## Stopping

- `stop()` of a client, a server, a runner and `HttpServerRuntime` may be called on every thread,
  also from inside their own handlers and callbacks. It does not wait for the call it is made from.
- When `stop()` returns, no handler or callback of that object starts any more, and those that ran
  have returned, except the call it is made from. It waits for running handlers without a limit;
  `Client::stop(timeout)` takes a limit.
- The HTTP server's `stop()` waits for a handler that answers its request later, also when the
  request waited for its token verification first. A `stop()`, or dropping the last runner handle,
  inside the handler that is to answer a request returns only when
  `HttpServerOptions::deferredRequestTimeout` (30 s by default) has answered that request with
  `503`. Stop from another thread, or set a shorter `deferredRequestTimeout`.
- A second `stop()` of the HTTP runner or of `HttpServerRuntime`, and its destructor, called from
  outside its work wait until the first `stop()` has ended the run. A `stop()` called from inside
  its work (a handler, task work, a callback) while another `stop()` is in progress returns at
  once. `isRunning()` is false from the moment a `stop()` begins, also while that `stop()` still
  runs.
- When the HTTP runner's `stop()` begins, a request whose handler has not started, also one whose
  legacy `RequestHandler` returned a future that is still pending, is answered at once with the
  error "Server is shutting down.", and a request that arrives later is refused. A running handler
  is waited for.
- After a runner restart, a session id of the earlier run gets `404`. A request for a session that
  is being closed gets `404`. Over HTTP, a legacy handler whose future never becomes ready is
  answered `503` after `deferredRequestTimeout` while the runner runs.
- A closed or evicted session's `Server` is stopped without a wait on the thread that closed it.

## Authorization helpers

- The HTTP server verifies a bearer token on the handler thread that handles the request, not on an
  I/O thread. A verifier that blocks therefore blocks a handler thread. Use the built-in JWT
  verifier, an `OAuthAsyncTokenVerifier` or `tokenVerificationExecutor` to keep it free.
- `OAuthAsyncTokenVerifier::verifyTokenAsync()` and `requiredScopesResolver` are called with no lock
  of the server held and may call back into it.
- `LoopbackRedirectReceiver::stop()` ends a wait in `waitForAuthorizationCode()` with a
  network-failure error, a second concurrent waiter is refused, and destroying the receiver stops
  it. `LoopbackReceiverOptions::runtime` names the runtime its server runs on.
- The auth helpers that are new since 0.2.5 run on the runtime as well. `JwksCache` has no thread:
  a key retrieval runs on `refreshExecutor`, on the thread inside `resolve()`, or for
  `resolveAsync()` on the blocking executor of `JwksCacheOptions::runtime`; `fetchTimeout` (10 s)
  bounds each retrieval and each wait for one. `CachingAccessTokenProvider` has `stop()`, which
  releases the callers waiting for an acquisition, and a constructor that bounds that wait
  (`acquisitionWaitTimeout`). The host name lookups of authorization and discovery requests run on
  four lookup threads of the shared runtime, or on the calling thread when all four are busy.

## Schema validation

The validator now refuses, with a diagnostic, schemas it cannot evaluate within bounded recursion.
A schema that 0.2.5 accepted may be refused when it has:

- member names with a percent-encoded octet beside references with JSON pointer fragments;
- identifiers with a JSON pointer fragment, or identifiers and anchors used twice;
- referenced documents of another JSON Schema dialect, or a `$schema` below a document root that is
  not spelled exactly as the document's dialect;
- `pattern` or `patternProperties` longer than 2048 bytes or with groups nested deeper than 32;
- `const`, `enum` or `uniqueItems` values nested deeper than 8;
- recursion through references deeper than 192 subschema applications.

Values in the JSON-typed fields of the pinned MCP schemas (`JSONValue`, `JSONObject`, `JSONArray`)
may hold `null` and fractional numbers. The bounds are listed in
[Concurrency and Lifetime](concurrency.md#known-limits).
