#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/async_scope.hpp>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define MCP_DETAIL_NO_ALLOCATION_INJECTION 1
#  endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(MCP_DETAIL_NO_ALLOCATION_INJECTION)
#  define MCP_DETAIL_NO_ALLOCATION_INJECTION 1
#endif
#if defined(_WIN32) && defined(MCP_SDK_SHARED) && !defined(MCP_DETAIL_NO_ALLOCATION_INJECTION)
#  define MCP_DETAIL_NO_ALLOCATION_INJECTION 1
#endif

#ifndef MCP_DETAIL_NO_ALLOCATION_INJECTION
#  include <cstdlib>
#  include <new>

namespace scope_test_alloc
{
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
thread_local long failAfter = 0;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
thread_local long failBurst = 1;
}  // namespace scope_test_alloc

auto operator new(std::size_t size) -> void *
{
  long &failAfter = scope_test_alloc::failAfter;
  if (failAfter > 0)
  {
    --failAfter;
    if (failAfter == 0)
    {
      long &burst = scope_test_alloc::failBurst;
      if (burst > 1)
      {
        --burst;
        failAfter = 1;
      }
      throw std::bad_alloc();
    }
  }
  void *memory = std::malloc(size == 0 ? 1 : size);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
  if (memory == nullptr)
  {
    throw std::bad_alloc();
  }
  return memory;
}

auto operator new[](std::size_t size) -> void *
{
  return ::operator new(size);
}

auto operator delete(void *memory) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete[](void *memory) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete(void *memory, std::size_t /*size*/) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}

auto operator delete[](void *memory, std::size_t /*size*/) noexcept -> void
{
  std::free(memory);  // NOLINT(cppcoreguidelines-no-malloc, hicpp-no-malloc)
}
#endif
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

TEST_CASE("async scope: onIdle on an idle scope runs at once on the calling thread and leaves the scope open", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;
  std::thread::id ranOn;
  int runs = 0;

  scope.onIdle(
    [&]() -> void
    {
      ++runs;
      ranOn = std::this_thread::get_id();
    });

  CHECK(runs == 1);
  CHECK(ranOn == std::this_thread::get_id());
  CHECK_FALSE(scope.isClosed());
  CHECK(scope.tryEnter().has_value());
}

TEST_CASE("async scope: onIdle waits for the last leave, and an enter before that zero defers it to the next", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;
  std::atomic<int> runs {0};
  std::promise<std::thread::id> ranOnPromise;
  std::future<std::thread::id> ranOn = ranOnPromise.get_future();

  auto lease = scope.tryAcquire();
  REQUIRE(lease.has_value());
  auto secondLease = scope.tryAcquire();
  REQUIRE(secondLease.has_value());

  scope.onIdle(
    [&]() -> void
    {
      runs.fetch_add(1);
      ranOnPromise.set_value(std::this_thread::get_id());
    });
  CHECK(runs.load() == 0);

  // The count stays above zero: a lease taken now keeps the callback waiting.
  secondLease->release();
  auto lateLease = scope.tryAcquire();
  REQUIRE(lateLease.has_value());
  lease->release();
  CHECK(runs.load() == 0);

  // The last release, on another thread, runs it there.
  std::thread leaver([&lateLease]() -> void { lateLease->release(); });
  leaver.join();
  REQUIRE(ranOn.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  CHECK(ranOn.get() != std::this_thread::get_id());
  CHECK(runs.load() == 1);
  CHECK_FALSE(scope.isClosed());

  // It ran once: a later zero does not run it again.
  {
    const auto again = scope.tryEnter();
    REQUIRE(again.has_value());
  }
  CHECK(runs.load() == 1);
}

TEST_CASE("async scope: onIdle runs exactly once while threads keep entering and leaving", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;
  constexpr int kThreads = 4;
  constexpr int kRounds = 2000;
  constexpr std::size_t kCallbacks = 200;
  std::vector<std::atomic<int>> runs(kCallbacks);
  std::atomic<int> refusedEnters {0};
  std::atomic<bool> go {false};

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int index = 0; index < kThreads; ++index)
  {
    workers.emplace_back(
      [&]() -> void
      {
        while (!go.load())
        {
          std::this_thread::yield();
        }
        for (int round = 0; round < kRounds; ++round)
        {
          const auto invocation = scope.tryEnter();
          if (!invocation.has_value())
          {
            refusedEnters.fetch_add(1);
          }
        }
      });
  }

  go.store(true);
  for (std::size_t index = 0; index < kCallbacks; ++index)
  {
    scope.onIdle([&runs, index]() -> void { runs[index].fetch_add(1); });
  }
  for (std::thread &worker : workers)
  {
    worker.join();
  }

  // The scope is idle for good now: every registration has run, each once.
  CHECK(refusedEnters.load() == 0);
  std::size_t runOnce = 0;
  for (const std::atomic<int> &count : runs)
  {
    runOnce += count.load() == 1 ? 1U : 0U;
  }
  CHECK(runOnce == kCallbacks);
}

