#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  include <process.h>
#else
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include <boost/asio/post.hpp>
#include <boost/asio/prefer.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/runtime/runtime.hpp>

#if !defined(_WIN32)
extern char **environ;  // POSIX global; Darwin's <unistd.h> leaves it undeclared in C++ mode
#endif
namespace
{

#if !defined(_WIN32)
auto childEnvWithoutReportKeys() -> std::vector<char *>
{
  // ctest arms Catch2's Bazel JUnit writer through these keys; a child reports its
  // outcome as an exit code only, and the writer racing a child exit(0) from a handler
  // thread is the SIGSEGV every lane showed since pipeline 32686. Strip the keys from
  // the child's environment so the child never arms the writer.
  static const char *const drop[] = {"BAZEL_TEST", "XML_OUTPUT_FILE"};
  std::vector<char *> envp;
  for (char **entry = environ; *entry != nullptr; ++entry)
  {
    const std::string_view name {*entry};
    bool dropped = false;
    for (const char *key : drop)
    {
      const auto keyLength = std::char_traits<char>::length(key);
      if (name.size() > keyLength && name[keyLength] == '=' && name.compare(0, keyLength, key) == 0)
      {
        dropped = true;
        break;
      }
    }
    if (!dropped)
    {
      envp.push_back(*entry);
    }
  }
  envp.push_back(nullptr);
  return envp;
}
#endif

auto runChildTestCase(const char *tagSelector) -> int
{
#if defined(_WIN32)
  const char *const args[] = {MCP_TEST_RUNTIME_SELF_PATH, tagSelector, nullptr};
  const intptr_t rc = ::_spawnv(_P_WAIT, MCP_TEST_RUNTIME_SELF_PATH, args);
  return static_cast<int>(rc);
#else
  const pid_t pid = ::fork();
  if (pid < 0)
  {
    return -1;
  }
  if (pid == 0)
  {
    char *const argv[] = {
      const_cast<char *>(MCP_TEST_RUNTIME_SELF_PATH),
      const_cast<char *>(tagSelector),
      nullptr,
    };
    auto envp = childEnvWithoutReportKeys();
    ::execve(MCP_TEST_RUNTIME_SELF_PATH, argv, envp.data());
    _exit(127);
  }

  int status = 0;
  if (::waitpid(pid, &status, 0) != pid)
  {
    return -1;
  }
  if (!WIFEXITED(status))
  {
    return 128 + WTERMSIG(status);
  }
  return WEXITSTATUS(status);
#endif
}

auto runScriptedManualSequence() -> std::vector<int>
{
  auto runtime = mcp::runtime::Runtime::manual();
  auto strandA = boost::asio::make_strand(runtime->ioExecutor());
  auto strandB = boost::asio::make_strand(runtime->handlerExecutor());

  std::vector<int> trace;
  trace.reserve(6);

  boost::asio::post(strandA,
                    [&, strandB]() -> void
                    {
                      trace.push_back(1);
                      boost::asio::post(strandB, [&]() -> void { trace.push_back(4); });
                    });

  boost::asio::post(strandB,
                    [&, strandA]() -> void
                    {
                      trace.push_back(2);
                      boost::asio::post(strandA, [&]() -> void { trace.push_back(5); });
                    });

  boost::asio::post(runtime->blockingExecutor(),
                    [&]() -> void
                    {
                      trace.push_back(3);
                      boost::asio::post(runtime->ioExecutor(), [&]() -> void { trace.push_back(6); });
                    });

  while (runtime->runOne() > 0)
  {
  }
  return trace;
}

}  // namespace

