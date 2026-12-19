#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/cancel_source.hpp>
#include <mcp/runtime/runtime.hpp>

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

namespace cancel_test_alloc
{
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
thread_local long failAfter = 0;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
thread_local long failBurst = 1;
}  // namespace cancel_test_alloc

auto operator new(std::size_t size) -> void *
{
  long &failAfter = cancel_test_alloc::failAfter;
  if (failAfter > 0)
  {
    --failAfter;
    if (failAfter == 0)
    {
      long &burst = cancel_test_alloc::failBurst;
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
TEST_CASE("cancel source: a registration runs on its strand, never on the requesting thread", "[concurrency][cm][CM-P-013]")
{
  auto runtime = mcp::runtime::Runtime::create();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());
  const std::thread::id callerThreadId = std::this_thread::get_id();

  mcp::detail::CancelSource source;
  const mcp::detail::CancelToken token = source.token();

  std::promise<void> firstCallbackDone;
  auto firstFuture = firstCallbackDone.get_future();
  std::atomic<bool> ranOnStrand {false};
  std::atomic<bool> ranOnRequestingThread {true};

  auto reg = token.subscribe(strand,
                             [&]() -> void
                             {
                               ranOnStrand.store(strand.running_in_this_thread(), std::memory_order_release);
                               ranOnRequestingThread.store(std::this_thread::get_id() == callerThreadId, std::memory_order_release);
                               firstCallbackDone.set_value();
                             });

  source.cancel();
  REQUIRE(firstFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  CHECK(ranOnStrand.load(std::memory_order_acquire));
  CHECK_FALSE(ranOnRequestingThread.load(std::memory_order_acquire));

  // Subscribing after the source is already cancelled must still post onto the strand rather than
  // running synchronously on the caller's stack.
  std::promise<void> lateCallbackDone;
  auto lateFuture = lateCallbackDone.get_future();
  std::atomic<bool> lateRanOnStrand {false};
  std::atomic<bool> lateRanOnCaller {true};

  auto lateReg = token.subscribe(strand,
                                 [&]() -> void
                                 {
                                   lateRanOnStrand.store(strand.running_in_this_thread(), std::memory_order_release);
                                   lateRanOnCaller.store(std::this_thread::get_id() == callerThreadId, std::memory_order_release);
                                   lateCallbackDone.set_value();
                                 });
  static_cast<void>(lateReg);

  REQUIRE(lateFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  CHECK(lateRanOnStrand.load(std::memory_order_acquire));
  CHECK_FALSE(lateRanOnCaller.load(std::memory_order_acquire));
}

TEST_CASE("cancel source: a registration released before the cancel is never invoked", "[concurrency][cm][CM-N-016]")
{
  auto runtime = mcp::runtime::Runtime::manual();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  mcp::detail::CancelSource parent;
  mcp::detail::CancelSource child = parent.createChild();

  std::atomic<int> releasedCount {0};
  std::atomic<int> destroyedCount {0};
  std::atomic<int> activeChildCount {0};

  auto releasedReg = parent.token().subscribe(strand, [&]() -> void { releasedCount.fetch_add(1, std::memory_order_acq_rel); });
  releasedReg.release();

  {
    auto scopedReg = parent.token().subscribe(strand, [&]() -> void { destroyedCount.fetch_add(1, std::memory_order_acq_rel); });
    static_cast<void>(scopedReg);
  }

  auto activeChildReg = child.token().subscribe(strand, [&]() -> void { activeChildCount.fetch_add(1, std::memory_order_acq_rel); });

  parent.cancel();
  CHECK(parent.isCancelled());
  CHECK(child.isCancelled());

  CHECK(runtime->poll() > 0);
  CHECK(releasedCount.load(std::memory_order_acquire) == 0);
  CHECK(destroyedCount.load(std::memory_order_acquire) == 0);
  CHECK(activeChildCount.load(std::memory_order_acquire) == 1);
  activeChildReg.release();
}

TEST_CASE("cancel source: AsioSignalBridge cancels a strand-bound timer", "[concurrency][cm]")
{
  auto runtime = mcp::runtime::Runtime::create();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  mcp::detail::CancelSource source;
  std::promise<boost::system::error_code> timerResultPromise;
  auto timerResultFuture = timerResultPromise.get_future();

  struct OpState
  {
    boost::asio::steady_timer timer;
    mcp::detail::CancelSource::AsioSignalBridge bridge;

    OpState(mcp::detail::CancelSource::Strand strandIn, const mcp::detail::CancelToken &token)
      : timer(strandIn)
      , bridge(token, strandIn)
    {
    }
  };

  std::promise<void> timerArmedPromise;
  auto timerArmedFuture = timerArmedPromise.get_future();
  boost::asio::post(strand,
                    [strand, token = source.token(), &timerArmedPromise, &timerResultPromise]() -> void
                    {
                      auto op = std::make_shared<OpState>(strand, token);
                      op->timer.expires_after(std::chrono::seconds {60});
                      op->timer.async_wait(boost::asio::bind_cancellation_slot(op->bridge.slot(),
                                                                               [op, &timerResultPromise](const boost::system::error_code &ec) -> void
                                                                               {
                                                                                 op->bridge.release();
                                                                                 timerResultPromise.set_value(ec);
                                                                               }));
                      timerArmedPromise.set_value();
                    });

  REQUIRE(timerArmedFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  source.cancel();

  REQUIRE(timerResultFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  const auto ec = timerResultFuture.get();
  CHECK(ec == boost::asio::error::operation_aborted);
}

TEST_CASE("cancel source: noexcept cancel() cascade does not terminate under sustained OOM", "[concurrency][cm]")
{
#ifdef MCP_DETAIL_NO_ALLOCATION_INJECTION
  SUCCEED("Skipped under AddressSanitizer / shared CRT");
#else
  auto runtime = mcp::runtime::Runtime::manual();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  mcp::detail::CancelSource root;
  mcp::detail::CancelSource child = root.createChild();
  auto reg = child.token().subscribe(strand, []() -> void {});

  cancel_test_alloc::failBurst = 64;
  cancel_test_alloc::failAfter = 1;
  root.cancel();
  cancel_test_alloc::failAfter = 0;
  cancel_test_alloc::failBurst = 1;

  CHECK(root.isCancelled());
  CHECK(child.isCancelled());
  reg.release();
#endif
}

TEST_CASE("cancel source: an inline registration runs on the cancelling thread inside cancel() with the source's lock released", "[concurrency][cm]")
{
  mcp::detail::CancelSource source;
  const mcp::detail::CancelToken token = source.token();

  std::optional<std::thread::id> ranOn;
  bool lockReleased = false;
  // Joined once cancel() has returned: a callback run under the source's lock lets it go only then.
  std::thread locker;
  auto reg = token.subscribeInline(
    [&]() -> void
    {
      ranOn = std::this_thread::get_id();
      // Another thread takes the source's lock: it gets it only while cancel() does not hold it.
      auto taken = std::make_shared<std::promise<void>>();
      std::future<void> takenFuture = taken->get_future();
      locker = std::thread(
        [&source, taken]() -> void
        {
          static_cast<void>(source.createChild());
          taken->set_value();
        });
      lockReleased = takenFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready;
    });

  std::thread::id cancellingThread;
  bool ranBeforeCancelReturned = false;
  std::thread canceller(
    [&]() -> void
    {
      cancellingThread = std::this_thread::get_id();
      source.cancel();
      ranBeforeCancelReturned = ranOn.has_value();
    });
  canceller.join();
  REQUIRE(locker.joinable());
  locker.join();

  CHECK(ranBeforeCancelReturned);
  REQUIRE(ranOn.has_value());
  CHECK(*ranOn == cancellingThread);
  CHECK(lockReleased);
}

TEST_CASE("cancel source: an inline registration made after the cancel runs at once on the registering thread", "[concurrency][cm]")
{
  mcp::detail::CancelSource parent;
  const mcp::detail::CancelSource child = parent.createChild();
  parent.cancel();

  int runs = 0;
  std::optional<std::thread::id> ranOn;
  auto reg = child.token().subscribeInline(
    [&]() -> void
    {
      ++runs;
      ranOn = std::this_thread::get_id();
    });

  CHECK(runs == 1);
  REQUIRE(ranOn.has_value());
  CHECK(*ranOn == std::this_thread::get_id());
  // Releasing it and cancelling again run nothing more.
  reg.release();
  parent.cancel();
  CHECK(runs == 1);
}

TEST_CASE("cancel source: an inline registration released before the cancel is never invoked", "[concurrency][cm]")
{
  mcp::detail::CancelSource parent;
  const mcp::detail::CancelSource child = parent.createChild();

  int released = 0;
  int destroyed = 0;
  int active = 0;
  auto releasedReg = parent.token().subscribeInline([&]() -> void { ++released; });
  releasedReg.release();
  {
    auto scopedReg = parent.token().subscribeInline([&]() -> void { ++destroyed; });
    static_cast<void>(scopedReg);
  }
  auto activeReg = child.token().subscribeInline([&]() -> void { ++active; });

  parent.cancel();
  CHECK(released == 0);
  CHECK(destroyed == 0);
  CHECK(active == 1);
}

TEST_CASE("cancel source: an inline registration released while cancel() runs another callback is not invoked afterwards", "[concurrency][cm]")
{
  struct Shared
  {
    std::mutex mutex;
    std::condition_variable changed;
    /// Index of the registration whose callback cancel() ran first; -1 before.
    int first = -1;
    bool otherReleased = false;
    std::array<int, 2> runs {0, 0};
  };
  const auto shared = std::make_shared<Shared>();
  mcp::detail::CancelSource source;
  std::array<mcp::detail::CancelRegistration, 2> regs;
  for (int index = 0; index < 2; ++index)
  {
    regs.at(static_cast<std::size_t>(index)) = source.token().subscribeInline(
      [shared, index]() -> void
      {
        std::unique_lock<std::mutex> lock(shared->mutex);
        ++shared->runs.at(static_cast<std::size_t>(index));
        if (shared->first != -1)
        {
          return;
        }
        shared->first = index;
        shared->changed.notify_all();
        // cancel() goes on to the other callback only once this one has returned.
        static_cast<void>(shared->changed.wait_for(lock, std::chrono::seconds {5}, [&shared]() -> bool { return shared->otherReleased; }));
      });
  }

  std::thread canceller([&source]() -> void { source.cancel(); });
  bool started = false;
  int first = 0;
  {
    std::unique_lock<std::mutex> lock(shared->mutex);
    started = shared->changed.wait_for(lock, std::chrono::seconds {5}, [&shared]() -> bool { return shared->first != -1; });
    first = started ? shared->first : 0;
  }
  const int other = 1 - first;
  if (started)
  {
    regs.at(static_cast<std::size_t>(other)).release();
    {
      const std::scoped_lock lock(shared->mutex);
      shared->otherReleased = true;
    }
    shared->changed.notify_all();
  }
  canceller.join();

  REQUIRE(started);
  const std::scoped_lock lock(shared->mutex);
  CHECK(shared->runs.at(static_cast<std::size_t>(first)) == 1);
  CHECK(shared->runs.at(static_cast<std::size_t>(other)) == 0);
}
