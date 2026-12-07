#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <catch2/catch_test_macros.hpp>

#include <mcp/detail/completion.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/runtime/runtime.hpp>

using mcp::detail::Completion;
using mcp::jsonrpc::JsonValue;
using mcp::jsonrpc::Message;
using mcp::jsonrpc::Notification;
using mcp::jsonrpc::OutboundRequestOptions;
using mcp::jsonrpc::Request;
using mcp::jsonrpc::RequestContext;
using mcp::jsonrpc::RequestId;
using mcp::jsonrpc::Responder;
using mcp::jsonrpc::Response;
using mcp::jsonrpc::Router;
using mcp::jsonrpc::RouterOptions;
using mcp::jsonrpc::SuccessResponse;
using mcp::runtime::Runtime;
using mcp::runtime::RuntimeOptions;

namespace
{

auto makeReq(std::int64_t id, std::string method = "ping") -> Request
{
  Request req;
  req.id = id;
  req.method = std::move(method);
  return req;
}

auto makeOk(std::int64_t id) -> Response
{
  SuccessResponse ok;
  ok.id = id;
  ok.result = JsonValue::object();
  return Response {std::move(ok)};
}

}  // namespace

// =============================================================================
// 1. OwnedExecutor::execute() executeFence + one-shot stopOwnedContexts + FIFO drain
// =============================================================================
TEST_CASE("R5-1A: executeFence AB-BA deadlock when Completion drop handler calls rt->shutdown() during concurrent shutdown", "[r5-1a-execute-fence-drop-deadlock]")
{
  constexpr int kMaxRounds = 200;
  int deadlockedRound = -1;

  for (int round = 0; round < kMaxRounds; ++round)
  {
    struct SharedCtx
    {
      std::shared_ptr<Runtime> rt;
      boost::asio::any_io_executor ioExec;
      boost::asio::any_io_executor handlerExec;
      std::atomic<bool> stopPosters {false};
      std::atomic<bool> startFlag {false};
      std::atomic<bool> shutdownDone {false};
      std::atomic<int> finishedWorkers {0};
    };

    auto ctx = std::make_shared<SharedCtx>();
    RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    ctx->rt = Runtime::create(opts);
    ctx->ioExec = ctx->rt->ioExecutor();
    ctx->handlerExec = ctx->rt->handlerExecutor();

    constexpr int kPosterThreads = 4;
    std::vector<std::thread> posters;
    posters.reserve(kPosterThreads);
    for (int p = 0; p < kPosterThreads; ++p)
    {
      posters.emplace_back(
        [ctx]() -> void
        {
          while (!ctx->startFlag.load(std::memory_order_acquire))
          {
          }
          auto localIo = ctx->ioExec;
          auto localHandler = ctx->handlerExec;
          auto localRt = ctx->rt;
          while (!ctx->stopPosters.load(std::memory_order_acquire))
          {
            Completion<int> comp(
              localHandler,
              [localRt](Completion<int>::Result res) -> void
              {
                if (std::holds_alternative<Completion<int>::Error>(res) && std::get<Completion<int>::Error>(res).isDropped())
                {
                  localRt->shutdown();
                }
              });
            boost::asio::post(localIo, [c = std::move(comp)]() mutable -> void { c.complete(1); });
          }
          ctx->finishedWorkers.fetch_add(1, std::memory_order_acq_rel);
        });
    }

    std::thread stopper(
      [ctx]() -> void
      {
        while (!ctx->startFlag.load(std::memory_order_acquire))
        {
        }
        std::this_thread::yield();
        ctx->rt->shutdown();
        ctx->shutdownDone.store(true, std::memory_order_release);
      });

    ctx->startFlag.store(true, std::memory_order_release);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
    while (!ctx->shutdownDone.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
    }
    ctx->stopPosters.store(true, std::memory_order_release);

    const auto joinDeadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
    while ((!ctx->shutdownDone.load(std::memory_order_acquire) || ctx->finishedWorkers.load(std::memory_order_acquire) < kPosterThreads) &&
           std::chrono::steady_clock::now() < joinDeadline)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
    }

    if (!ctx->shutdownDone.load(std::memory_order_acquire) || ctx->finishedWorkers.load(std::memory_order_acquire) < kPosterThreads)
    {
      deadlockedRound = round;
      std::cerr << "[INFO r5-1a] DEADLOCK at round=" << round << " shutdownDone=" << ctx->shutdownDone.load() << " finishedPosters=" << ctx->finishedWorkers.load() << "/"
                << kPosterThreads << "\n";
      stopper.detach();
      for (auto &th : posters)
      {
        th.detach();
      }
      break;
    }

    stopper.join();
    for (auto &th : posters)
    {
      th.join();
    }
    ctx->ioExec = boost::asio::any_io_executor {};
    ctx->handlerExec = boost::asio::any_io_executor {};
    ctx->rt.reset();
  }

  std::cerr << "[INFO r5-1a] deadlockedRound=" << deadlockedRound << " (out of " << kMaxRounds << ")\n";
  REQUIRE(deadlockedRound == -1);
}