TEST_CASE("[cm-runtime-child-pending]", "[.][cm-runtime-child-pending]")
{
  auto runtime = mcp::runtime::Runtime::shared();
  auto timer = std::make_shared<boost::asio::steady_timer>(runtime->ioExecutor());
  timer->expires_after(std::chrono::seconds {60});
  timer->async_wait([timer](const boost::system::error_code &) -> void {});

  // Keep queued work pending in the runtime right through normal process exit.
  struct Reposter : std::enable_shared_from_this<Reposter>
  {
    std::shared_ptr<mcp::runtime::Runtime> rt;
    std::promise<void> started;
    bool notified = false;

    auto step() -> void
    {
      if (!notified)
      {
        notified = true;
        started.set_value();
      }
      if (!rt->isShutdown())
      {
        auto self = shared_from_this();
        boost::asio::post(rt->handlerExecutor(), [self]() -> void { self->step(); });
      }
    }
  };

  auto reposter = std::make_shared<Reposter>();
  reposter->rt = runtime;
  auto startedFuture = reposter->started.get_future();
  boost::asio::post(runtime->handlerExecutor(), [reposter]() -> void { reposter->step(); });
  REQUIRE(startedFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
}

TEST_CASE("[cm-runtime-child-exit]", "[.][cm-runtime-child-exit]")
{
  auto runtime = mcp::runtime::Runtime::shared();
  auto timer = std::make_shared<boost::asio::steady_timer>(runtime->ioExecutor());
  timer->expires_after(std::chrono::seconds {60});
  timer->async_wait([timer](const boost::system::error_code &) -> void {});

  // Exit ticket: the handler thread takes it to end the process with status 0. The promise
  // is never fulfilled: the wait only keeps the child inside the test case while exit(0)
  // is in flight. If the wait expires, the test case disarms the ticket, so a handler
  // thread starved past the wait cannot call exit(0) during static destruction (the
  // SIGSEGV loaded CI hosts showed in pipelines 32686 through 32699).
  auto exitTicket = std::make_shared<std::atomic<int>>(0);
  boost::asio::post(runtime->handlerExecutor(),
                    [exitTicket]() -> void
                    {
                      int armed = 0;
                      if (exitTicket->compare_exchange_strong(armed, 1))
                      {
                        std::exit(0);
                      }
                    });
  std::promise<void> done;
  auto future = done.get_future();
  static_cast<void>(future.wait_for(std::chrono::seconds {15}));
  int armed = 0;
  static_cast<void>(exitTicket->compare_exchange_strong(armed, 2));
}

TEST_CASE("runtime: runOne on a manual runtime runs exactly one callable", "[concurrency][cm][CM-P-007]")
{
  auto runtime = mcp::runtime::Runtime::manual();
  REQUIRE(runtime->isManual());

  int counter = 0;
  boost::asio::post(runtime->ioExecutor(), [&]() -> void { counter += 1; });
  boost::asio::post(runtime->handlerExecutor(), [&]() -> void { counter += 10; });
  boost::asio::post(runtime->blockingExecutor(), [&]() -> void { counter += 100; });

  CHECK(counter == 0);
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 1);
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 11);
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 111);
  CHECK(runtime->runOne() == 0);

  boost::asio::steady_timer unexpiredTimer(runtime->ioExecutor(), std::chrono::seconds {60});
  unexpiredTimer.async_wait([&](const boost::system::error_code &) -> void { counter += 1000; });
  CHECK(runtime->runOne() == 0);
  unexpiredTimer.cancel();
  CHECK(runtime->runOne() == 1);
  CHECK(counter == 1111);
}

TEST_CASE("runtime: a scripted sequence on a manual runtime is reproducible", "[concurrency][cm][CM-P-008]")
{
  const std::vector<int> baseline = runScriptedManualSequence();
  REQUIRE(baseline.size() == 6);

  for (int iteration = 0; iteration < 1000; ++iteration)
  {
    REQUIRE(runScriptedManualSequence() == baseline);
  }
}

TEST_CASE("runtime: the shared runtime is destroyed at process exit with work pending", "[concurrency][cm][CM-P-009]")
{
  REQUIRE(runChildTestCase("[cm-runtime-child-pending]") == 0);
}

TEST_CASE("runtime: exit from a handler thread ends the process with status 0", "[concurrency][cm][CM-P-010]")
{
  REQUIRE(runChildTestCase("[cm-runtime-child-exit]") == 0);
}

