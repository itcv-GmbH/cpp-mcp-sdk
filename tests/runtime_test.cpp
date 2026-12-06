#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>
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
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/runtime/runtime.hpp>

namespace
{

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
    ::execv(MCP_TEST_RUNTIME_SELF_PATH, argv);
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

  std::promise<void> done;
  auto future = done.get_future();
  boost::asio::post(runtime->handlerExecutor(), []() -> void { std::exit(0); });
  static_cast<void>(future.wait_for(std::chrono::seconds {5}));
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
  std::promise<void> handlerCompleted;
  auto completedFuture = handlerCompleted.get_future();

  {
    auto runtime = mcp::runtime::Runtime::create();
    boost::asio::post(runtime->handlerExecutor(),
                      [rt = std::move(runtime), &handlerCompleted]() mutable -> void
                      {
                        // Release the sole external shared_ptr<Runtime> directly on a handler worker thread.
                        rt.reset();
                        handlerCompleted.set_value();
                      });
  }

  REQUIRE(completedFuture.wait_for(std::chrono::seconds {5}) == std::future_status::ready);

  // Creating another runtime afterward reaps the finished retired worker group cleanly.
  auto followUp = mcp::runtime::Runtime::create();
  followUp->shutdown();
}

TEST_CASE("runtime: a callable posted after shutdown is destroyed unrun and its completion reports dropped", "[concurrency][cm][CM-N-012]")
{
  auto runtime = mcp::runtime::Runtime::create();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  runtime->shutdown();
  CHECK(runtime->isShutdown());

  std::atomic<bool> callableRan {false};
  std::atomic<int> completionCalls {0};
  std::atomic<bool> reportedDropped {false};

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

  // Posting onto a strand created before shutdown must also destroy the callable unrun and report
  // dropped.
  std::atomic<bool> strandCallableRan {false};
  std::atomic<int> strandCompletionCalls {0};
  std::atomic<bool> strandReportedDropped {false};

  {
    mcp::detail::Completion<void> strandCompletion(
      strand,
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
