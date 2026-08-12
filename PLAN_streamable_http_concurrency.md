# Plan: Concurrent POST Execution in `StreamableHttpClient`

**Issue**: [#8](https://github.com/itcv-GmbH/cpp-mcp-sdk/issues/8) —
`StreamableHttpClient::send()` holds the implementation mutex while building,
executing, and parsing the initial HTTP POST for normal JSON responses.
`executeRequestSerialized()` also protects every `RequestExecutor` call with a
second mutex. Consequently, two independent tool calls sent through one
initialized HTTP client cannot have their POST requests in flight at the same
time.

---

## Root Cause

Two independent mutexes serialize all HTTP execution:

1. **`Impl::mutex`** (guards `legacyState`, `listenState`) — held across the
   entire POST lifecycle for JSON responses and notifications. Two `send()`
   calls cannot overlap at all for those paths.

2. **`Impl::requestExecutorMutex`** — serializes every `RequestExecutor` call
   unconditionally, preventing concurrent HTTP calls regardless of response
   path.

The SSE and listen paths already unlock `Impl::mutex` before the executor call.
The JSON and notification paths do not.

---

## Phase 1 — Narrow `Impl::mutex` in `send()` for All Paths

**Goal**: Follow the existing SSE pattern — build request under `mutex`,
release before executor, re-acquire for response processing.

**Rationale**: `SharedHeaderState` is already internally thread-safe
(`replayToRequestHeaders`, `captureFromInitializeResponse`, `clear` each have
their own internal mutex). `legacyState` is not touched by the non-legacy path.
`listenState` access (`.reset()`) must remain under `mutex` — covered by
re-acquisition.

### Before

```cpp
auto send(const jsonrpc::Message &message) -> StreamableHttpSendResult
{
    std::unique_lock lock(mutex);                       // (1) lock

    if (legacyState.has_value())
        return sendLegacy(message);                     // stays legacy

    const ServerResponse response =
        executeRequestSerialized(makePostRequest(message));  // (2) executor under lock

    // ... response processing ...
    if (contentType == ResponseContentType::kJson) {
        return result;                                  // (3) lock still held
    }

    lock.unlock();                                      // only SSE path unlocks
    // ... SSE parsing ...
}
```

### After

```cpp
auto send(const jsonrpc::Message &message) -> StreamableHttpSendResult
{
    std::unique_lock lock(mutex);

    if (legacyState.has_value())
        return sendLegacy(message);                     // stays serial

    const ServerRequest request = makePostRequest(message);  // build under lock
    lock.unlock();                                      // (1) release before executor

    const ServerResponse response =
        executeRequestSerialized(request);              // (2) executor runs without outer mutex

    lock.lock();                                        // (3) re-acquire for response processing

    // ... same response processing as current code ...
    // JSON path: lock stays held briefly during parse, then returns
    // SSE path:  lock.unlock() before SSE parse (double-unlock is safe;
    //            std::unique_lock tracks ownership and allows successive
    //            lock/unlock cycles)                      (4) release for SSE
}
```

### Key invariants preserved

| Operation | Protection | Safe? |
|---|---|---|
| `captureSessionFromInitializeResponse()` | `SharedHeaderState` internal mutex | Yes |
| `options.headerState->clear()` | `SharedHeaderState` internal mutex | Yes |
| `listenState.reset()` | Under re-acquired `mutex` | Yes |
| `shouldAttemptLegacyFallback()` + `beginLegacyFallback()` + `sendLegacy()` | Legacy only during initialize (single thread) | Yes (kept serial) |
| Response body parsing (JSON / SSE) | No shared state touched | Yes (lock not needed) |

### Files affected

- `src/transport/http/client.cpp` — refactor `Impl::send()`

---

## Phase 2 — Make Executor Serialization Configurable

**Goal**: Allow truly concurrent executor calls by making `requestExecutorMutex`
optional, without breaking existing callers.

### New option

Add to `include/mcp/transport/http/streamable_http_client_options.hpp`:

```cpp
/// When true (default), all RequestExecutor calls are serialized via an
/// internal mutex. When false, multiple send()/listen() calls may invoke
/// the executor concurrently. Disable only if the executor is reentrant
/// and does not share mutable state across invocations.
bool serializeExecutorCalls = true;
```

### Modified dispatch

In `src/transport/http/client.cpp`, replace:

```cpp
auto executeRequestSerialized(const ServerRequest &request) const -> ServerResponse
{
    const std::scoped_lock lock(requestExecutorMutex);
    return requestExecutor(request);
}
```

With:

```cpp
auto executeRequestSerialized(const ServerRequest &request) const -> ServerResponse
{
    if (options.serializeExecutorCalls)
    {
        const std::scoped_lock lock(requestExecutorMutex);
        return requestExecutor(request);
    }
    return requestExecutor(request);
}
```

### Design rationale

**Backward compatibility by default**. Existing users who constructed
`StreamableHttpClient` with an in-process server that isn't reentrant
(`LocalHttpServerFixture`, `StreamableHttpServer::handleRequest`) are not
affected until they opt in.

**Safe to disable because**:

- The `RequestExecutor` receives a self-contained `ServerRequest` and returns
  a `ServerResponse`. No shared mutable state is threaded through the
  executor call.
- `SharedHeaderState` mutations are already serialized by their own internal
  mutex, not by `requestExecutorMutex`.
- The only thing `requestExecutorMutex` serializes is the raw invocation
  count of the executor — which `serializeExecutorCalls = false` explicitly
  accepts the risk of.

### Files affected

- `include/mcp/transport/http/streamable_http_client_options.hpp` — new option
- `src/transport/http/client.cpp` — conditional lock in `executeRequestSerialized()`

---

## Phase 3 — Add Concurrency Tests

New test cases in `tests/transport_http_client_test.cpp`.

### Test 3a — JSON POST overlap with executor gates

```
[transport][http][client][thread-safe]
```

Uses `std::promise`/`std::future` gates inside the mock executor. The client
is constructed with `serializeExecutorCalls = false` so that both threads can
be inside the executor simultaneously:

1. Thread A calls `send()` — executor signals Thread A gate, waits on
   Thread B gate.
2. Thread B calls `send()` — executor signals Thread B gate (Thread A is
   woken).
3. Both threads exit their executors and receive valid JSON responses.
4. Assert that executor invocations overlapped in time.

**Why `serializeExecutorCalls = false` is required**: With the default `true`,
Thread A would hold `requestExecutorMutex` while blocked inside the executor,
preventing Thread B from ever reaching the executor to signal.

### Test 3b — Notification POST overlap with executor gates

```
[transport][http][client][thread-safe]
```

Same gated-executor pattern as 3a (requires `serializeExecutorCalls = false`),
but uses notification messages (HTTP 202 response). Asserts both 202 responses
received and both executor calls overlapped.

### Test 3c — Wall-clock latency reduction

```
[transport][http][client][thread-safe]
```

- Mock executor with a 500ms synthetic delay.
- Run a sequential baseline: Thread A calls `send()`, waits for response, then
  Thread B calls `send()`. Record elapsed time as `tSequential`.
- Run the concurrent variant: both threads call `send()` simultaneously with
  `serializeExecutorCalls = false`. Record elapsed time as `tConcurrent`.
- Assert `tConcurrent < 0.75 * tSequential` (concurrent is at least 25%
  faster than sequential).

This avoids absolute ms thresholds that flake on CI. For 2 × 500ms executor
delays, sequential takes ~1000ms+ overhead, concurrent takes ~500ms+ overhead,
yielding a ratio well below 0.75.

### Test 3d — Backward compatibility with serialization on

```
[transport][http][client]
```

Same gated-executor pattern with `serializeExecutorCalls = true` (default).
Both calls succeed but the second executor call starts only after the first
completes. Verifies existing behavior is unchanged.

### Files affected

- `tests/transport_http_client_test.cpp` — 4 new test cases

---

## Phase 4 — Transport Wrapper Audit

**`StreamableHttpClientTransport::send()`**
(`src/transport/streamable_http_client_transport.cpp`):

The transport's `send()` does NOT hold its own `mutex` across
`client_.send()`. It only uses `mutex` to read `inboundMessageHandler_` before
the call. No changes needed.

**`StreamableHttpClientTransport::runListenLoop()`**
(`src/transport/streamable_http_client_transport.cpp`):

The listen loop already calls `client_.openListenStream()` and
`client_.pollListenStream()` in its own thread, each of which releases the
outer mutex before calling the executor. With `serializeExecutorCalls = false`,
the listen loop's GET calls can overlap with POST sends — which is the desired
behavior. No changes needed.

**Files affected**: none.

---

## Phase 5 — Documentation Update

Update `include/mcp/transport/http/streamable_http_client.hpp` with a thread
safety section:

```cpp
/// @par Thread Safety
///
/// @par Thread-Safety Classification: Thread-safe
///
/// @par Concurrency Guarantees:
/// - The send() method may be called concurrently from multiple threads.
/// - With `serializeExecutorCalls = true` (default), all RequestExecutor
///   invocations are serialized. Independent POST requests complete
///   sequentially through the executor.
/// - With `serializeExecutorCalls = false`, executor invocations may
///   overlap. The executor **must** be reentrant when this mode is used.
/// - The listen stream methods (openListenStream, pollListenStream) are
///   thread-safe with respect to send() and each other.
/// - Legacy HTTP+SSE fallback mode serializes all operations.
```

### Files affected

- `include/mcp/transport/http/streamable_http_client.hpp` — doc comment

---

## What Does NOT Change

| Area | Reason |
|---|---|
| `include/mcp/client/client.hpp` | Client's own routing/session layer is concurrent; transport fix is invisible at this level |
| `src/transport/streamable_http_client_transport.cpp` | Already releases its own mutex before `client_.send()` |
| `src/transport/http/client.cpp` — header state, legacy state, listen state logic | Unchanged — only locking scope changes |
| `src/transport/http/client.cpp` — `sendLegacy()` | Legacy is inherently serial (only used during initialize) |
| `src/transport/http/client.cpp` — `openListenStream()`, `pollListenStream()` | Already use the unlock-then-execute pattern |
| Existing test "HTTP client supports concurrent send and pollListenStream" | Continues to pass, notifications no longer hold the lock |
| Any public API constructor | `StreamableHttpClientOptions` gains one optional field with default |

---

## Verification

Before merging, the following must pass:

- Full test suite: `ctest --test-dir build/vcpkg-unix-release`
- All transport client tests: `ctest --test-dir build/vcpkg-unix-release -R mcp_sdk_test_transport`
- All server transport tests: `ctest --test-dir build/vcpkg-unix-release -L server`
- All existing concurrency tests: `ctest --test-dir build/vcpkg-unix-release -R concurrent`
- New concurrency tests (3a–3d) pass consistently across 10 runs
- `clang-format-check` and `clang-tidy` produce zero warnings
- No existing test requires modification — Phase 1 refactor and Phase 2 option
  must be backward compatible by default

## Summary of Changes

| Step | File(s) | Complexity | Risk |
|---|---|---|---|
| P1: Narrow `mutex` | `src/transport/http/client.cpp` | Medium | Low — follows existing SSE pattern |
| P2: Executor config | `include/mcp/transport/http/streamable_http_client_options.hpp`, `src/transport/http/client.cpp` | Low | Low — default-preserving |
| P3: Concurrency tests | `tests/transport_http_client_test.cpp` | Medium | Medium — gates/ratios must not flake |
| P4: Transport audit | (none) | — | — |
| P5: Docs | `include/mcp/transport/http/streamable_http_client.hpp` | Low | Low |

**Total**: ~5 files, moderate complexity, low risk.