TEST_CASE("runtime: the last reference to a private runtime is dropped on one of its own threads", "[concurrency][cm][CM-P-011]")
{
  // The promise lives on the heap so a late set_value() from the handler thread can never
  // write into a destroyed stack object; the wait is a latency budget, not a hang guard.
  auto handlerCompleted = std::make_shared<std::promise<void>>();
  auto completedFuture = handlerCompleted->get_future();

  {
    auto runtime = mcp::runtime::Runtime::create();
    // Fetch the executor before the post: the lambda capture below moves `runtime`, and a
    // compiler that evaluates that capture first (MSVC and gcc on x86_64 do) would leave
    // handlerExecutor() reading a moved-from shared_ptr - the SIGSEGV every x86_64 lane
    // showed. Sequencing the read here removes the unsequenced operand pair.
    auto handlerExec = runtime->handlerExecutor();
    boost::asio::post(handlerExec,
                      [rt = std::move(runtime), handlerCompleted]() mutable -> void
                      {
                        // Release the sole external shared_ptr<Runtime> directly on a handler worker thread.
                        rt.reset();
                        handlerCompleted->set_value();
                      });
  }

  REQUIRE(completedFuture.wait_for(std::chrono::seconds {60}) == std::future_status::ready);

  // Creating another runtime afterward reaps the finished retired worker group cleanly.
  auto followUp = mcp::runtime::Runtime::create();
  followUp->shutdown();
}

TEST_CASE("runtime: a callable posted after shutdown is destroyed unrun and its completion reports dropped", "[concurrency][cm][CM-N-012]")
{
  std::atomic<bool> callableRan {false};
  std::atomic<int> completionCalls {0};
  std::atomic<bool> reportedDropped {false};
  std::atomic<bool> strandCallableRan {false};
  std::atomic<int> strandCompletionCalls {0};
  std::atomic<bool> strandReportedDropped {false};

  {
    auto runtime = mcp::runtime::Runtime::create();
    auto strand = boost::asio::make_strand(runtime->ioExecutor());

    runtime->shutdown();
    CHECK(runtime->isShutdown());

    {
      mcp::detail::Completion<int> completion(
        runtime->handlerExecutor(),
        [&](mcp::detail::Completion<int>::Result result) -> void
        {
          completionCalls.fetch_add(1, std::memory_order_acq_rel);
          if (std::holds_alternative<mcp::detail::Completion<int>::Error>(result) && std::get<mcp::detail::Completion<int>::Error>(result).isDropped())
          {
            reportedDropped.store(true, std::memory_order_release);
          }
        });

      boost::asio::post(runtime->ioExecutor(),
                        [comp = std::move(completion), &callableRan]() mutable -> void
                        {
                          callableRan.store(true, std::memory_order_release);
                          comp.complete(99);
                        });
    }

    CHECK_FALSE(callableRan.load(std::memory_order_acquire));
    CHECK(completionCalls.load(std::memory_order_acquire) == 1);
    CHECK(reportedDropped.load(std::memory_order_acquire));

    // Posting onto a strand created before shutdown must never run the callable, and its completion
    // reports dropped once the strand is released.
    {
      mcp::detail::Completion<void> strandCompletion(
        runtime->handlerExecutor(),
        [&](mcp::detail::Completion<void>::Result result) -> void
        {
          strandCompletionCalls.fetch_add(1, std::memory_order_acq_rel);
          if (std::holds_alternative<mcp::detail::Completion<void>::Error>(result) && std::get<mcp::detail::Completion<void>::Error>(result).isDropped())
          {
            strandReportedDropped.store(true, std::memory_order_release);
          }
        });

      boost::asio::post(strand,
                        [comp = std::move(strandCompletion), &strandCallableRan]() mutable -> void
                        {
                          strandCallableRan.store(true, std::memory_order_release);
                          comp.complete();
                        });
    }
  }

  CHECK_FALSE(strandCallableRan.load(std::memory_order_acquire));
  CHECK(strandCompletionCalls.load(std::memory_order_acquire) == 1);
  CHECK(strandReportedDropped.load(std::memory_order_acquire));
}

TEST_CASE("runtime: nothing runs on a manual runtime until the caller drives it", "[concurrency][cm][CM-N-015]")
{
  auto runtime = mcp::runtime::Runtime::manual();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  std::atomic<int> ran {0};
  boost::asio::post(runtime->ioExecutor(), [&]() -> void { ran.fetch_add(1, std::memory_order_acq_rel); });
  boost::asio::post(runtime->handlerExecutor(), [&]() -> void { ran.fetch_add(1, std::memory_order_acq_rel); });
  boost::asio::post(strand, [&]() -> void { ran.fetch_add(1, std::memory_order_acq_rel); });

  std::this_thread::yield();
  CHECK(ran.load(std::memory_order_acquire) == 0);

  CHECK(runtime->poll() == 3);
  CHECK(ran.load(std::memory_order_acquire) == 3);
}

