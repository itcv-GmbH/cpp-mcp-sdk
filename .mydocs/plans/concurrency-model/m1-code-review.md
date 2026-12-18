# Gate M1 (package H0): independent code review (2026-12-06)

The report of the reviewer agent on the twelve initial product commits of `fix/concurrency-h0` (`dea87dd..ca939fe`), unedited. What was done about its findings is in `765f1a0..31d46c5` and in the plan, Appendix E.

---

**Verdict: blocking: 1**

I read the code and git history only. I built nothing and ran no tests.

## Findings

| Severity | file:line | What is wrong | Why | Suggested fix |
|---|---|---|---|---|
| blocking | `src/server/streamable_http_runner.cpp:1340-1350` (calls `Server::stopOutboundRequests`, `src/server/server.cpp:400-403`) | `runner.stop()` now ends every server's outbound requests before the servers' task workers' tasks are cancelled. The cancel step still happens later, inside `stopAllServers()` → `Server::stop()` (`server.cpp:374-386`). | Commit 29fe6a0 set this order on purpose: a worker released by an aborted request must find its task already terminal. Here a task worker that waits on `Server::sendRequest().get()` gets "Server is shutting down.", returns normally and records the task as `completed`/`failed` through `completeTaskWithResponse`. The later `cancelTask` then has no effect because the task is already terminal. On the legacy path the `notifications/tasks/status` for that completion can still reach the client, because the HTTP runtime is still up at that point. `tests/server_test.cpp:2440-2510` checks `kCancelled` for exactly this case through `Server::stop()`; no runner test covers it. | Move the "collect cancel targets + `cancelTaskWorkerTargets`" block from `Server::stop()` into `Server::stopOutboundRequests()`, ahead of `router_.stopOutboundRequests(...)`. `stop()` keeps the same order and the runner's early call inherits it. |
| should fix | `src/server/streamable_http_runner.cpp:347-373` | `stopOutboundRequestsOfAllServers()` only reaches the servers that exist when it runs. `running=false` stops nothing, and the runtime keeps serving until `runtime.stop()` cancels its sessions. A server published after that point is never stopped: `loadStatelessServer()` (line 667) on the first modern request, the single-server publish (about line 1019), or a session commit (line 971) for a fresh `buildServer()`. A handler on such a server that waits on a peer reply with no timeout still blocks the I/O-thread join. | The G-02 hang is closed only for servers present at the snapshot; under load during shutdown it can still occur. | Add an `outboundStopped` flag to `Impl`, guarded by `sessionMutex`. Set it inside the snapshot's critical section. At each publish point, check it under the same lock; if set, call `stopOutboundRequests()` on the new server (outside the lock) or refuse the request. Clear it in `start()`. |
| note | `include/mcp/detail/inbound_loop.hpp:49-52`, `src/detail/inbound_loop.cpp:57` | The header allows the loop body to call `start()` "while the loop runs". If another thread does `stop()` and then `join()`, `join()` holds `lifecycleMutex_` while it waits for the body. A `start()` from the body then sees `running_ == false`, blocks on the mutex, and the two threads deadlock. Before this change the same sequence terminated. | The body cannot know that a concurrent `stop()` happened, so the permission it is given is unsafe. No current body (stdio reader, HTTP listen loop) calls `start()`. | Remove that permission from the header (body may call only `stop()`/`isRunning()`), or record the loop thread id in an `std::atomic<std::thread::id>` and have `start()` return or throw before locking when called from that thread. |
| note | `src/server/server_tools.cpp:646-651`, `src/server/server_task_workers.cpp:260-265` | When the worker cannot be started, the request gets an internal error, but the task stays in the store as `cancelled` with "The task's worker could not be started." until its TTL ends. On legacy sessions `cancelTask` → `notifyStatusObserver` also sends `notifications/tasks/status` for a task id the client never received. | The client sees a status notification for an unknown task. "cancelled" also describes what is really a failure. The commit message does not mention either effect. | State both in the changelog, or record the task as failed instead of cancelled. |
| note | `src/server/streamable_http_runner.cpp:1183-1197` | The `noexcept` move assignment calls `Impl::stopAllServers()` with no guard; that function can throw (`vector::reserve`, mutex). An exception there terminates the process. | The destructor already has the same exposure; AGENTS.md says destructors catch `(...)`. | Wrap `stopAllServers()` in `try { } catch (...) {}` in both the destructor and `operator=`. |
| note | `src/transport/http/http_server_runtime.cpp:1637-1645` | On a failed worker spawn, `ioContext_->stop()` + `join()` can block if a worker that already started is inside a waiting request handler (before: terminate). Session handlers still queued keep a `shared_ptr<io_context>` (sessions store it, lines 836/1074). That forms a cycle, so the stopped context is never destroyed. | The comment "handlers still queued … are destroyed with the context" overstates what happens. This only occurs when thread creation fails after a connection was accepted. | Fix the comment, or after the joins `restart()` the context and `poll()` it with the acceptor closed so the queued handlers drain. |
| note | commit 06772b9 vs plan §8.4 | §8.4 assigns "stop guard on the accept chain" to H0 under G-13. It is not implemented, and the commit message lists only P-309/P-312 as remaining. | The record would show G-13's H0 share as more complete than it is. | Name the accept-chain stop guard as not done in the commit message or in Appendix D. |