TEST_CASE("R5-1C: minimal 2-thread executeFence AB-BA deadlock with inline (empty-executor) Completion", "[r5-1c-execute-fence-minimal-deadlock]")
{
  constexpr int kMaxRounds = 200;
  int deadlockedRound = -1;

  for (int round = 0; round < kMaxRounds; ++round)
  {
    struct SharedCtx
    {
      std::shared_ptr<Runtime> rt;
      boost::asio::any_io_executor ioExec;
      std::atomic<bool> stopPoster {false};
      std::atomic<bool> startFlag {false};
      std::atomic<bool> shutdownDone {false};
      std::atomic<bool> posterDone {false};
    };

    auto ctx = std::make_shared<SharedCtx>();
    RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    ctx->rt = Runtime::create(opts);
    ctx->ioExec = ctx->rt->ioExecutor();

    std::thread poster(
      [ctx]() -> void
      {
        while (!ctx->startFlag.load(std::memory_order_acquire))
        {
        }
        auto localIo = ctx->ioExec;
        auto localRt = ctx->rt;
        while (!ctx->stopPoster.load(std::memory_order_acquire))
        {
          // Empty-executor Completion: drop handler runs directly inside ~Completion()
          Completion<int> comp(
            [localRt](Completion<int>::Result res) -> void
            {
              if (std::holds_alternative<Completion<int>::Error>(res) && std::get<Completion<int>::Error>(res).isDropped())
              {
                localRt->shutdown();
              }
            });
          boost::asio::post(localIo, [c = std::move(comp)]() mutable -> void { c.complete(1); });
        }
        ctx->posterDone.store(true, std::memory_order_release);
      });

    std::thread stopper(
      [ctx]() -> void
      {
        while (!ctx->startFlag.load(std::memory_order_acquire))
        {
        }
        std::this_thread::yield();
        ctx->rt->shutdown();
        ctx->shutdownDone.store(true, std::memory_order_release);
      });

    ctx->startFlag.store(true, std::memory_order_release);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {2};
    while (!ctx->shutdownDone.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
    }
    ctx->stopPoster.store(true, std::memory_order_release);

    const auto joinDeadline = std::chrono::steady_clock::now() + std::chrono::seconds {2};
    while ((!ctx->shutdownDone.load(std::memory_order_acquire) || !ctx->posterDone.load(std::memory_order_acquire)) && std::chrono::steady_clock::now() < joinDeadline)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
    }

    if (!ctx->shutdownDone.load(std::memory_order_acquire) || !ctx->posterDone.load(std::memory_order_acquire))
    {
      deadlockedRound = round;
      std::cerr << "[INFO r5-1c] DEADLOCK at round=" << round << " shutdownDone=" << ctx->shutdownDone.load() << " posterDone=" << ctx->posterDone.load() << "\n";
      stopper.detach();
      poster.detach();
      break;
    }

    stopper.join();
    poster.join();
    ctx->ioExec = boost::asio::any_io_executor {};
    ctx->rt.reset();
  }

  std::cerr << "[INFO r5-1c] deadlockedRound=" << deadlockedRound << " (out of " << kMaxRounds << ")\n";
  REQUIRE(deadlockedRound == -1);
}

TEST_CASE("R5-1B: concurrent multi-thread shutdown racing execute(), strand post, and cancelled steady_timers", "[r5-1b-concurrent-shutdown-execute-strand-timer]")
{
  constexpr int kRounds = 25;
  int leakedRounds = 0;
  int undroppedTotal = 0;
  int multiTotal = 0;

  for (int round = 0; round < kRounds; ++round)
  {
    std::weak_ptr<Runtime> weakRt;
    constexpr int kDirectCount = 400;
    auto directCounts = std::make_shared<std::vector<std::atomic<int>>>(kDirectCount);
    for (auto &c : *directCounts)
    {
      c.store(0, std::memory_order_relaxed);
    }

    {
      RuntimeOptions opts;
      opts.ioThreads = 2;
      opts.handlerThreads = 2;
      opts.blockingThreads = 1;
      auto rt = Runtime::create(opts);
      weakRt = rt;

      auto ioExec = rt->ioExecutor();
      auto handlerExec = rt->handlerExecutor();
      auto blockingExec = rt->blockingExecutor();
      auto strand = std::make_optional(boost::asio::make_strand(ioExec));

      std::vector<std::shared_ptr<boost::asio::steady_timer>> timers;
      for (int t = 0; t < 16; ++t)
      {
        auto timer = std::make_shared<boost::asio::steady_timer>(ioExec);
        timer->expires_after(std::chrono::hours {1});
        timer->async_wait([](const boost::system::error_code &) -> void {});
        timers.push_back(std::move(timer));
      }
      for (auto &timer : timers)
      {
        timer->cancel();
      }
      timers.clear();

      for (int i = 0; i < kDirectCount; ++i)
      {
        auto &pool = (i % 3 == 0) ? ioExec : ((i % 3 == 1) ? handlerExec : blockingExec);
        Completion<int> comp(handlerExec, [directCounts, i](Completion<int>::Result) -> void { (*directCounts)[static_cast<std::size_t>(i)].fetch_add(1, std::memory_order_acq_rel); });
        boost::asio::post(pool, [c = std::move(comp)]() mutable -> void { c.complete(1); });
      }

      std::atomic<bool> go {false};
      std::atomic<bool> stopPosters {false};
      std::atomic<int> dynPosted {0};
      std::atomic<int> dynDone {0};

      std::vector<std::thread> threads;
      for (int p = 0; p < 2; ++p)
      {
        threads.emplace_back(
          [&, p]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            while (!stopPosters.load(std::memory_order_acquire))
            {
              dynPosted.fetch_add(1, std::memory_order_acq_rel);
              Completion<int> comp(handlerExec, [&dynDone](Completion<int>::Result) -> void { dynDone.fetch_add(1, std::memory_order_acq_rel); });
              boost::asio::post((p == 0) ? ioExec : handlerExec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
            }
          });
      }
      threads.emplace_back(
        [&]() -> void
        {
          while (!go.load(std::memory_order_acquire))
          {
          }
          for (int k = 0; k < 200; ++k)
          {
            boost::asio::post(*strand, []() -> void {});
          }
        });

      std::vector<std::thread> stoppers;
      for (int s = 0; s < 4; ++s)
      {
        stoppers.emplace_back(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            rt->shutdown();
          });
      }

      go.store(true, std::memory_order_release);
      for (auto &s : stoppers)
      {
        s.join();
      }
      stopPosters.store(true, std::memory_order_release);
      for (auto &th : threads)
      {
        th.join();
      }

      strand.reset();
      ioExec = boost::asio::any_io_executor {};
      handlerExec = boost::asio::any_io_executor {};
      blockingExec = boost::asio::any_io_executor {};
      CHECK(dynDone.load(std::memory_order_acquire) == dynPosted.load(std::memory_order_acquire));
      rt.reset();
    }

    if (!weakRt.expired())
    {
      ++leakedRounds;
    }
    for (int i = 0; i < kDirectCount; ++i)
    {
      const int v = (*directCounts)[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
      if (v == 0)
      {
        ++undroppedTotal;
      }
      else if (v > 1)
      {
        ++multiTotal;
      }
    }
  }

  std::cerr << "[INFO r5-1b] leakedRounds=" << leakedRounds << "/" << kRounds << " undropped=" << undroppedTotal << " multi=" << multiTotal << "\n";
  CHECK(leakedRounds == 0);
  CHECK(undroppedTotal == 0);
  CHECK(multiTotal == 0);
}