TEST_CASE("runtime: concurrent external shutdown calls serialize cleanly and wait for worker exit", "[concurrency][cm]")
{
  for (int round = 0; round < 30; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 2;
    opts.blockingThreads = 2;
    auto rt = mcp::runtime::Runtime::create(opts);

    boost::asio::post(rt->handlerExecutor(), []() -> void {});

    std::mutex m;
    std::condition_variable cv;
    int arrived = 0;
    bool go = false;

    auto callShutdown = [&]() -> void
    {
      {
        std::unique_lock<std::mutex> lock(m);
        ++arrived;
        cv.notify_all();
        cv.wait(lock, [&]() -> bool { return go; });
      }
      rt->shutdown();
    };

    std::thread t1(callShutdown);
    std::thread t2(callShutdown);
    {
      std::unique_lock<std::mutex> lock(m);
      cv.wait(lock, [&]() -> bool { return arrived == 2; });
      go = true;
    }
    cv.notify_all();
    t1.join();
    t2.join();
    REQUIRE(rt->isShutdown());
  }

  // Owned-thread shutdown followed immediately by external shutdown joins the retired workers.
  auto rt = mcp::runtime::Runtime::create();
  std::promise<void> ownedShutdownReturned;
  auto ownedShutdownFuture = ownedShutdownReturned.get_future();
  boost::asio::post(rt->handlerExecutor(),
                    [rt, &ownedShutdownReturned]() -> void
                    {
                      rt->shutdown();
                      ownedShutdownReturned.set_value();
                    });
  REQUIRE(ownedShutdownFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
  rt->shutdown();
  REQUIRE(rt->isShutdown());
}

TEST_CASE("runtime: shutdown racing concurrent Completion posts on executor and strand delivers each once without race", "[concurrency][cm]")
{
  for (int round = 0; round < 20; ++round)
  {
    constexpr int kThreads = 4;
    constexpr int kPerThread = 40;
    constexpr int kTotal = kThreads * kPerThread;
    auto counts = std::make_shared<std::vector<std::atomic<int>>>(kTotal);

    {
      mcp::runtime::RuntimeOptions opts;
      opts.ioThreads = 2;
      opts.handlerThreads = 2;
      opts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(opts);
      auto strand = boost::asio::make_strand(rt->ioExecutor());
      auto callbackStrand = boost::asio::make_strand(rt->handlerExecutor());

      std::mutex m;
      std::condition_variable cv;
      int arrived = 0;
      bool go = false;

      std::vector<std::thread> posters;
      for (int t = 0; t < kThreads; ++t)
      {
        posters.emplace_back(
          [&, t]() -> void
          {
            {
              std::unique_lock<std::mutex> lock(m);
              ++arrived;
              cv.notify_all();
              cv.wait(lock, [&]() -> bool { return go; });
            }
            for (int i = 0; i < kPerThread; ++i)
            {
              const int idx = (t * kPerThread) + i;
              mcp::detail::Completion<int> comp(
                callbackStrand, [counts, idx](mcp::detail::Completion<int>::Result) -> void { (*counts)[static_cast<std::size_t>(idx)].fetch_add(1, std::memory_order_acq_rel); });
              if ((i % 2) == 0)
              {
                boost::asio::post(rt->ioExecutor(), [c = std::move(comp)]() mutable -> void { c.complete(1); });
              }
              else
              {
                boost::asio::post(strand, [c = std::move(comp)]() mutable -> void { c.complete(2); });
              }
            }
          });
      }

      std::thread stopper(
        [&]() -> void
        {
          {
            std::unique_lock<std::mutex> lock(m);
            ++arrived;
            cv.notify_all();
            cv.wait(lock, [&]() -> bool { return go; });
          }
          std::this_thread::yield();
          rt->shutdown();
        });

      {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&]() -> bool { return arrived == kThreads + 1; });
        go = true;
      }
      cv.notify_all();

      for (auto &th : posters)
      {
        th.join();
      }
      stopper.join();
    }

    int zeroCount = 0;
    int multiCount = 0;
    for (int i = 0; i < kTotal; ++i)
    {
      const int v = (*counts)[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
      if (v == 0)
      {
        ++zeroCount;
      }
      else if (v > 1)
      {
        ++multiCount;
      }
    }
    REQUIRE(zeroCount == 0);
    REQUIRE(multiCount == 0);
  }
}

