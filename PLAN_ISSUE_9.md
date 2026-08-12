# Resolution Plan: Issue #9 — HTTP Server Thread Exhaustion

> **Reviewed and corrected after pre-implementation review.**
>
> **Original issue:** `HttpServerRuntime` creates one `std::thread` per accepted TCP connection,
> with no bound other than `maxConcurrentInFlightRequests` (default 1024). A client can hold
> those workers in blocking I/O until the 30-second timeout, and on constrained systems a
> thread-creation failure terminates the entire server.

---

## Core Design

Convert `HttpServerRuntime` from a **synchronous thread-per-connection** model to a
**fully asynchronous** model using `asio::io_context` + `std::vector<std::thread>`,
following the well-established [Boost.Beast advanced server pattern](https://www.boost.org/doc/libs/master/libs/beast/example/advanced/server/advanced_server.cpp).

```
┌──────────────────────────────────────────────────┐
│                HttpServerRuntime::Impl            │
│                                                    │
│  asio::io_context ioContext_ {concurrencyHint};    │
│  ┌──────────────────────────────────────────┐     │
│  │  Accept Loop (async_accept on strand)     │     │
│  │  - single async chain                     │     │
│  │  - each connection gets its own strand    │     │
│  └──────────────────┬───────────────────────┘     │
│                     │                              │
│  Session: async_read → dispatch → async_write      │
│  (all I/O on strand, N/A blocking per connection)  │
│                                                     │
│  Worker threads:                                     │
│    serverThread_ → ioContext_.run()                 │
│    workers_[0..N] → ioContext_.run()                │
└──────────────────────────────────────────────────┘
```

### What changes

| Aspect | Before (thread-per-connect) | After (async pool) |
|--------|----------------------------|-------------------|
| **Accept** | `acceptor.accept(socket)` — blocks server thread | `acceptor.async_accept(...)` — never blocks |
| **Per-connection** | `std::thread worker(...)` — 1 OS thread | `auto session = std::make_shared<Session>(...)` — heap object |
| **I/O** | `beast_http::read(stream, ...)` — blocking | `http::async_read(stream, ...)` — non-blocking |
| **Thread pool** | 1 accept thread + N connection threads | `concurrencyHint` fixed at startup: `[1, 256]` |
| **Admission limit** | `maxConcurrentInFlightRequests` (1024) | `maxConnections` (separate, default 512) |
| **Strand** | Implicit (each thread owns its socket) | `asio::make_strand(ioc)` — explicit, per session |
| **Shutdown** | Join all thread handles | `io_context.stop()` — all threads return from `run()` |
| **Error handling** | Connection error stops server (bug) | Connection error kills session only, accept continues |

### What does NOT change

- **Public API** — `HttpServerRuntime` header is untouched
- **`HttpRequestHandler`** — still synchronous; runs on the session's strand
- **Timeout/deadline behavior** — same `connectionIoTimeout` per operation
- **`dispatch()`** — unchanged (sync dispatch, called from async read handler)
- **`StreamableHttpServer`** — unchanged (it doesn't use TCP directly in tests)
- **Existing tests** — all 17 pass with zero source changes

---

## Field Additions

### 1. `maxConnections` in `RuntimeLimits`

**File:** `include/mcp/security/runtime_limits.hpp`

```cpp
inline constexpr std::size_t kDefaultMaxConnections = 512U;

struct RuntimeLimits
{
  // ... existing fields ...
  std::size_t maxConnections = kDefaultMaxConnections;  // NEW
};
```

Separates **connection admission** (raw TCP sockets before HTTP handshake) from
**request concurrency** (active MCP in-flight requests). Independently tunable.

### 2. `workerThreadCount` in `HttpServerOptions`

**File:** `include/mcp/transport/http/http_server_options.hpp`

```cpp
struct HttpServerOptions
{
  // ... existing fields ...
  std::size_t workerThreadCount = 0U;  // NEW
};
```

If `0` (default), uses `std::thread::hardware_concurrency()`. Bounded to `[1, 256]`
at startup. Users set this to pin resource usage.

---

## Core Implementation

### 3. Rewrite `Impl::run()` — Async Accept Loop

**File:** `src/transport/http/runtime.cpp`

Remove the blocking `while (!stopRequested_) { acceptor.accept(...); }` loop.
Replace with a single-shot async accept chain:

```cpp
// Inside run(), after binding the acceptor:

startupPromise.set_value(localPort_.load());
startupSignaled = true;

doAccept();

// The server thread runs the io_context event loop.
// Worker threads also call ioContext_->run().
ioContext_->run();
```

```cpp
auto doAccept() -> void
{
  acceptor_.async_accept(
    asio::make_strand(*ioContext_),              // <-- each connection on its own strand
    [this](beast::error_code ec, tcp::socket socket)
    {
      if (ec == asio::error::operation_aborted)
      {
        // acceptor.close() was called during stop — stop accepting.
        return;
      }
      if (ec)
      {
        // Transient error (e.g. socket limit reached on accept).
        // Retry the accept chain.
        doAccept();
        return;
      }

      // --- Connection admission check ---
      if (activeConnectionCount_.load() >= options_.limits.maxConnections)
      {
        closeSocket(socket);
        doAccept();
        return;
      }

      activeConnectionCount_.fetch_add(1);

      // Launch a session — the session self-destructs on completion
      // and decrements the count.
      if (options_.tls.has_value())
      {
        launchTlsSession(std::move(socket));
      }
      else
      {
        launchPlainSession(std::move(socket));
      }

      doAccept();  // Accept the next connection
    });
}
```

**Key properties:**
- Accept never blocks any thread
- Connection admission is an O(1) atomic load
- Transient errors retry; `operation_aborted` stops the chain
- Uses `maxConnections` (new field), not `maxConcurrentInFlightRequests`

---

### 4. Implement Async Session Classes

#### Plain Session

```cpp
class PlainSession : public std::enable_shared_from_this<PlainSession>
{
  beast::tcp_stream stream_;
  beast::flat_buffer buffer_;
  HttpServerOptions options_;
  std::function<void()> onDone_;   // decrements activeConnectionCount_
  HttpRequestHandler requestHandler_;

public:
  PlainSession(tcp::socket socket,
               HttpServerOptions options,
               std::function<void()> onDone,
               HttpRequestHandler handler)
    : stream_(std::move(socket))
    , options_(std::move(options))
    , onDone_(std::move(onDone))
    , requestHandler_(std::move(handler))
  {
  }

  auto start() -> void
  {
    // We are already on the strand (accepted via make_strand).
    doRead();
  }

  auto doRead() -> void
  {
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    http::async_read(
      stream_, buffer_, request_,
      beast::bind_front_handler(&PlainSession::onRead, shared_from_this()));
  }

  auto onRead(beast::error_code ec, std::size_t) -> void
  {
    if (ec)
    {
      // EOF or timeout — session ends.
      finish();
      return;
    }

    // Synchronous dispatch (runs on strand — blocks only this connection).
    const auto response = dispatch(request_.get());
    doWrite(response);
  }

  auto doWrite(const http::response<http::string_body>& response) -> void
  {
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    http::async_write(
      stream_, response,
      beast::bind_front_handler(&PlainSession::onWrite, shared_from_this()));
  }

  auto onWrite(beast::error_code ec, std::size_t) -> void
  {
    // Shutdown the TCP connection.
    beast::error_code shutdownEc;
    stream_.socket().shutdown(tcp::socket::shutdown_both, shutdownEc);
    finish();
  }

  auto finish() noexcept -> void
  {
    if (onDone_)
      onDone_();  // decrement activeConnectionCount_
    // shared_from_this drops — session self-destructs
  }
};
```

#### TLS Session

Same pattern, with an async handshake step:

```cpp
class TlsSession : public std::enable_shared_from_this<TlsSession>
{
  ssl::stream<beast::tcp_stream> stream_;
  // ... same as PlainSession ...

  auto start() -> void
  {
    doHandshake();
  }

  auto doHandshake() -> void
  {
    applyConnectionTimeout(stream_, options_.connectionIoTimeout);
    stream_.async_handshake(
      ssl::stream_base::server,
      beast::bind_front_handler(&TlsSession::onHandshake, shared_from_this()));
  }

  auto onHandshake(beast::error_code ec) -> void
  {
    if (ec)
    {
      finish();
      return;
    }
    doRead();  // proceed to read request
  }

  // ... doRead, onRead, doWrite, onWrite, finish same as PlainSession ...
  // TLS variant uses stream_.shutdown() in finish()
};
```

**Lifetime model:** `shared_from_this()` keeps the session alive while any async
operation is in-flight. When `finish()` is called, `onDone_` fires (decrements
`activeConnectionCount_`), and the last captured `shared_ptr` drops, destroying
the session.

**Strand safety:**
- Session object is created in the accept handler which runs on the strand
- All async completion handlers capture `shared_from_this()` and execute on the same strand
- No mutexes needed for session state

---

### 5. Remove Old Threading Infrastructure

**Remove from `Impl`:**

| To remove | Reason |
|-----------|--------|
| `struct ConnectionWorker` | Replaced by session `shared_ptr`s |
| `std::vector<ConnectionWorker> connectionWorkers_` | Workers are now fix-size threads in `workers_` |
| `joinCompletedConnectionThreads()` | Sessions self-destruct; no zombie threads to reap |
| `joinConnectionThreads()` | Replaced by `io_context_.stop()` + thread joins |
| `launchPlainConnection()` | Replaced by `PlainSession::start()` |
| `launchTlsConnection()` | Replaced by `TlsSession::start()` |
| `ActiveConnection`, `ActiveConnectionCloseGuard` | Strand serializes session I/O; no RAII guard needed |

---

### 6. Rewrite `stop()` for Clean Async Shutdown

```cpp
auto stop() noexcept -> void
{
  const std::scoped_lock lock(lifecycleMutex_);
  if (!running_.load() && !serverThread_.joinable())
    return;

  stopRequested_.store(true);

  // Step 1: Close acceptor — cancels pending async_accept
  beast::error_code ec;
  if (acceptor_.is_open())
    acceptor_.close(ec);

  // Step 2: Signal io_context to stop — all pending async ops
  // complete with operation_aborted, all run() calls return
  ioContext_->stop();

  // Step 3: Join worker threads
  for (auto& w : workers_)
    if (w.joinable()) w.join();

  // Step 4: Join the server thread
  if (serverThread_.joinable())
    serverThread_.join();

  running_.store(false);
}
```

**Shutdown sequence:**
1. `acceptor.close()` fires the pending `async_accept` with `operation_aborted` — no more connections
2. `io_context.stop()` causes all session read/write handlers to fire with `operation_aborted` — sessions self-destruct
3. All `io_context.run()` calls return — worker threads join
4. Server thread joins — clean shutdown

---

### 7. Simplify `wakeAcceptLoop()`

The current `wakeAcceptLoop()` connects to `localhost:{port}` to unblock the
synchronous `accept()`. With async accept:

```cpp
auto wakeAcceptLoop() const noexcept -> void
{
  if (acceptor_.is_open())
  {
    beast::error_code ec;
    acceptor_.cancel(ec);  // Causes pending async_accept to retry
  }
}
```

In practice, `wakeAcceptLoop()` is only needed when the server must be woken to
check `stopRequested_`. Since the async accept chain checks `stopRequested_`
on every iteration anyway, the wake call is nearly redundant. It is kept for
defensive compatibility but simplified to `acceptor.cancel()`.

---

### 8. Error Handling Fix (Documented Side-Effect)

**Bug in current code:**
```cpp
// Current code — a single connection error stops the server.
catch (...)
{
  reportCurrentException(options_.errorReporter, ...);
  stopRequested_.store(true);  // Stops accept loop!
  wakeAcceptLoop();
}
```

**Fixed in async version:**
- If a session's async handler catches or receives an error, `finish()` is called
- The session self-destructs, `activeConnectionCount_` decrements
- The accept loop continues independently
- The server is never stopped by a per-connection error

This is an automatic fix that falls out of the async design, not a separate change.

---

## Build & Platform

### New `Impl` fields

```cpp
std::shared_ptr<asio::io_context> ioContext_;
std::vector<std::thread> workers_;
std::atomic<std::size_t> activeConnectionCount_{0};
std::optional<tcp::acceptor> acceptor_;  // constructed after ioContext_
```

### Includes to add

- `<boost/asio/strand.hpp>` (likely already transitively included)
- `<boost/asio/error.hpp>` for `error::operation_aborted`

### No new vcpkg dependencies

All types are already in the Boost.Asio/Beast dependencies.

---

## Verification Plan

### Test Coverage Gap

**All 17 existing HTTP server tests call `StreamableHttpServer::handleRequest()`
in-process — they never create TCP sockets. They exercise request/response logic
at the application layer, not the transport layer.**

This means: the existing tests provide **zero coverage** of the threading changes.
All correctness verification must come from **new tests**.

### New Tests to Add

All in `tests/transport_http_server_test.cpp` or a new companion file:

| Test | What it verifies |
|------|-----------------|
| **Max connections enforced** | Create `maxConnections + 1` parallel TCP connections; the last one should be rejected (closed by server) |
| **Connection error does not stop server** | Open a socket, send partial data, force a timeout; server must continue accepting |
| **Graceful shutdown under load** | Open 200 connections, send requests; call `stop()` — verify no crash, all connections close cleanly |
| **Thread pool size** | Start server with `workerThreadCount = N`, check that `N` worker threads are active |
| **Concurrent request handling** | Open N connections, send requests concurrently; all N must complete (verify strand correctness) |
| **TLS (if enabled)** | Repeat concurrent tests with TLS enabled |

### Existing Test Baseline

Run all 17 existing tests before and after — they must pass with **zero source changes
and zero behavioral changes**.

---

## Effort Estimate

| Phase | Activity | Est. time |
|-------|----------|-----------|
| **1** | Add `maxConnections` + `workerThreadCount` fields | 15 min |
| **2** | Rewrite `run()` with async accept + thread pool | 2 h |
| **3** | Implement `PlainSession` and `TlsSession` | 2 h |
| **4** | Remove old threading infra, rewrite `stop()` | 1 h |
| **5** | Build, lint, run existing tests | 30 min |
| **6** | Write new TCP-level tests | 1.5 h |
| **7** | Full ctest + clang-tidy + clang-format | 30 min |
| | **Total** | **~7.5 h** |

## Revision History

| Date | Version | Changes |
|------|---------|---------|
| 2026-07-25 | v2 | Corrected after pre-implementation review: replaced `boost::asio::thread_pool` with `std::vector<std::thread>`, added explicit strand requirement, documented error handling fix, clarified test coverage gap, detailed `wakeAcceptLoop` and `stop()` sequences |
