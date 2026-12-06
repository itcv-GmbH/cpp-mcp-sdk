#include <atomic>
#include <csignal>
#include <string>
#include <utility>
#include <variant>

#if !defined(_WIN32)
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include <boost/asio/strand.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/detail/completion.hpp>
#include <mcp/runtime/runtime.hpp>

TEST_CASE("completion: invoked once delivers once", "[concurrency][cm][CM-P-005]")
{
  auto runtime = mcp::runtime::Runtime::manual();
  auto strand = boost::asio::make_strand(runtime->ioExecutor());

  std::atomic<int> valueCalls {0};
  int deliveredValue = 0;

  {
    mcp::detail::Completion<int> completion(strand,
                                            [&](mcp::detail::Completion<int>::Result result) -> void
                                            {
                                              valueCalls.fetch_add(1, std::memory_order_acq_rel);
                                              REQUIRE(std::holds_alternative<int>(result));
                                              deliveredValue = std::get<int>(result);
                                            });

    mcp::detail::Completion<int> moved = std::move(completion);
    moved.complete(42);
    CHECK(valueCalls.load(std::memory_order_acquire) == 0);
  }

  CHECK(runtime->runOne() == 1);
  CHECK(valueCalls.load(std::memory_order_acquire) == 1);
  CHECK(deliveredValue == 42);
  CHECK(runtime->poll() == 0);

  std::atomic<int> voidCalls {0};
  {
    mcp::detail::Completion<void> voidCompletion(strand,
                                                 [&](mcp::detail::Completion<void>::Result result) -> void
                                                 {
                                                   voidCalls.fetch_add(1, std::memory_order_acq_rel);
                                                   REQUIRE(std::holds_alternative<std::monostate>(result));
                                                 });
    voidCompletion.complete();
  }

  CHECK(runtime->runOne() == 1);
  CHECK(voidCalls.load(std::memory_order_acquire) == 1);
}

TEST_CASE("completion: a dropped completion reports dropped and never runs its handler twice", "[concurrency][cm][CM-N-006]")
{
  auto runtime = mcp::runtime::Runtime::manual();

  std::atomic<int> droppedCalls {0};
  mcp::detail::CompletionStatus observedStatus = mcp::detail::CompletionStatus::kError;
  std::string observedMessage;

  {
    mcp::detail::Completion<int> first(runtime->ioExecutor(),
                                       [&](mcp::detail::Completion<int>::Result result) -> void
                                       {
                                         droppedCalls.fetch_add(1, std::memory_order_acq_rel);
                                         REQUIRE(std::holds_alternative<mcp::detail::Completion<int>::Error>(result));
                                         const auto &err = std::get<mcp::detail::Completion<int>::Error>(result);
                                         observedStatus = err.status;
                                         observedMessage = err.message;
                                       });

    // Moving must not report dropped prematurely.
    mcp::detail::Completion<int> second = std::move(first);
    CHECK(droppedCalls.load(std::memory_order_acquire) == 0);
    static_cast<void>(second);
  }

  CHECK(runtime->runOne() == 1);
  CHECK(droppedCalls.load(std::memory_order_acquire) == 1);
  CHECK(observedStatus == mcp::detail::CompletionStatus::kDropped);
  CHECK(observedMessage == "dropped");
  CHECK(runtime->poll() == 0);
  CHECK(droppedCalls.load(std::memory_order_acquire) == 1);

  // Move-assigning over an uninvoked completion drops the overwritten target exactly once.
  std::atomic<int> overwrittenCalls {0};
  std::atomic<int> survivorCalls {0};
  {
    mcp::detail::Completion<int> target(
      [&](mcp::detail::Completion<int>::Result result) -> void
      {
        overwrittenCalls.fetch_add(1, std::memory_order_acq_rel);
        REQUIRE(std::holds_alternative<mcp::detail::Completion<int>::Error>(result));
        CHECK(std::get<mcp::detail::Completion<int>::Error>(result).isDropped());
      });

    mcp::detail::Completion<int> replacement(
      [&](mcp::detail::Completion<int>::Result result) -> void
      {
        survivorCalls.fetch_add(1, std::memory_order_acq_rel);
        REQUIRE(std::holds_alternative<int>(result));
        CHECK(std::get<int>(result) == 7);
      });

    target = std::move(replacement);
    CHECK(overwrittenCalls.load(std::memory_order_acquire) == 1);
    target.complete(7);
  }
  CHECK(overwrittenCalls.load(std::memory_order_acquire) == 1);
  CHECK(survivorCalls.load(std::memory_order_acquire) == 1);

#if defined(NDEBUG)
  // In release builds a second explicit completion is ignored so the handler never runs twice.
  std::atomic<int> releaseDoubleInvokeCalls {0};
  {
    mcp::detail::Completion<int> comp([&](mcp::detail::Completion<int>::Result) -> void { releaseDoubleInvokeCalls.fetch_add(1, std::memory_order_acq_rel); });
    comp.complete(1);
    comp.complete(2);
  }
  CHECK(releaseDoubleInvokeCalls.load(std::memory_order_acquire) == 1);
#elif !defined(_WIN32)
  // In debug builds invoking a Completion twice aborts the process.
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0)
  {
    mcp::detail::Completion<int> comp([](mcp::detail::Completion<int>::Result) -> void {});
    comp.complete(1);
    comp.complete(2);
    _exit(0);
  }
  int status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  const bool aborted = WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGABRT);
  CHECK(aborted);
#endif
}