TEST_CASE("runtime: worker and external shutdown race with retired runtimes does not deadlock", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    // Populate RetiredRegistry with finished worker groups so reapFinished() has real work.
    for (int prev = 0; prev < 3; ++prev)
    {
      mcp::runtime::RuntimeOptions prevOpts;
      prevOpts.ioThreads = 1;
      prevOpts.handlerThreads = 1;
      prevOpts.blockingThreads = 1;
      auto prevRt = mcp::runtime::Runtime::create(prevOpts);
      std::promise<void> retired;
      auto retiredFuture = retired.get_future();
      boost::asio::post(prevRt->ioExecutor(),
                        [rt = prevRt, &retired]() mutable -> void
                        {
                          rt->shutdown();
                          rt.reset();
                          retired.set_value();
                        });
      REQUIRE(retiredFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);
    }

    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);

    std::atomic<bool> workerStarted {false};
    boost::asio::post(rt->ioExecutor(),
                      [rt, &workerStarted]() -> void
                      {
                        workerStarted.store(true, std::memory_order_release);
                        rt->shutdown();
                      });
    while (!workerStarted.load(std::memory_order_acquire))
    {
      std::this_thread::yield();
    }
    rt->shutdown();
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: holding prefer(fork) across shutdown and sharing const prefer(fork) across threads are safe", "[concurrency][cm]")
{
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    const auto forkedExec = boost::asio::prefer(rt->ioExecutor(), boost::asio::execution::relationship_t::fork);
    rt->shutdown();
    REQUIRE(rt->isShutdown());
    static_cast<void>(forkedExec);
  }

  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    const auto forkedExec = boost::asio::prefer(rt->ioExecutor(), boost::asio::execution::relationship_t::fork);
    std::atomic<bool> go {false};
    std::thread t1(
      [&forkedExec, &go]() -> void
      {
        while (!go.load(std::memory_order_acquire))
        {
          std::this_thread::yield();
        }
        forkedExec.execute([]() -> void {});
      });
    std::thread t2(
      [&forkedExec, &go]() -> void
      {
        while (!go.load(std::memory_order_acquire))
        {
          std::this_thread::yield();
        }
        forkedExec.execute([]() -> void {});
      });
    go.store(true, std::memory_order_release);
    t1.join();
    t2.join();
    rt->shutdown();
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: steady_timer on ioExecutor and strand racing shutdown has no UAF or data race", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    auto ioExec = rt->ioExecutor();
    auto strand = boost::asio::make_strand(rt->ioExecutor());

    std::atomic<bool> stopLoop {false};
    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 2; ++t)
    {
      workers.emplace_back(
        [&ioExec, &stopLoop]() -> void
        {
          while (!stopLoop.load(std::memory_order_acquire))
          {
            auto timer = std::make_shared<boost::asio::steady_timer>(ioExec, std::chrono::milliseconds {100});
            timer->async_wait([timer](const boost::system::error_code &) -> void {});
            timer->cancel();
          }
        });
      workers.emplace_back(
        [&strand, &stopLoop]() -> void
        {
          while (!stopLoop.load(std::memory_order_acquire))
          {
            auto timer = std::make_shared<boost::asio::steady_timer>(strand, std::chrono::milliseconds {100});
            timer->async_wait([timer](const boost::system::error_code &) -> void {});
            timer->cancel();
          }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds {3});
    rt->shutdown();
    stopLoop.store(true, std::memory_order_release);
    for (auto &w : workers)
    {
      w.join();
    }
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: concurrent strand post/dispatch/execute racing shutdown has no data race", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 2;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    auto strand = boost::asio::make_strand(rt->ioExecutor());

    std::atomic<bool> stopLoop {false};
    std::vector<std::thread> workers;
    workers.reserve(3);
    workers.emplace_back(
      [&strand, &stopLoop]() -> void
      {
        while (!stopLoop.load(std::memory_order_acquire))
        {
          boost::asio::post(strand, []() -> void {});
        }
      });
    workers.emplace_back(
      [&strand, &stopLoop]() -> void
      {
        while (!stopLoop.load(std::memory_order_acquire))
        {
          boost::asio::dispatch(strand, []() -> void {});
        }
      });
    workers.emplace_back(
      [&strand, &stopLoop]() -> void
      {
        while (!stopLoop.load(std::memory_order_acquire))
        {
          strand.execute([]() -> void {});
        }
      });

    std::this_thread::sleep_for(std::chrono::milliseconds {2});
    rt->shutdown();
    stopLoop.store(true, std::memory_order_release);
    for (auto &w : workers)
    {
      w.join();
    }
    REQUIRE(rt->isShutdown());
  }
}