// =============================================================================
// 2. Completion::tryCompleteInline() races & Router::stop() vs Runtime::shutdown()
// =============================================================================
TEST_CASE("R5-2A: Completion::tryCompleteInline() racing tryComplete(), drop(), and self-destruction", "[r5-2a-try-complete-inline-races]")
{
  SECTION("direct concurrent tryCompleteInline vs tryComplete + shutdown")
  {
    constexpr int kRounds = 40;
    constexpr int kN = 100;
    int zero = 0;
    int multi = 0;
    int leaked = 0;

    for (int r = 0; r < kRounds; ++r)
    {
      std::weak_ptr<Runtime> weakRt;
      auto counts = std::make_shared<std::vector<std::atomic<int>>>(kN);
      for (auto &c : *counts)
      {
        c.store(0, std::memory_order_relaxed);
      }

      {
        RuntimeOptions opts;
        opts.ioThreads = 1;
        opts.handlerThreads = 2;
        opts.blockingThreads = 1;
        auto rt = Runtime::create(opts);
        weakRt = rt;

        std::vector<std::shared_ptr<Completion<int>>> slots;
        slots.reserve(kN);
        for (int i = 0; i < kN; ++i)
        {
          slots.push_back(std::make_shared<Completion<int>>(
            rt->handlerExecutor(), [counts, i](Completion<int>::Result) -> void { (*counts)[static_cast<std::size_t>(i)].fetch_add(1, std::memory_order_acq_rel); }));
        }

        std::atomic<bool> go {false};
        std::thread tInline(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            for (int i = 0; i < kN; ++i)
            {
              if (i % 3 != 2)
              {
                static_cast<void>(slots[static_cast<std::size_t>(i)]->tryCompleteInline(i));
              }
            }
          });
        std::thread tAsync(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            for (int i = kN - 1; i >= 0; --i)
            {
              if (i % 3 != 1)
              {
                static_cast<void>(slots[static_cast<std::size_t>(i)]->tryComplete(i));
              }
            }
          });
        std::thread tShutdown(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            std::this_thread::yield();
            rt->shutdown();
          });

        go.store(true, std::memory_order_release);
        tInline.join();
        tAsync.join();
        tShutdown.join();
        slots.clear();
        rt.reset();
      }

      if (!weakRt.expired())
      {
        ++leaked;
      }
      for (int i = 0; i < kN; ++i)
      {
        const int v = (*counts)[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
        if (v == 0)
        {
          ++zero;
        }
        else if (v > 1)
        {
          ++multi;
        }
      }
    }

    std::cerr << "[INFO r5-2a-race] zero=" << zero << " multi=" << multi << " leaked=" << leaked << "\n";
    CHECK(zero == 0);
    CHECK(multi == 0);
    CHECK(leaked == 0);
  }

  SECTION("self-destroying Completion owner inside tryCompleteInline")
  {
    auto rt = Runtime::create();
    std::atomic<int> calls {0};
    auto owner = std::make_shared<std::optional<Completion<int>>>();
    owner->emplace(rt->handlerExecutor(),
                   [&owner, &calls](Completion<int>::Result res) -> void
                   {
                     calls.fetch_add(1, std::memory_order_acq_rel);
                     REQUIRE(std::holds_alternative<int>(res));
                     REQUIRE(std::get<int>(res) == 77);
                     owner->reset();
                   });
    CHECK((*owner)->tryCompleteInline(77));
    CHECK(calls.load(std::memory_order_acquire) == 1);
    rt->shutdown();
  }
}