TEST_CASE("async scope: an onIdle callback that enters the scope again does not run itself a second time", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;
  int runs = 0;
  bool enteredInside = false;

  {
    const auto invocation = scope.tryEnter();
    REQUIRE(invocation.has_value());
    scope.onIdle(
      [&]() -> void
      {
        ++runs;
        const auto reentered = scope.tryEnter();
        enteredInside = reentered.has_value();
      });
    CHECK(runs == 0);
  }

  CHECK(runs == 1);
  CHECK(enteredInside);
  // The callback's own enter and leave brought the count to zero again.
  CHECK(scope.join(std::chrono::milliseconds {0}));
}

TEST_CASE("async scope: an onIdle callback pending when the scope handle is destroyed runs at the release of the last lease", "[concurrency][cm]")
{
  int runs = 0;
  std::optional<mcp::detail::AsyncScope::Lease> lease;
  {
    mcp::detail::AsyncScope scope;
    lease = scope.tryAcquire();
    REQUIRE(lease.has_value());
    scope.onIdle([&runs]() -> void { ++runs; });
  }
  CHECK(runs == 0);

  lease->release();
  CHECK(runs == 1);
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

TEST_CASE("async scope: returning from join unmarks caller frames so a later callback join waits for active work", "[concurrency][cm]")
{
  mcp::detail::AsyncScope scope;

  std::mutex mutex;
  std::condition_variable cv;
  bool aReturnedFromEarlyJoin = false;
  bool bReturnedFromJoin = false;
  bool releaseA = false;
  std::atomic<bool> aFinished {false};
  std::atomic<bool> aStillActiveWhenBReturned {false};

  std::thread threadA(
    [&]() -> void
    {
      const auto invA = scope.tryEnter();
      REQUIRE(invA.has_value());
      // Early join (both untimed and timed) returns immediately as sole active frame,
      // then unmarks frame A so A is not treated as still joining once it resumes work.
      scope.join();
      REQUIRE(scope.join(std::chrono::milliseconds {50}));
      {
        const std::scoped_lock lock(mutex);
        aReturnedFromEarlyJoin = true;
      }
      cv.notify_all();

      {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&]() -> bool { return releaseA; });
      }
      aFinished.store(true, std::memory_order_release);
    });

  {
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds {5}, [&]() -> bool { return aReturnedFromEarlyJoin; }));
  }

  std::thread threadB(
    [&]() -> void
    {
      const auto invB = scope.tryEnter();
      REQUIRE(invB.has_value());
      scope.close();
      scope.join();
      if (!aFinished.load(std::memory_order_acquire))
      {
        aStillActiveWhenBReturned.store(true, std::memory_order_release);
      }
      {
        const std::scoped_lock lock(mutex);
        bReturnedFromJoin = true;
      }
      cv.notify_all();
    });

  bool bReturnedPrematurely = false;
  {
    std::unique_lock<std::mutex> lock(mutex);
    bReturnedPrematurely = cv.wait_for(lock, std::chrono::milliseconds {40}, [&]() -> bool { return bReturnedFromJoin; });
    releaseA = true;
  }
  cv.notify_all();

  threadA.join();
  threadB.join();

  REQUIRE_FALSE(bReturnedPrematurely);
  REQUIRE_FALSE(aStillActiveWhenBReturned.load());
}

TEST_CASE("async scope: noexcept join(timeout) and close() do not allocate or terminate under OOM", "[concurrency][cm]")
{
#ifdef MCP_DETAIL_NO_ALLOCATION_INJECTION
  SUCCEED("Skipped under AddressSanitizer / shared CRT");
#else
  mcp::detail::AsyncScope root;
  mcp::detail::AsyncScope child = root.createChild();
  mcp::detail::AsyncScope grandchild = child.createChild();
  int onEmptyRan = 0;
  grandchild.onEmpty([&onEmptyRan]() -> void { ++onEmptyRan; });

  {
    const auto inv = root.tryEnter();
    REQUIRE(inv.has_value());

    scope_test_alloc::failBurst = 64;
    scope_test_alloc::failAfter = 1;
    const bool selfJoined = root.join(std::chrono::milliseconds {5});
    root.close();
    scope_test_alloc::failAfter = 0;
    scope_test_alloc::failBurst = 1;

    CHECK(selfJoined);
    CHECK(root.isClosed());
    CHECK(child.isClosed());
    CHECK(grandchild.isClosed());
    CHECK(onEmptyRan == 1);
  }
#endif
}
