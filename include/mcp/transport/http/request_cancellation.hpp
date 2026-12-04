#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace mcp::transport::http
{

/// Cooperative cancellation signal attached to an outbound ServerRequest.
///
/// Thread-safe: cancel() and isCancelled() may be called from any thread while
/// an executor registers or clears its abort hook. Hooks are never invoked or
/// destroyed while the internal mutex is held.
class RequestCancellation
{
public:
  RequestCancellation() = default;
  ~RequestCancellation() = default;

  RequestCancellation(const RequestCancellation &) = delete;
  auto operator=(const RequestCancellation &) -> RequestCancellation & = delete;
  RequestCancellation(RequestCancellation &&) = delete;
  auto operator=(RequestCancellation &&) -> RequestCancellation & = delete;

  /// Requests cancellation and invokes any registered hook outside the lock.
  /// Consumes the stored hook so it executes at most once, destroys the hook
  /// before releasing clearHook() waiters, and wakes any waitFor() callers.
  /// Idempotent and safe to call from any thread.
  auto cancel() noexcept -> void
  {
    std::function<void()> hookToRun;
    ActiveInvocation invocation {std::this_thread::get_id(), nullptr};
    {
      const std::scoped_lock lock(mutex_);
      cancelled_.store(true, std::memory_order_release);
      cancelledCv_.notify_all();
      hookToRun = std::exchange(hook_, nullptr);
      if (hookToRun)
      {
        invocation.next = activeInvocations_;
        activeInvocations_ = &invocation;
      }
    }

    if (!hookToRun)
    {
      return;
    }

    try
    {
      hookToRun();
    }
    catch (...)
    {
      // Cancellation hooks must not propagate exceptions.
    }

    try
    {
      // Destroy the hook and its captures outside the mutex before releasing clearHook() waiters.
      hookToRun = nullptr;
    }
    catch (...)
    {
      // Destructors of captured objects must not prevent unlinking.
    }

    {
      const std::scoped_lock lock(mutex_);
      unlinkActiveInvocationLocked(&invocation);
      invocationDoneCv_.notify_all();
    }
  }

  [[nodiscard]] auto isCancelled() const noexcept -> bool { return cancelled_.load(std::memory_order_acquire); }

  /// Waits until cancellation is requested or @p duration elapses.
  /// Returns true if cancelled, false if the duration expired without cancellation.
  [[nodiscard]] auto waitFor(std::chrono::milliseconds duration) const -> bool
  {
    if (cancelled_.load(std::memory_order_acquire))
    {
      return true;
    }

    if (duration <= std::chrono::milliseconds::zero())
    {
      return false;
    }

    std::unique_lock lock(mutex_);
    return cancelledCv_.wait_for(lock, duration, [this]() -> bool { return cancelled_.load(std::memory_order_acquire); });
  }

  /// Registers an abort hook for an exchange in flight. If cancel() was already
  /// called, invokes @p hook immediately outside the lock without storing it.
  auto setHook(std::function<void()> hook) noexcept -> void
  {
    std::function<void()> previousHook;
    std::function<void()> immediateHook;
    ActiveInvocation invocation {std::this_thread::get_id(), nullptr};
    {
      const std::scoped_lock lock(mutex_);
      if (cancelled_.load(std::memory_order_acquire))
      {
        previousHook = std::exchange(hook_, nullptr);
        immediateHook = std::move(hook);
        if (immediateHook)
        {
          invocation.next = activeInvocations_;
          activeInvocations_ = &invocation;
        }
      }
      else
      {
        previousHook = std::exchange(hook_, std::move(hook));
      }
    }

    // Destroy any displaced hook outside the mutex.
    previousHook = nullptr;

    if (!immediateHook)
    {
      return;
    }

    try
    {
      immediateHook();
    }
    catch (...)
    {
      // Cancellation hooks must not propagate exceptions.
    }

    try
    {
      immediateHook = nullptr;
    }
    catch (...)
    {
      // Destructors of captured objects must not prevent unlinking.
    }

    {
      const std::scoped_lock lock(mutex_);
      unlinkActiveInvocationLocked(&invocation);
      invocationDoneCv_.notify_all();
    }
  }

  /// Clears the registered abort hook and waits until any in-flight hook
  /// invocation on another thread has returned and destroyed its hook copy.
  /// Safe to call reentrantly from within a hook on the invoking thread.
  /// Never destroys the hook under the mutex.
  auto clearHook() noexcept -> void
  {
    std::function<void()> previousHook;
    const std::thread::id currentThread = std::this_thread::get_id();
    {
      std::unique_lock lock(mutex_);
      previousHook = std::exchange(hook_, nullptr);
      invocationDoneCv_.wait(lock, [this, currentThread]() -> bool { return !hasOtherThreadInvocationLocked(currentThread); });
    }
    // previousHook is destroyed here, outside the mutex.
  }

private:
  struct ActiveInvocation
  {
    std::thread::id threadId;
    ActiveInvocation *next = nullptr;
  };

  [[nodiscard]] auto hasOtherThreadInvocationLocked(std::thread::id currentThread) const noexcept -> bool
  {
    for (const ActiveInvocation *node = activeInvocations_; node != nullptr; node = node->next)
    {
      if (node->threadId != currentThread)
      {
        return true;
      }
    }
    return false;
  }

  auto unlinkActiveInvocationLocked(const ActiveInvocation *target) noexcept -> void
  {
    ActiveInvocation **cursor = &activeInvocations_;
    while (*cursor != nullptr)
    {
      if (*cursor == target)
      {
        *cursor = (*cursor)->next;
        return;
      }
      cursor = &(*cursor)->next;
    }
  }

  mutable std::mutex mutex_;
  mutable std::condition_variable cancelledCv_;
  std::condition_variable invocationDoneCv_;
  std::atomic<bool> cancelled_ {false};
  std::function<void()> hook_;
  ActiveInvocation *activeInvocations_ = nullptr;
};

}  // namespace mcp::transport::http
