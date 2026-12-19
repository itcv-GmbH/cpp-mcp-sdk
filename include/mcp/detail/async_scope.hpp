#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include <mcp/export.hpp>

namespace mcp::detail
{

/**
 * @brief Tracks active callbacks and asynchronous operations for race-free teardown.
 *
 * Internal SDK primitive (`mcp::detail`, no ABI or API stability promise).
 *
 * - `tryEnter()` acquires a stack-scoped `Invocation` token for a synchronous callback frame.
 *   It fails once `close()` has been called.
 * - `tryAcquire()` acquires a movable `Lease` token for an asynchronous operation whose lifetime
 *   spans threads or strands; pair synchronous callback execution with `FrameGuard` or `tryEnter()`.
 * - `close()` prevents any subsequent `tryEnter()` or `tryAcquire()` from succeeding, cascades to
 *   child scopes, and never blocks.
 * - `join()` blocks until no active invocations or leases remain, except stack `Invocation` frames
 *   belonging to threads currently inside `join()` of this same scope (preventing self-join and
 *   mutual callback-join deadlocks). From outside the scope, `join()` waits until completely empty.
 */
class MCP_SDK_EXPORT AsyncScope
{
private:
  struct State;

  struct Frame
  {
    State *state = nullptr;
    Frame *previous = nullptr;
    std::uint32_t joinDepth = 0;
    /// True once transferToLease() moved this frame's hold into a Lease: the
    /// destructor no longer releases the count (the lease owns it).
    bool holdTransferred = false;
  };
  struct ConstructTag
  {
    explicit ConstructTag() = default;
  };

public:
  /// Stack-pinned RAII guard representing an active callback frame on the current thread.
  class MCP_SDK_EXPORT Invocation
  {
  public:
    Invocation(ConstructTag tag, std::shared_ptr<State> state) noexcept;
    ~Invocation() noexcept;

    Invocation(const Invocation &) = delete;
    auto operator=(const Invocation &) -> Invocation & = delete;
    Invocation(Invocation &&) = delete;
    auto operator=(Invocation &&) -> Invocation & = delete;

  private:
    friend class AsyncScope;
    std::shared_ptr<State> state_;
    Frame frame_;
  };

  /// Movable RAII lease representing an in-flight asynchronous operation in this scope.
  class MCP_SDK_EXPORT Lease
  {
  public:
    Lease() noexcept = default;
    ~Lease() noexcept;

    Lease(const Lease &) = delete;
    auto operator=(const Lease &) -> Lease & = delete;

    Lease(Lease &&other) noexcept;
    auto operator=(Lease &&other) noexcept -> Lease &;

    [[nodiscard]] explicit operator bool() const noexcept { return state_ != nullptr; }

    auto release() noexcept -> void;

  private:
    friend class AsyncScope;
    explicit Lease(std::shared_ptr<State> state) noexcept;

    std::shared_ptr<State> state_;
  };

  AsyncScope();
  ~AsyncScope() noexcept;

  AsyncScope(const AsyncScope &) = delete;
  auto operator=(const AsyncScope &) -> AsyncScope & = delete;
  AsyncScope(AsyncScope &&other) noexcept;
  auto operator=(AsyncScope &&other) noexcept -> AsyncScope &;

  /// Creates a child scope that closes automatically when this scope closes.
  [[nodiscard]] auto createChild() -> AsyncScope;

  /// Enters the scope on the calling thread's stack; returns `std::nullopt` if closed.
  [[nodiscard]] auto tryEnter() -> std::optional<Invocation>;

  /// Acquires a movable operation lease; returns `std::nullopt` if closed.
  [[nodiscard]] auto tryAcquire() noexcept -> std::optional<Lease>;

  /// Low-overhead raw lease acquisition for callers that already own this `AsyncScope`'s lifetime.
  /// Every `true` return must be paired with exactly one `releaseRaw()` call.
  [[nodiscard]] auto tryAcquireRaw() noexcept -> bool;
  auto duplicateRaw() noexcept -> void;
  auto releaseRaw() noexcept -> void;

  /// Transfers an active `Lease` into a stack-pinned `Invocation` on the calling thread,
  /// even if `close()` has already been called. Returns `std::nullopt` if @p lease is empty.
  [[nodiscard]] static auto adopt(Lease &&lease) noexcept -> std::optional<Invocation>;

  /// Transfers the hold of an active `Invocation` into a movable `Lease` of this scope.
  /// The frame keeps its place on the calling thread's stack but no longer owns the hold:
  /// its destructor neither releases the count nor unmarks a join (the lease owns the
  /// count from now on). The transfer succeeds even after `close()`: the hold was
  /// acquired before the close, so a frame-holding deferral keeps its hold across it.
  [[nodiscard]] auto transferToLease(Invocation &invocation) noexcept -> Lease;

  /// Closes the scope and all live child scopes. Idempotent, thread-safe, non-blocking.
  auto close() noexcept -> void;

  /// True if `close()` has been called on this scope (or an ancestor).
  [[nodiscard]] auto isClosed() const noexcept -> bool;

  /// True if the calling thread currently holds an active `Invocation` frame in this scope.
  [[nodiscard]] auto isCurrentThreadActive() const noexcept -> bool;
  /// Blocks until all remaining work in this scope belongs only to stack frames currently
  /// joining this scope (from outside: until active count reaches zero).
  auto join() noexcept -> void;

  /// Timed variant of `join()`. Returns `true` if quiescent within @p timeout, `false` on timeout.
  [[nodiscard]] auto join(std::chrono::milliseconds timeout) noexcept -> bool;

  /// `join()` when @p deadline is empty; otherwise `join()` for the time left until then.
  [[nodiscard]] auto joinUntil(const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool;

  /// Registers @p callback to run once active count reaches zero after `close()` (or immediately
  /// if the scope is already empty).
  auto onEmpty(std::function<void()> callback) -> void;

  /// Runs @p callback once, outside the scope's lock, when the active count is zero, whether or not
  /// the scope is closed: at once on the calling thread when it is zero now, otherwise on the
  /// thread whose release brings it to zero. It does not close the scope. An invocation or lease
  /// taken before the count reaches zero keeps the callback waiting for the next zero. Each
  /// registration runs once, in no particular order with the others. Like a pending `onEmpty`
  /// callback, a pending one survives the destruction of this handle and runs at the release of
  /// the last outstanding invocation or lease; what it throws there is dropped.
  auto onIdle(std::function<void()> callback) -> void;

private:
  explicit AsyncScope(std::shared_ptr<State> state) noexcept;

  std::shared_ptr<State> state_;
};

}  // namespace mcp::detail
