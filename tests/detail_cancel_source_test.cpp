#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/cancel_source.hpp>
#include <mcp/runtime/runtime.hpp>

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