## Per commit: root cause removed?

- be95a32 G-16: **yes**. No direct reporter call is left in `src/`.
- c03efa0 G-17: **yes**. Only `std::exception` is caught, which covers everything `armRequestTimeout` throws.
- 4b62941 G-01: **yes** for dropped and late tasks; G-26 (transport lock held across the wait) remains, as the commit says.
- 06772b9 G-13 (part): **partly**. Fixed: the moved-from object, move assignment, and a throw while spawning workers. Not done: the accept-chain stop guard and `stop()` called on an I/O thread.
- 2ded7de G-31: **yes**. The code uses `kDefaultSharedCompletionWorkerCount = 4`.
- 0f76ecc G-02: **partly**. Only servers that exist at the snapshot are covered, and the change breaks the cancel-before-abort order (blocking finding).
- f4b6129 G-14: **yes**. No other capture of the runner object remains.
- bf9d17a G-21: **yes**. The reserve-before-move and push-before-start under the same lock are correct.
- 9de0ded G-83: **yes** for `InMemoryTaskStore`, whose `emplace` is its last allocating step. A user-supplied `TaskStore` is outside the fix.
- e1ffff9 G-11: **partly**. `start()` and `join()` are now serialised; refusing a self-join is deferred, as the commit says.
- 238cabe G-09: **yes**. No `options_` reads are left.
- ca939fe G-31: **yes**.

## Behaviour changes a changelog must mention

- `Router::sendRequest`: a timeout that cannot be armed now completes the future with an internal error "Failed to arm outbound request timeout." (data = `what()`) instead of throwing. The request id stays in the seen-id set, so reusing it gets "Duplicate outbound request id".
- `StreamableHttpServerRunner::stop()`: pending server→client requests fail with "Server is shutting down." before the HTTP runtime stops. New ones fail at once, and client replies that arrive during the stop window are dropped.
- Move assignment of `HttpServerRuntime` and of `StreamableHttpServerRunner` stops the object being replaced (before: process terminate when it was running).
- A moved-from `HttpServerRuntime` or runner throws `std::logic_error` from `start()`, `setRequestHandler()`, `setDeferrableRequestHandler()` and `options()`. Its queries return not running and port/count 0. A moved runner keeps serving.
- `HttpServerRuntime::start()` throws `std::system_error` when a worker thread cannot be created (before: terminate).
- A task `tools/call` whose worker cannot start (legacy and 2026-07-28 paths):
  - The request gets JSON-RPC internal error "The task's worker could not be started.".
  - The task stays in the store as `cancelled` with that message.
  - The failure is reported as "Server::tools/call(task worker)" / "Server::launchToolTask(task worker)".
  - Legacy sessions may receive a status notification for that task.
- `InboundLoop::start()` after an unjoined run now joins first and waits for the previous body (before: terminate). Concurrent `join()` calls all return after the body ends.
- The HTTP client transport now delivers listen-loop failures to `errorReporter` when the reporter does not fit `std::function`'s small buffer.
- `Server`: new private `stopOutboundRequests()` plus `friend class StreamableHttpServerRunner` in a public header. No layout or ABI change: the other added members (`Router::failUnsentRequest`, `InboundLoop::Impl`'s mutex) are private or behind pimpl, and the move assignments were already defined out of line.

## What I could not judge

- MSVC and GCC 14 builds. `StreamableHttpServerRunner::Impl`, an out-of-line nested class of the friend, calls private `Server::stopOutboundRequests()`. That is allowed by the standard ([class.friend]/2 example) but not checked on MSVC. The local precedent, `SimpleServer::Impl`, does not touch `Server` privates.
- Whether the clang-tidy gate passes on the new code (for example `bugprone-exception-escape` on the `noexcept` runner move assignment).
- The regression tests: they are uncommitted working-tree changes and outside this diff. Per bf9d17a's message, the committed GAP-P-410 case still aborts in the test's own destructor.
- How likely the snapshot window in the second finding is under real load. I traced it from the code; it is not observed.
