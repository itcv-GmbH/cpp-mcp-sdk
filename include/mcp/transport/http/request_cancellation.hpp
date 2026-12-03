#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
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
  /// Idempotent and safe to call from any thread.
  auto cancel() noexcept -> void
  {
    std::function<void()> hookToRun;
    {
      const std::scoped_lock lock(mutex_);
      cancelled_.store(true, std::memory_order_release);
      if (hook_)
      {
        hookToRun = hook_;
        ++activeInvocations_;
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

    {
      const std::scoped_lock lock(mutex_);
      --activeInvocations_;
      if (activeInvocations_ == 0U)
      {
        invocationDoneCv_.notify_all();
      }
    }
  }

  [[nodiscard]] auto isCancelled() const noexcept -> bool { return cancelled_.load(std::memory_order_acquire); }

  /// Registers an abort hook for an exchange in flight. If cancel() was already
  /// called, invokes @p hook immediately outside the lock without storing it.
  auto setHook(std::function<void()> hook) noexcept -> void
  {
    std::function<void()> previousHook;
    std::function<void()> immediateHook;
    {
      const std::scoped_lock lock(mutex_);
      if (cancelled_.load(std::memory_order_acquire))
      {
        previousHook = std::exchange(hook_, nullptr);
        immediateHook = std::move(hook);
      }
      else
      {
        previousHook = std::exchange(hook_, std::move(hook));
      }
    }

    // Destroy any displaced hook outside the mutex.
    previousHook = nullptr;

    if (immediateHook)
    {
      try
      {
        immediateHook();
      }
      catch (...)
      {
        // Cancellation hooks must not propagate exceptions.
      }
    }
  }

  /// Clears the registered abort hook and waits until any in-flight cancel()
  /// invocation of the previous hook has returned. Never destroys the hook
  /// under the mutex.
  auto clearHook() noexcept -> void
  {
    std::function<void()> previousHook;
    {
      std::unique_lock lock(mutex_);
      previousHook = std::exchange(hook_, nullptr);
      invocationDoneCv_.wait(lock, [this]() -> bool { return activeInvocations_ == 0U; });
    }
    // previousHook is destroyed here, outside the mutex.
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable invocationDoneCv_;
  std::atomic<bool> cancelled_ {false};
  std::function<void()> hook_;
  std::size_t activeInvocations_ = 0U;
};

}  // namespace mcp::transport::http