TEST_CASE("runtime: shutdown drains more than 16384 queued completions without leaking Runtime state", "[concurrency][cm]")
{
  constexpr int kCount = 17000;

  SECTION("manual runtime")
  {
    std::atomic<int> dropped {0};
    auto rt = mcp::runtime::Runtime::manual();
    const std::weak_ptr<mcp::runtime::Runtime> weakRt = rt;
    auto exec = rt->ioExecutor();
    for (int i = 0; i < kCount; ++i)
    {
      mcp::detail::Completion<int> comp(exec,
                                        [&dropped](mcp::detail::Completion<int>::Result res) -> void
                                        {
                                          if (std::holds_alternative<mcp::detail::Completion<int>::Error>(res) && std::get<mcp::detail::Completion<int>::Error>(res).isDropped())
                                          {
                                            dropped.fetch_add(1, std::memory_order_acq_rel);
                                          }
                                        });
      boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
    }
    exec = boost::asio::any_io_executor {};
    rt->shutdown();
    CHECK(dropped.load(std::memory_order_acquire) == kCount);
    rt.reset();
    CHECK(weakRt.expired());
  }

  SECTION("threaded runtime")
  {
    std::atomic<int> dropped {0};
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    const std::weak_ptr<mcp::runtime::Runtime> weakRt = rt;
    auto exec = rt->ioExecutor();

    std::promise<void> entered;
    std::promise<void> releaseBlocker;
    auto releaseFuture = releaseBlocker.get_future().share();
    boost::asio::post(exec,
                      [&entered, releaseFuture]() -> void
                      {
                        entered.set_value();
                        releaseFuture.wait();
                      });
    REQUIRE(entered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    for (int i = 0; i < kCount; ++i)
    {
      mcp::detail::Completion<int> comp(exec,
                                        [&dropped](mcp::detail::Completion<int>::Result res) -> void
                                        {
                                          if (std::holds_alternative<mcp::detail::Completion<int>::Error>(res) && std::get<mcp::detail::Completion<int>::Error>(res).isDropped())
                                          {
                                            dropped.fetch_add(1, std::memory_order_acq_rel);
                                          }
                                        });
      boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
    }
    exec = boost::asio::any_io_executor {};
    // The I/O thread is released only once shutdown has begun; released earlier, it runs the queue.
    std::thread stopper([&rt]() -> void { rt->shutdown(); });
    while (!rt->isShutdown())
    {
      std::this_thread::yield();
    }
    releaseBlocker.set_value();
    stopper.join();
    CHECK(dropped.load(std::memory_order_acquire) == kCount);
    rt.reset();
    CHECK(weakRt.expired());
  }
}

TEST_CASE("runtime: concurrent shutdown and concurrent execute drain all queued completions without leaking Runtime state", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    std::atomic<int> dropped {0};
    constexpr int kCount = 2000;
    std::weak_ptr<mcp::runtime::Runtime> weakRt;
    {
      mcp::runtime::RuntimeOptions opts;
      opts.ioThreads = 1;
      opts.handlerThreads = 1;
      opts.blockingThreads = 1;
      auto rt = mcp::runtime::Runtime::create(opts);
      weakRt = rt;
      auto exec = rt->ioExecutor();

      std::promise<void> entered;
      std::promise<void> releaseBlocker;
      auto releaseFuture = releaseBlocker.get_future().share();
      boost::asio::post(exec,
                        [&entered, releaseFuture]() -> void
                        {
                          entered.set_value();
                          releaseFuture.wait();
                        });
      REQUIRE(entered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

      for (int i = 0; i < kCount; ++i)
      {
        mcp::detail::Completion<int> comp(exec,
                                          [&dropped](mcp::detail::Completion<int>::Result res) -> void
                                          {
                                            if (std::holds_alternative<mcp::detail::Completion<int>::Error>(res) && std::get<mcp::detail::Completion<int>::Error>(res).isDropped())
                                            {
                                              dropped.fetch_add(1, std::memory_order_acq_rel);
                                            }
                                          });
        boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
      }

      std::atomic<bool> stopPosters {false};
      std::atomic<int> extraPosted {0};
      std::atomic<int> extraCompleted {0};
      std::thread poster(
        [&]() -> void
        {
          while (!stopPosters.load(std::memory_order_acquire))
          {
            extraPosted.fetch_add(1, std::memory_order_acq_rel);
            mcp::detail::Completion<int> comp(exec, [&extraCompleted](mcp::detail::Completion<int>::Result) -> void { extraCompleted.fetch_add(1, std::memory_order_acq_rel); });
            boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
          }
        });
      std::thread s1([&]() -> void { rt->shutdown(); });
      std::thread s2([&]() -> void { rt->shutdown(); });
      // The I/O thread is released only once shutdown has begun; released earlier, it runs the queue.
      while (!rt->isShutdown())
      {
        std::this_thread::yield();
      }
      releaseBlocker.set_value();
      s1.join();
      s2.join();
      stopPosters.store(true, std::memory_order_release);
      poster.join();
      exec = boost::asio::any_io_executor {};
      CHECK(dropped.load(std::memory_order_acquire) == kCount);
      CHECK(extraCompleted.load(std::memory_order_acquire) == extraPosted.load(std::memory_order_acquire));
    }
    CHECK(weakRt.expired());
  }
}

TEST_CASE("runtime: dropped post calling shutdown does not deadlock executeFence", "[concurrency][cm]")
{
  for (int round = 0; round < 10; ++round)
  {
    mcp::runtime::RuntimeOptions opts;
    opts.ioThreads = 1;
    opts.handlerThreads = 1;
    opts.blockingThreads = 1;
    auto rt = mcp::runtime::Runtime::create(opts);
    auto exec = rt->ioExecutor();

    std::promise<void> workerEntered;
    std::promise<void> releaseWorker;
    auto releaseFuture = releaseWorker.get_future().share();
    boost::asio::post(exec,
                      [&workerEntered, releaseFuture]() -> void
                      {
                        workerEntered.set_value();
                        releaseFuture.wait();
                      });
    REQUIRE(workerEntered.get_future().wait_for(std::chrono::seconds {5}) == std::future_status::ready);

    std::atomic<bool> stopPosters {false};
    std::atomic<int> posted {0};
    std::atomic<int> dropCalls {0};
    std::thread poster(
      [&]() -> void
      {
        while (!stopPosters.load(std::memory_order_acquire))
        {
          posted.fetch_add(1, std::memory_order_acq_rel);
          mcp::detail::Completion<int> comp(boost::asio::any_io_executor {},
                                            [rt, &dropCalls](mcp::detail::Completion<int>::Result) -> void
                                            {
                                              dropCalls.fetch_add(1, std::memory_order_acq_rel);
                                              rt->shutdown();
                                            });
          boost::asio::post(exec, [c = std::move(comp)]() mutable -> void { c.complete(1); });
        }
      });

    std::thread shutdownThread([&]() -> void { rt->shutdown(); });
    while (!rt->isShutdown())
    {
      std::this_thread::yield();
    }
    releaseWorker.set_value();
    shutdownThread.join();
    stopPosters.store(true, std::memory_order_release);
    poster.join();
    // Run or dropped, every completion is delivered once.
    CHECK(dropCalls.load(std::memory_order_acquire) == posted.load(std::memory_order_acquire));
  }
}