TEST_CASE("R5-2B: Invariant 3 + ASan stack-use-after-scope when callback queued on callbackStrand_ before Runtime::shutdown() followed by Router::stop()",
          "[r5-2b-inv3-queued-cb-after-stop]")
{
  SECTION("manual runtime: dispatchResponse queues cb on callbackStrand_, then rt->shutdown(), then router->stop(), then local dies, then ~Router()")
  {
    auto rt = Runtime::manual();
    RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<Router>(rOpts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    std::atomic<int> cbCount {0};
    std::atomic<bool> stopReturned {false};
    std::atomic<int> lateFires {0};

    {
      volatile int localFlag = 0;
      router->sendRequest(RequestContext {},
                          makeReq(1),
                          {},
                          [&cbCount, &stopReturned, &lateFires, &localFlag](Response) -> void
                          {
                            localFlag = 42;
                            cbCount.fetch_add(1, std::memory_order_acq_rel);
                            if (stopReturned.load(std::memory_order_acquire))
                            {
                              lateFires.fetch_add(1, std::memory_order_acq_rel);
                            }
                          });
      static_cast<void>(rt->poll());
      REQUIRE(router->dispatchResponse(RequestContext {}, makeOk(1)));
      rt->shutdown();
      router->stop("stop-after-shutdown");
      stopReturned.store(true, std::memory_order_release);
      std::cerr << "[INFO r5-2b-manual] countAtStop=" << cbCount.load(std::memory_order_acquire) << "\n";
    }
    router.reset();
    std::cerr << "[INFO r5-2b-manual] countAfterDestroy=" << cbCount.load() << " lateFires=" << lateFires.load() << "\n";
    CHECK(cbCount.load() == 1);
    CHECK(lateFires.load() == 0);
  }

  SECTION("threaded runtime: callback queued behind active cb on callbackStrand_, then rt->shutdown(), then router->stop() returns before cb fires")
  {
    int lateRounds = 0;
    int totalLateFires = 0;
    for (int round = 0; round < 20; ++round)
    {
      RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = Runtime::create(opts);
      RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<Router>(rOpts);
      router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

      std::promise<void> inBlocker;
      std::promise<void> releaseBlocker;
      auto releaseFut = releaseBlocker.get_future().share();

      router->sendRequest(RequestContext {},
                          makeReq(1),
                          {},
                          [&inBlocker, releaseFut](Response) -> void
                          {
                            inBlocker.set_value();
                            releaseFut.wait();
                          });
      REQUIRE(router->dispatchResponse(RequestContext {}, makeOk(1)));
      REQUIRE(inBlocker.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

      std::atomic<int> cb2Count {0};
      std::atomic<bool> stopReturned {false};
      std::atomic<int> lateFires {0};

      {
        volatile int localFlag = 0;
        router->sendRequest(RequestContext {},
                            makeReq(2),
                            {},
                            [&cb2Count, &stopReturned, &lateFires, &localFlag](Response) -> void
                            {
                              localFlag = 99;
                              cb2Count.fetch_add(1, std::memory_order_acq_rel);
                              if (stopReturned.load(std::memory_order_acquire))
                              {
                                lateFires.fetch_add(1, std::memory_order_acq_rel);
                              }
                            });
        REQUIRE(router->dispatchResponse(RequestContext {}, makeOk(2)));

        std::thread sd([&]() -> void { rt->shutdown(); });
        std::this_thread::sleep_for(std::chrono::milliseconds {2});
        releaseBlocker.set_value();
        sd.join();

        router->stop("stop-after-rt-sd");
        stopReturned.store(true, std::memory_order_release);
      }

      router.reset();
      if (lateFires.load(std::memory_order_acquire) > 0)
      {
        ++lateRounds;
        totalLateFires += lateFires.load(std::memory_order_acquire);
        break;
      }
    }
    std::cerr << "[INFO r5-2b-threaded] lateRounds=" << lateRounds << " totalLateFires=" << totalLateFires << "\n";
    CHECK(lateRounds == 0);
    CHECK(totalLateFires == 0);
  }

  SECTION("threaded runtime: throwing ResponseCallback delivered via tryCompleteInline after rt->shutdown() reports to ErrorReporter")
  {
    RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = Runtime::create(opts);

    std::atomic<int> errorReports {0};
    RouterOptions rOpts;
    rOpts.runtime = rt;
    rOpts.errorReporter = [&errorReports](const mcp::sdk::ErrorEvent &) -> void { errorReports.fetch_add(1, std::memory_order_acq_rel); };
    auto router = std::make_shared<Router>(rOpts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    router->sendRequest(RequestContext {}, makeReq(1), {}, [](Response) -> void { throw std::runtime_error("cb-boom"); });
    rt->shutdown();
    router->stop("post-sd");
    std::cerr << "[INFO r5-2b-reporter] errorReports=" << errorReports.load() << "\n";
    CHECK(errorReports.load() == 1);
  }
}

TEST_CASE("R5-2C: Router::stop() racing Runtime::shutdown() mid-completeStoppedOutboundBatch fires callbacks after stop() returns",
          "[r5-2c-stop-races-shutdown-mid-batch]")
{
  int lateRounds = 0;
  int totalLateFires = 0;

  for (int round = 0; round < 30; ++round)
  {
    RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = Runtime::create(opts);
    RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<Router>(rOpts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

    std::promise<void> inBlocker;
    std::promise<void> releaseBlocker;
    auto releaseFut = releaseBlocker.get_future().share();
    router->sendRequest(RequestContext {},
                        makeReq(1),
                        {},
                        [&inBlocker, releaseFut](Response) -> void
                        {
                          inBlocker.set_value();
                          releaseFut.wait();
                        });
    REQUIRE(router->dispatchResponse(RequestContext {}, makeOk(1)));
    REQUIRE(inBlocker.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    std::atomic<bool> stopReturned {false};
    std::atomic<int> lateFires {0};

    {
      volatile int localFlag = 0;
      for (int id = 2; id <= 21; ++id)
      {
        router->sendRequest(RequestContext {},
                            makeReq(id),
                            {},
                            [&stopReturned, &lateFires, &localFlag](Response) -> void
                            {
                              localFlag = 123;
                              if (stopReturned.load(std::memory_order_acquire))
                              {
                                lateFires.fetch_add(1, std::memory_order_acq_rel);
                              }
                            });
      }

      std::thread tStop([&]() -> void { router->stop("racing-stop"); });
      std::this_thread::sleep_for(std::chrono::milliseconds {5});

      std::thread tSd([&]() -> void { rt->shutdown(); });
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
      releaseBlocker.set_value();

      tStop.join();
      tSd.join();
      stopReturned.store(true, std::memory_order_release);
    }

    router.reset();
    if (lateFires.load(std::memory_order_acquire) > 0)
    {
      ++lateRounds;
      totalLateFires += lateFires.load(std::memory_order_acquire);
      break;
    }
  }

  std::cerr << "[INFO r5-2c] lateRounds=" << lateRounds << " totalLateFires=" << totalLateFires << "\n";
  CHECK(lateRounds == 0);
  CHECK(totalLateFires == 0);
}

// =============================================================================
// 3. PostStopDelivery RAII drop-guard under concurrent stop + shutdown + reentrancy
// =============================================================================
TEST_CASE("R5-3A: PostStopDelivery concurrent storm and re-entrant stop/wait/destroy", "[r5-3a-post-stop-delivery]")
{
  SECTION("concurrent post-stop sendRequest(cb) storm racing Runtime::shutdown()")
  {
    constexpr int kRounds = 25;
    int missed = 0;
    int dupes = 0;
    int leaked = 0;

    for (int round = 0; round < kRounds; ++round)
    {
      std::weak_ptr<Runtime> weakRt;
      constexpr int kPerThread = 40;
      constexpr int kThreads = 4;
      constexpr int kTotal = kPerThread * kThreads;
      auto counts = std::make_shared<std::vector<std::atomic<int>>>(kTotal);
      for (auto &c : *counts)
      {
        c.store(0, std::memory_order_relaxed);
      }

      {
        RuntimeOptions opts;
        opts.ioThreads = 2;
        opts.handlerThreads = 2;
        opts.blockingThreads = 1;
        auto rt = Runtime::create(opts);
        weakRt = rt;
        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);
        router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
        router->stop("already-stopped");

        std::atomic<bool> go {false};
        std::vector<std::thread> senders;
        for (int t = 0; t < kThreads; ++t)
        {
          senders.emplace_back(
            [&, t]() -> void
            {
              while (!go.load(std::memory_order_acquire))
              {
              }
              for (int i = 0; i < kPerThread; ++i)
              {
                const int idx = (t * kPerThread) + i;
                router->sendRequest(RequestContext {},
                                    makeReq(1000 + idx),
                                    {},
                                    [counts, idx](Response) -> void { (*counts)[static_cast<std::size_t>(idx)].fetch_add(1, std::memory_order_acq_rel); });
              }
            });
        }
        std::thread sd(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            std::this_thread::yield();
            rt->shutdown();
          });

        go.store(true, std::memory_order_release);
        for (auto &s : senders)
        {
          s.join();
        }
        sd.join();
        router.reset();
        rt.reset();
      }

      if (!weakRt.expired())
      {
        ++leaked;
      }
      for (int i = 0; i < kTotal; ++i)
      {
        const int v = (*counts)[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
        if (v == 0)
        {
          ++missed;
        }
        else if (v > 1)
        {
          ++dupes;
        }
      }
    }

    std::cerr << "[INFO r5-3a-storm] missed=" << missed << " dupes=" << dupes << " leaked=" << leaked << "\n";
    CHECK(missed == 0);
    CHECK(dupes == 0);
    CHECK(leaked == 0);
  }

  SECTION("re-entrant stop(), waitForActiveCallbacks(), and ~Router() (last owner of Runtime!) from inside PostStopDelivery on callbackStrand_")
  {
    RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 2;
    opts.blockingThreads = 1;
    auto rt = Runtime::create(opts);
    RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<Router>(rOpts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
    router->stop("initial-stop");

    rt.reset();

    std::promise<void> done;
    auto doneFut = done.get_future();
    std::atomic<int> calls {0};
    router->sendRequest(RequestContext {},
                        makeReq(2),
                        {},
                        [&router, &calls, &done](Response) -> void
                        {
                          calls.fetch_add(1, std::memory_order_acq_rel);
                          router->stop("reentrant-stop");
                          router->waitForActiveCallbacks();
                          router.reset();
                          done.set_value();
                        });

    REQUIRE(doneFut.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    CHECK(calls.load(std::memory_order_acquire) == 1);
    auto reap = Runtime::create();
    reap->shutdown();
    reap.reset();
  }

  SECTION("re-entrant stop(), waitForActiveCallbacks(), and ~Router() from inside inline PostStopDelivery after rt->shutdown()")
  {
    auto rt = Runtime::create();
    RouterOptions rOpts;
    rOpts.runtime = rt;
    auto router = std::make_shared<Router>(rOpts);
    router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
    router->stop("initial-stop");
    rt->shutdown();

    std::atomic<int> calls {0};
    router->sendRequest(RequestContext {},
                        makeReq(3),
                        {},
                        [&router, &calls](Response) -> void
                        {
                          calls.fetch_add(1, std::memory_order_acq_rel);
                          router->stop("reentrant-post-sd");
                          router->waitForActiveCallbacks();
                          router.reset();
                        });
    CHECK(calls.load(std::memory_order_acquire) == 1);
    CHECK(router == nullptr);
  }
}

TEST_CASE("R5-3C: threaded PostStopDelivery trapped on callbackStrand_ after rt->shutdown() fires during ~Router() after waitForActiveCallbacks()",
          "[r5-3c-post-stop-threaded-trapped-uaf]")
{
  RuntimeOptions opts;
  opts.ioThreads = 1;
  opts.handlerThreads = 2;
  opts.blockingThreads = 1;
  auto rt = Runtime::create(opts);
  RouterOptions rOpts;
  rOpts.runtime = rt;
  auto router = std::make_shared<Router>(rOpts);
  router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

  // Occupy callbackStrand_ with req1 callback
  std::promise<void> inCb1;
  std::promise<void> releaseCb1;
  auto releaseCb1Fut = releaseCb1.get_future().share();
  router->sendRequest(RequestContext {},
                      makeReq(1),
                      {},
                      [&inCb1, releaseCb1Fut](Response) -> void
                      {
                        inCb1.set_value();
                        releaseCb1Fut.wait();
                      });
  REQUIRE(router->dispatchResponse(RequestContext {}, makeOk(1)));
  REQUIRE(inCb1.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

  // Start router->stop() so outboundAdmissionScope_ closes while callbackStrand_ is occupied
  std::thread tStop([&]() -> void { router->stop("stop-1"); });
  std::this_thread::sleep_for(std::chrono::milliseconds {10});

  std::atomic<int> cbCount {0};
  std::atomic<bool> waitReturned {false};
  std::atomic<int> lateFires {0};

  {
    volatile int localFlag = 0;
    // Post-stop sendRequest queues PostStopDelivery onto callbackStrand_ behind cb1
    router->sendRequest(RequestContext {},
                        makeReq(2),
                        {},
                        [&cbCount, &waitReturned, &lateFires, &localFlag](Response) -> void
                        {
                          localFlag = 55;
                          cbCount.fetch_add(1, std::memory_order_acq_rel);
                          if (waitReturned.load(std::memory_order_acquire))
                          {
                            lateFires.fetch_add(1, std::memory_order_acq_rel);
                          }
                        });

    // Shut down runtime while cb1 is still running; release cb1 so worker exits before PostStopDelivery runs
    std::thread tSd([&]() -> void { rt->shutdown(); });
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
    releaseCb1.set_value();
    tSd.join();
    tStop.join();

    router->waitForActiveCallbacks();
    router->stop("stop-2");
    waitReturned.store(true, std::memory_order_release);
    std::cerr << "[INFO r5-3c] countAtWait=" << cbCount.load() << "\n";
  }
  router.reset();
  std::cerr << "[INFO r5-3c] countAfterDestroy=" << cbCount.load() << " lateFires=" << lateFires.load() << "\n";
  CHECK(cbCount.load() == 1);
  CHECK(lateFires.load() == 0);
}

// =============================================================================
// 4. postShutdownInboundGate_ + postShutdownOutboundActive_ / postShutdownInboundActive_
// =============================================================================
TEST_CASE("R5-4: postShutdown gates and re-entrancy guards under concurrent stop/shutdown/dispatchInbound/abortAllInbound/waitForActiveCallbacks",
          "[r5-4-post-shutdown-gates]")
{
  SECTION("A: re-entrant stop/wait/abortAllInbound/destroy from inside inline outbound callback during post-shutdown stop() with concurrent stopper")
  {
    for (int round = 0; round < 10; ++round)
    {
      RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = Runtime::create(opts);
      std::weak_ptr<Runtime> weakRt = rt;

      std::vector<Responder> stash;
      std::mutex stashMu;
      std::atomic<int> out1Calls {0};
      std::atomic<int> out2Calls {0};
      std::atomic<int> inCalls {0};
      std::atomic<bool> out1Done {false};
      std::atomic<bool> stopper2Early {false};

      {
        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);
        router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

        std::promise<void> inReady;
        std::atomic<bool> inOnce {false};
        router->registerAsyncRequestHandler("hold",
                                            [&](const RequestContext &, const Request &, Responder r) -> void
                                            {
                                              {
                                                const std::scoped_lock lk(stashMu);
                                                stash.push_back(std::move(r));
                                              }
                                              if (!inOnce.exchange(true))
                                              {
                                                inReady.set_value();
                                              }
                                            });

        std::promise<void> inOut1;
        std::promise<void> releaseOut1;
        auto releaseOut1Fut = releaseOut1.get_future().share();
        auto routerForT2 = router;

        router->sendRequest(RequestContext {},
                            makeReq(1),
                            {},
                            [&](Response) -> void
                            {
                              out1Calls.fetch_add(1, std::memory_order_acq_rel);
                              inOut1.set_value();
                              releaseOut1Fut.wait();
                              router->stop("reentrant-from-out1");
                              router->stopOutboundRequests("reentrant-out-only");
                              static_cast<void>(router->abortAllInboundRequests("reentrant-in"));
                              router->waitForActiveCallbacks();
                              router.reset();
                              out1Done.store(true, std::memory_order_release);
                            });
        router->sendRequest(RequestContext {}, makeReq(2), {}, [&out2Calls](Response) -> void { out2Calls.fetch_add(1, std::memory_order_acq_rel); });

        Completion<Response> inComp(rt->handlerExecutor(), [&inCalls](Completion<Response>::Result) -> void { inCalls.fetch_add(1, std::memory_order_acq_rel); });
        router->dispatchInbound(RequestContext {}, makeReq(10, "hold"), std::move(inComp));
        REQUIRE(inReady.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

        rt->shutdown();

        std::thread t1([&]() -> void { router->stop("outer-1"); });
        REQUIRE(inOut1.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

        std::thread t2(
          [&]() -> void
          {
            routerForT2->stop("concurrent-2");
            if (!out1Done.load(std::memory_order_acquire) || out2Calls.load(std::memory_order_acquire) != 1 || inCalls.load(std::memory_order_acquire) != 1)
            {
              stopper2Early.store(true, std::memory_order_release);
            }
            routerForT2.reset();
          });

        std::this_thread::sleep_for(std::chrono::milliseconds {20});
        releaseOut1.set_value();
        t1.join();
        t2.join();
        stash.clear();
        rt.reset();
      }

      CHECK(out1Calls.load() == 1);
      CHECK(out2Calls.load() == 1);
      CHECK(inCalls.load() == 1);
      CHECK_FALSE(stopper2Early.load());
      CHECK(weakRt.expired());
    }
  }

  SECTION("B: re-entrant stop/wait/destroy from inside inline sweepInboundOnStrand() with concurrent stopper")
  {
    for (int round = 0; round < 10; ++round)
    {
      RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = Runtime::create(opts);
      std::weak_ptr<Runtime> weakRt = rt;

      std::vector<Responder> stash;
      std::mutex stashMu;
      std::atomic<int> in1Calls {0};
      std::atomic<int> in2Calls {0};
      std::atomic<bool> in1Done {false};
      std::atomic<bool> stopper2Early {false};

      {
        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);
        auto routerForT2 = router;

        std::promise<void> bothReady;
        std::atomic<int> readyCount {0};
        router->registerAsyncRequestHandler("hold",
                                            [&](const RequestContext &, const Request &, Responder r) -> void
                                            {
                                              {
                                                const std::scoped_lock lk(stashMu);
                                                stash.push_back(std::move(r));
                                              }
                                              if (readyCount.fetch_add(1, std::memory_order_acq_rel) == 1)
                                              {
                                                bothReady.set_value();
                                              }
                                            });

        std::promise<void> inSweep1;
        std::promise<void> releaseSweep1;
        auto releaseSweep1Fut = releaseSweep1.get_future().share();
        std::atomic<bool> firstEntered {false};

        auto makeInHandler = [&](std::atomic<int> &counter)
        {
          return [&](Completion<Response>::Result) -> void
          {
            counter.fetch_add(1, std::memory_order_acq_rel);
            if (!firstEntered.exchange(true, std::memory_order_acq_rel))
            {
              inSweep1.set_value();
              releaseSweep1Fut.wait();
              router->stop("reentrant-from-inbound");
              router->waitForActiveCallbacks();
              router.reset();
              in1Done.store(true, std::memory_order_release);
            }
          };
        };

        router->dispatchInbound(RequestContext {}, makeReq(1, "hold"), Completion<Response>(rt->handlerExecutor(), makeInHandler(in1Calls)));
        router->dispatchInbound(RequestContext {}, makeReq(2, "hold"), Completion<Response>(rt->handlerExecutor(), makeInHandler(in2Calls)));
        REQUIRE(bothReady.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

        rt->shutdown();

        std::thread t1([&]() -> void { router->stop("outer-1"); });
        REQUIRE(inSweep1.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

        std::thread t2(
          [&]() -> void
          {
            routerForT2->stop("concurrent-2");
            if (!in1Done.load(std::memory_order_acquire) || in1Calls.load(std::memory_order_acquire) != 1 || in2Calls.load(std::memory_order_acquire) != 1)
            {
              stopper2Early.store(true, std::memory_order_release);
            }
            routerForT2.reset();
          });

        std::this_thread::sleep_for(std::chrono::milliseconds {20});
        releaseSweep1.set_value();
        t1.join();
        t2.join();
        stash.clear();
        rt.reset();
      }

      CHECK(in1Calls.load() == 1);
      CHECK(in2Calls.load() == 1);
      CHECK_FALSE(stopper2Early.load());
      CHECK(weakRt.expired());
    }
  }

  SECTION("C: chaos storm — dispatchInbound + abortAllInboundRequests + waitForActiveCallbacks + 3x Router::stop() + Runtime::shutdown()")
  {
    int leaked = 0;
    for (int round = 0; round < 30; ++round)
    {
      std::weak_ptr<Runtime> weakRt;
      std::vector<Responder> stash;
      std::mutex stashMu;
      {
        RuntimeOptions opts;
        opts.ioThreads = 2;
        opts.handlerThreads = 2;
        opts.blockingThreads = 1;
        auto rt = Runtime::create(opts);
        weakRt = rt;

        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);
        router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
        router->registerAsyncRequestHandler("hold",
                                            [&](const RequestContext &, const Request &, Responder r) -> void
                                            {
                                              const std::scoped_lock lk(stashMu);
                                              stash.push_back(std::move(r));
                                            });

        std::atomic<bool> go {false};
        std::atomic<bool> stopWork {false};
        std::atomic<int> inDispatched {0};
        std::atomic<int> inCompleted {0};

        std::thread tInbound(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            int id = 1;
            while (!stopWork.load(std::memory_order_acquire))
            {
              inDispatched.fetch_add(1, std::memory_order_acq_rel);
              Completion<Response> comp(rt->handlerExecutor(), [&inCompleted](Completion<Response>::Result) -> void { inCompleted.fetch_add(1, std::memory_order_acq_rel); });
              router->dispatchInbound(RequestContext {}, makeReq(id++, "hold"), std::move(comp));
            }
          });
        std::thread tAbort(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            while (!stopWork.load(std::memory_order_acquire))
            {
              static_cast<void>(router->abortAllInboundRequests("abort-storm"));
              router->waitForActiveCallbacks();
            }
          });
        std::vector<std::thread> stoppers;
        for (int s = 0; s < 3; ++s)
        {
          stoppers.emplace_back(
            [&, s]() -> void
            {
              while (!go.load(std::memory_order_acquire))
              {
              }
              std::this_thread::sleep_for(std::chrono::milliseconds {s});
              router->stop("stop-" + std::to_string(s));
            });
        }
        std::thread tSd(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
            rt->shutdown();
          });

        go.store(true, std::memory_order_release);
        tSd.join();
        for (auto &s : stoppers)
        {
          s.join();
        }
        stopWork.store(true, std::memory_order_release);
        tInbound.join();
        tAbort.join();
        router->stop("final");
        stash.clear();
        router.reset();
        rt.reset();
        CHECK(inCompleted.load(std::memory_order_acquire) == inDispatched.load(std::memory_order_acquire));
      }
      if (!weakRt.expired())
      {
        ++leaked;
      }
    }
    std::cerr << "[INFO r5-4c] leaked=" << leaked << "/30\n";
    CHECK(leaked == 0);
  }

  SECTION("D: Thread 1 passes stopOutboundAndDrain before rt->shutdown(), then races Thread 2 post-shutdown stop() on outboundStopReason_ & inbound sweep")
  {
    for (int round = 0; round < 15; ++round)
    {
      RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 2;
      opts.blockingThreads = 1;
      auto rt = Runtime::create(opts);
      RouterOptions rOpts;
      rOpts.runtime = rt;
      auto router = std::make_shared<Router>(rOpts);
      router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});

      std::vector<Responder> stash;
      std::mutex stashMu;
      std::promise<void> inReady;
      std::atomic<bool> inOnce {false};
      router->registerAsyncRequestHandler("hold",
                                          [&](const RequestContext &, const Request &, Responder r) -> void
                                          {
                                            {
                                              const std::scoped_lock lk(stashMu);
                                              stash.push_back(std::move(r));
                                            }
                                            if (!inOnce.exchange(true))
                                            {
                                              inReady.set_value();
                                            }
                                          });

      auto inDone = std::make_shared<std::atomic<int>>(0);
      router->dispatchInbound(RequestContext {},
                              makeReq(2, "hold"),
                              Completion<Response>(rt->handlerExecutor(), [inDone](Completion<Response>::Result) -> void { inDone->fetch_add(1, std::memory_order_acq_rel); }));
      REQUIRE(inReady.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

      std::promise<void> cbEntered;
      std::promise<void> releaseCb;
      auto releaseCbFut = releaseCb.get_future().share();
      router->sendRequest(RequestContext {},
                          makeReq(1),
                          {},
                          [&cbEntered, releaseCbFut](Response) -> void
                          {
                            cbEntered.set_value();
                            releaseCbFut.wait();
                          });
      REQUIRE(router->dispatchResponse(RequestContext {}, makeOk(1)));
      REQUIRE(cbEntered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

      std::thread t1([&]() -> void { router->stop("stop-t1-before-sd"); });
      std::this_thread::sleep_for(std::chrono::milliseconds {5});

      std::thread tSd([&]() -> void { rt->shutdown(); });
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
      releaseCb.set_value();
      tSd.join();

      std::thread t2([&]() -> void { router->stop("stop-t2-after-sd-long-reason-string-exceeding-sso"); });
      t1.join();
      t2.join();
      stash.clear();
      CHECK(inDone->load(std::memory_order_acquire) == 1);
    }
  }
}

// =============================================================================
// 5. invokeOnProtocolStrandSync with Core *self across concurrent stop / ~Router / shutdown
// =============================================================================
TEST_CASE("R5-5: invokeOnProtocolStrandSync Core* safety and zero leaks across all callers during stop / ~Router / shutdown", "[r5-5-invoke-sync-core-ptr]")
{
  SECTION("A: all public callers racing Runtime::shutdown() + Router::stop() -> zero UAF, zero leaks")
  {
    constexpr int kRounds = 25;
    int leakedRt = 0;
    int leakedRouter = 0;

    for (int round = 0; round < kRounds; ++round)
    {
      std::weak_ptr<Runtime> weakRt;
      std::weak_ptr<Router> weakRouter;
      {
        RuntimeOptions opts;
        opts.ioThreads = 2;
        opts.handlerThreads = 2;
        opts.blockingThreads = 1;
        auto rt = Runtime::create(opts);
        weakRt = rt;

        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);
        weakRouter = router;
        router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
        router->registerAsyncRequestHandler("echo", [](const RequestContext &, const Request &req, Responder resp) -> void { static_cast<void>(resp.respond(makeOk(std::get<std::int64_t>(req.id)))); });

        std::atomic<bool> go {false};
        std::atomic<bool> done {false};
        std::atomic<std::int64_t> seq {1};

        std::thread tMut(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            while (!done.load(std::memory_order_acquire))
            {
              router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
              router->registerNotificationHandler("n", [](const RequestContext &, const Notification &) -> void {});
              static_cast<void>(router->unregisterHandler("n"));
              static_cast<void>(router->abortInFlightRequest(RequestId {std::int64_t {999999}}, "no"));
              static_cast<void>(router->abortAllInFlightRequests("all-out"));
              static_cast<void>(router->abortAllInboundRequests("all-in"));
            }
          });
        std::thread tSend(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            while (!done.load(std::memory_order_acquire))
            {
              const auto id = seq.fetch_add(1, std::memory_order_relaxed);
              Notification notif;
              notif.method = "n";
              router->sendNotification(RequestContext {}, notif);
              router->dispatchNotification(RequestContext {}, notif);
              static_cast<void>(router->dispatchResponse(RequestContext {}, makeOk(id)));
              static_cast<void>(router->emitProgress(RequestContext {}, RequestId {id}, 1.0));
              auto fut = router->dispatchRequest(RequestContext {}, makeReq(id, "echo"));
              Completion<Response> comp(rt->handlerExecutor(), [](Completion<Response>::Result) -> void {});
              router->asyncSendRequest(RequestContext {}, makeReq(id + 1000000), {}, std::move(comp));
              static_cast<void>(fut);
            }
          });
        std::thread tStop(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
            router->stop("race-stop");
          });
        std::thread tSd(
          [&]() -> void
          {
            while (!go.load(std::memory_order_acquire))
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
            rt->shutdown();
          });

        go.store(true, std::memory_order_release);
        tSd.join();
        tStop.join();
        done.store(true, std::memory_order_release);
        tMut.join();
        tSend.join();

        router.reset();
        rt.reset();
      }
      if (!weakRouter.expired())
      {
        ++leakedRouter;
      }
      if (!weakRt.expired())
      {
        ++leakedRt;
      }
    }

    std::cerr << "[INFO r5-5a] leakedRouter=" << leakedRouter << "/" << kRounds << " leakedRt=" << leakedRt << "/" << kRounds << "\n";
    CHECK(leakedRouter == 0);
    CHECK(leakedRt == 0);
  }

  SECTION("B: destroy Router immediately after invokeOnProtocolStrandSync abandons while protocolStrand_ is blocked and then rt->shutdown() runs")
  {
    constexpr int kRounds = 20;
    int leaked = 0;

    for (int round = 0; round < kRounds; ++round)
    {
      std::weak_ptr<Runtime> weakRt;
      {
        RuntimeOptions opts;
        opts.ioThreads = 1;
        opts.handlerThreads = 1;
        opts.blockingThreads = 1;
        auto rt = Runtime::create(opts);
        weakRt = rt;
        RouterOptions rOpts;
        rOpts.runtime = rt;
        auto router = std::make_shared<Router>(rOpts);

        std::promise<void> ioPinned;
        std::promise<void> releaseIo;
        auto releaseIoFut = releaseIo.get_future().share();
        boost::asio::post(rt->ioExecutor(),
                          [&ioPinned, releaseIoFut]() -> void
                          {
                            ioPinned.set_value();
                            releaseIoFut.wait();
                          });
        REQUIRE(ioPinned.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

        std::vector<std::thread> callers;
        for (int c = 0; c < 4; ++c)
        {
          callers.emplace_back(
            [&router, c]() -> void
            {
              if (c == 0)
              {
                router->setOutboundMessageSender([](const RequestContext &, const Message &) -> void {});
              }
              else if (c == 1)
              {
                router->registerNotificationHandler("m", [](const RequestContext &, const Notification &) -> void {});
              }
              else if (c == 2)
              {
                static_cast<void>(router->dispatchResponse(RequestContext {}, makeOk(c)));
              }
              else
              {
                static_cast<void>(router->abortAllInFlightRequests("ab"));
              }
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds {10});

        std::thread sd([&]() -> void { rt->shutdown(); });
        std::this_thread::sleep_for(std::chrono::milliseconds {5});
        releaseIo.set_value();
        sd.join();

        for (auto &th : callers)
        {
          th.join();
        }
        router.reset();
        rt.reset();
      }
      if (!weakRt.expired())
      {
        ++leaked;
      }
    }
    std::cerr << "[INFO r5-5b] leaked=" << leaked << "/" << kRounds << "\n";
    CHECK(leaked == 0);
  }
}
