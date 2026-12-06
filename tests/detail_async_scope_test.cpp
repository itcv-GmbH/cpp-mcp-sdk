#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/async_scope.hpp>

namespace
{

class Latch
{
public:
  explicit Latch(std::size_t expected) noexcept
    : remaining_(expected)
  {
  }

  auto arriveAndWait(std::chrono::milliseconds timeout = std::chrono::milliseconds {5000}) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (remaining_ > 0)
    {
      --remaining_;
      if (remaining_ == 0)
      {
        condition_.notify_all();
        return true;
      }
    }
    return condition_.wait_for(lock, timeout, [this]() -> bool { return remaining_ == 0; });
  }

  auto wait(std::chrono::milliseconds timeout = std::chrono::milliseconds {5000}) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, timeout, [this]() -> bool { return remaining_ == 0; });
  }

private:
  std::mutex mutex_;
  std::condition_variable condition_;
  std::size_t remaining_;
};

}  // namespace

TEST_CASE("async scope: join from outside returns only after the last invocation ends", "[concurrency][cm][CM-P-001]")
{
  mcp::detail::AsyncScope scope;

  Latch entered(1);
  Latch releaseWorker(1);
  std::atomic<bool> workerFinished {false};
  std::atomic<bool> joinObservedFinished {false};

  std::thread worker(
    [&]() -> void
    {
      const auto invocation = scope.tryEnter();
      REQUIRE(invocation.has_value());
      static_cast<void>(entered.arriveAndWait());
      static_cast<void>(releaseWorker.wait());
      workerFinished.store(true, std::memory_order_release);
    });

  REQUIRE(entered.wait());

  std::promise<void> joinStartedPromise;
  auto joinStarted = joinStartedPromise.get_future();
  std::promise<void> joinFinishedPromise;
  auto joinFinished = joinFinishedPromise.get_future();
  std::thread joiner(
    [&]() -> void
    {
      scope.close();
      joinStartedPromise.set_value();
      scope.join();
      joinObservedFinished.store(workerFinished.load(std::memory_order_acquire), std::memory_order_release);
      joinFinishedPromise.set_value();
    });

  REQUIRE(joinStarted.wait_for(std::chrono::seconds {2}) == std::future_status::ready);
  CHECK(joinFinished.wait_for(std::chrono::milliseconds {0}) == std::future_status::timeout);
  CHECK_FALSE(workerFinished.load(std::memory_order_acquire));

  static_cast<void>(releaseWorker.arriveAndWait());
  REQUIRE(joinFinished.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  joiner.join();
  worker.join();

  REQUIRE(joinObservedFinished.load(std::memory_order_acquire));
}

TEST_CASE("async scope: join from inside a callback does not wait for the caller's own frames", "[concurrency][cm][CM-P-002]")
{
  mcp::detail::AsyncScope scope;

  std::atomic<bool> innerJoinReturned {false};
  std::thread worker(
    [&]() -> void
    {
      const auto outerInvocation = scope.tryEnter();
      REQUIRE(outerInvocation.has_value());

      // A nested enter on the same thread before close() must also be recognised as the
      // caller's own stack rather than deadlocking join().
      const auto nestedInvocation = scope.tryEnter();
      REQUIRE(nestedInvocation.has_value());

      scope.close();
      scope.join();
      // Idempotent second join on the same stack must also return immediately.
      scope.join();
      innerJoinReturned.store(true, std::memory_order_release);
    });

  worker.join();
  REQUIRE(innerJoinReturned.load(std::memory_order_acquire));
}

TEST_CASE("async scope: two callbacks that join concurrently both return", "[concurrency][cm][CM-P-003]")
{
  mcp::detail::AsyncScope scope;

  Latch bothEntered(2);
  Latch bothReturnedFromJoin(2);
  Latch outsideReadyToRelease(1);
  std::atomic<bool> callbackOneReturnedJoin {false};
  std::atomic<bool> callbackTwoReturnedJoin {false};
  std::atomic<int> callbacksCompletelyExited {0};
  std::atomic<int> outsideJoinObservedExited {0};

  std::thread workerOne(
    [&]() -> void
    {
      const auto invocation = scope.tryEnter();
      REQUIRE(invocation.has_value());
      static_cast<void>(bothEntered.arriveAndWait());
      scope.close();
      scope.join();
      callbackOneReturnedJoin.store(true, std::memory_order_release);
      static_cast<void>(bothReturnedFromJoin.arriveAndWait());
      static_cast<void>(outsideReadyToRelease.wait());
      callbacksCompletelyExited.fetch_add(1, std::memory_order_acq_rel);
    });

  std::thread workerTwo(
    [&]() -> void
    {
      const auto invocation = scope.tryEnter();
      REQUIRE(invocation.has_value());
      static_cast<void>(bothEntered.arriveAndWait());
      scope.close();
      scope.join();
      callbackTwoReturnedJoin.store(true, std::memory_order_release);
      static_cast<void>(bothReturnedFromJoin.arriveAndWait());
      static_cast<void>(outsideReadyToRelease.wait());
      callbacksCompletelyExited.fetch_add(1, std::memory_order_acq_rel);
    });

  std::promise<void> outsideJoinDonePromise;
  auto outsideJoinDone = outsideJoinDonePromise.get_future();
  std::thread outsideJoiner(
    [&]() -> void
    {
      static_cast<void>(bothEntered.wait());
      scope.join();
      outsideJoinObservedExited.store(callbacksCompletelyExited.load(std::memory_order_acquire), std::memory_order_release);
      outsideJoinDonePromise.set_value();
    });

  REQUIRE(bothReturnedFromJoin.wait());
  CHECK(outsideJoinDone.wait_for(std::chrono::milliseconds {0}) == std::future_status::timeout);
  static_cast<void>(outsideReadyToRelease.arriveAndWait());
  REQUIRE(outsideJoinDone.wait_for(std::chrono::seconds {5}) == std::future_status::ready);

  workerOne.join();
  workerTwo.join();
  outsideJoiner.join();

  REQUIRE(callbackOneReturnedJoin.load(std::memory_order_acquire));
  REQUIRE(callbackTwoReturnedJoin.load(std::memory_order_acquire));
  REQUIRE(outsideJoinObservedExited.load(std::memory_order_acquire) == 2);
}

TEST_CASE("async scope: tryEnter after close fails", "[concurrency][cm][CM-N-004]")
{
  mcp::detail::AsyncScope scope;
  mcp::detail::AsyncScope child = scope.createChild();

  CHECK_FALSE(scope.isClosed());
  CHECK_FALSE(child.isClosed());

  {
    const auto beforeClose = scope.tryEnter();
    REQUIRE(beforeClose.has_value());
    const auto childBeforeClose = child.tryAcquire();
    REQUIRE(childBeforeClose.has_value());
  }

  scope.close();
  CHECK(scope.isClosed());
  CHECK(child.isClosed());

  CHECK_FALSE(scope.tryEnter().has_value());
  CHECK_FALSE(scope.tryAcquire().has_value());
  CHECK_FALSE(child.tryEnter().has_value());
  CHECK_FALSE(child.tryAcquire().has_value());

  mcp::detail::AsyncScope lateChild = scope.createChild();
  CHECK(lateChild.isClosed());
  CHECK_FALSE(lateChild.tryEnter().has_value());
}

TEST_CASE("async scope: timed join and onEmpty notifications", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;
  std::atomic<int> onEmptyCount {0};

  auto lease = scope.tryAcquire();
  REQUIRE(lease.has_value());

  scope.onEmpty([&]() -> void { onEmptyCount.fetch_add(1, std::memory_order_acq_rel); });
  scope.close();

  CHECK_FALSE(scope.join(std::chrono::milliseconds {15}));
  CHECK(onEmptyCount.load(std::memory_order_acquire) == 0);

  lease->release();
  CHECK(scope.join(std::chrono::milliseconds {500}));
  CHECK(onEmptyCount.load(std::memory_order_acquire) == 1);

  // Registering onEmpty on an already-closed, empty scope runs immediately.
  scope.onEmpty([&]() -> void { onEmptyCount.fetch_add(1, std::memory_order_acq_rel); });
  CHECK(onEmptyCount.load(std::memory_order_acquire) == 2);
}

TEST_CASE("async scope: adopt transfers an active lease into a stack invocation after close without self-deadlock", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;
  auto lease = scope.tryAcquire();
  REQUIRE(lease.has_value());

  scope.close();

  mcp::detail::AsyncScope::Lease emptyLease;
  CHECK_FALSE(mcp::detail::AsyncScope::adopt(std::move(emptyLease)).has_value());

  {
    const auto invocation = mcp::detail::AsyncScope::adopt(std::move(*lease));
    REQUIRE(invocation.has_value());
    CHECK_FALSE(static_cast<bool>(*lease));
    // Self-join inside an adopted invocation returns without deadlocking.
    scope.join();
  }

  CHECK(scope.join(std::chrono::milliseconds {200}));
}
