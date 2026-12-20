#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

// Private to the HTTP client sources: the blocking wrappers of asynchronous operations.

namespace mcp::transport::http::detail
{

/// The thread that waits in a blocking wrapper of an asynchronous operation. While it waits it
/// runs, itself, the user code the operation hands over (so that code runs on the thread that
/// called the wrapper, in the order it was handed over), and then takes the outcome.
template<typename Outcome>
class WaitingCaller
{
public:
  /// From the operation: hands @p work to the waiting thread.
  auto run(std::function<void()> work) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (taken_)
      {
        return;  // nobody waits any more; `work` goes with this call
      }
      work_.push_back(std::move(work));
    }
    wake_.notify_one();
  }

  /// From the operation, or from what ends the wait in its place: an outcome. The first one
  /// counts; a later one is destroyed when this call returns, outside the lock.
  auto finish(Outcome outcome) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (outcome_.has_value())
      {
        return;
      }
      outcome_ = std::move(outcome);
    }
    wake_.notify_one();
  }

  /// Runs what the operation hands over until its outcome is there and nothing is left to run.
  /// What handed-over work throws leaves through this call; work handed over later is dropped.
  auto wait() -> Outcome
  {
    for (;;)
    {
      std::function<void()> work;
      {
        std::unique_lock lock(mutex_);
        while (work_.empty())
        {
          if (outcome_.has_value())
          {
            taken_ = true;
            return std::move(*outcome_);
          }
          wake_.wait(lock);
        }
        work = std::move(work_.front());
        work_.pop_front();
      }

      try
      {
        work();
      }
      catch (...)
      {
        abandon();
        throw;
      }
    }
  }

private:
  auto abandon() noexcept -> void
  {
    std::deque<std::function<void()>> dropped;
    try
    {
      const std::scoped_lock lock(mutex_);
      taken_ = true;
      dropped.swap(work_);
    }
    catch (...)
    {
      // Nothing to let go of.
    }
    // `dropped` is destroyed here, outside the lock.
  }

  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<std::function<void()>> work_;
  std::optional<Outcome> outcome_;
  /// Set when wait() ended: work handed over afterwards is not kept.
  bool taken_ = false;
};

}  // namespace mcp::transport::http::detail
