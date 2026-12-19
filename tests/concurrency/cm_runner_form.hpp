#pragma once

// The runner's request form for cases that drive an HttpServerRuntime with a
// StreamableHttpServer behind it (StreamableHttpServerRunner::start() installs
// the same two hooks), optionally with control over the order in which the
// results of a deferred request's passes reach its connection.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include <mcp/transport/all.hpp>

namespace cm_support
{

/// Installs a frame-holding deferrable handler over StreamableHttpServer::handleRequestDeferrable()
/// that hands the transport `wrapResume(resume)` as its resume function, and a second-pass hop
/// that runs each continuation of a deferred request on the runtime's handler executor and then
/// calls `afterBody` (the runner's hop without its transport guard). With `runBody` the hop hands
/// each body to it instead of running the body itself.
inline auto installRunnerForm(mcp::transport::http::HttpServerRuntime &runtime,
                              std::shared_ptr<mcp::transport::http::StreamableHttpServer> server,
                              std::function<mcp::transport::http::HttpResumeFunction(const mcp::transport::http::HttpResumeFunction &)> wrapResume = {},
                              std::function<void()> afterBody = {},
                              std::function<void(const std::function<void()> &)> runBody = {}) -> void
{
  runtime.setFrameHoldingDeferrableRequestHandler(
    [server = std::move(server), wrapResume = std::move(wrapResume)](const std::shared_ptr<const mcp::transport::http::ServerRequest> &request,
                                                                     const mcp::transport::http::HttpResumeFunction &resume) -> std::optional<mcp::transport::http::ServerResponse>
    { return server->handleRequestDeferrable(request, wrapResume ? wrapResume(resume) : resume); });
  runtime.setGuardedSecondPassHop(
    [afterBody = std::move(afterBody), runBody = std::move(runBody)](const std::function<void()> &body) -> void
    {
      if (runBody)
      {
        runBody(body);
      }
      else
      {
        body();
      }
      if (afterBody)
      {
        afterBody();
      }
    });
}

/// The runner's request form (installRunnerForm()) whose hop holds chosen bodies before it runs
/// them. Bodies are counted from 1 in the order they reach the hop: the continuations of
/// deferred requests the connection hands over - a second pass, the answer the resume chain
/// delivers, the stop path's settle. A held body waits, before it runs, until release() or until
/// its hold limit has passed since it arrived, as when the thread that runs it is preempted.
class HeldHopBodies
{
public:
  /// @p holds maps each held body to its hold limit.
  explicit HeldHopBodies(std::initializer_list<std::pair<const std::size_t, std::chrono::milliseconds>> holds)
    : state_(std::make_shared<State>(holds))
  {
  }

  auto install(mcp::transport::http::HttpServerRuntime &runtime, std::shared_ptr<mcp::transport::http::StreamableHttpServer> server) const -> void
  {
    const std::shared_ptr<State> state = state_;
    installRunnerForm(runtime, std::move(server), {}, {}, [state](const std::function<void()> &body) -> void { state->run(body); });
  }

  /// Installs only the hop that holds the bodies, for a case that installs its own request handler.
  auto installHop(mcp::transport::http::HttpServerRuntime &runtime) const -> void
  {
    const std::shared_ptr<State> state = state_;
    runtime.setGuardedSecondPassHop([state](const std::function<void()> &body) -> void { state->run(body); });
  }

  /// Waits (at most the given bound) until the given body reached the hop.
  [[nodiscard]] auto awaitArrived(std::size_t body, std::chrono::milliseconds bound) const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, bound, [this, body]() -> bool { return state_->arrived >= body; });
  }

  /// Lets the given body run (at once when it is not held or no longer waits).
  auto release(std::size_t body) const -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->released.insert(body);
    }
    state_->changed.notify_all();
  }

  /// Waits (at most the given bound) until the given body ran to its end.
  [[nodiscard]] auto awaitEnded(std::size_t body, std::chrono::milliseconds bound) const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, bound, [this, body]() -> bool { return state_->ended.count(body) != 0U; });
  }

private:
  struct State
  {
    explicit State(std::initializer_list<std::pair<const std::size_t, std::chrono::milliseconds>> heldBodies)
      : holds(heldBodies)
    {
    }

    auto run(const std::function<void()> &body) -> void
    {
      std::size_t index = 0U;
      {
        std::unique_lock<std::mutex> lock(mutex);
        index = ++arrived;
        changed.notify_all();
        const auto hold = holds.find(index);
        if (hold != holds.end())
        {
          static_cast<void>(changed.wait_for(lock, hold->second, [this, index]() -> bool { return released.count(index) != 0U; }));
        }
      }
      body();
      {
        const std::scoped_lock lock(mutex);
        ended.insert(index);
      }
      changed.notify_all();
    }

    std::map<std::size_t, std::chrono::milliseconds> holds;
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t arrived = 0U;
    std::set<std::size_t> released;
    std::set<std::size_t> ended;
  };

  std::shared_ptr<State> state_;
};

/// The runner's request form (installRunnerForm()) whose resume function holds the result of
/// the first continuation it is handed, once that continuation returned, until the hop has run
/// another continuation to its end - which posted that continuation's result to the connection -
/// or release() lets it go on. Held until another continuation ended, the first continuation's
/// result reaches the connection after the result of a pass that started after it, as when the
/// thread that runs it is preempted between returning and posting. The first continuation is
/// the second pass of the first deferred request, and the first continuation the hop runs. The
/// hold ends after `holdLimit` at the latest.
class LateFirstPassResult
{
public:
  explicit LateFirstPassResult(std::chrono::milliseconds holdLimit)
    : state_(std::make_shared<State>(holdLimit))
  {
  }

  auto install(mcp::transport::http::HttpServerRuntime &runtime, std::shared_ptr<mcp::transport::http::StreamableHttpServer> server) const -> void
  {
    const std::shared_ptr<State> state = state_;
    installRunnerForm(
      runtime,
      std::move(server),
      [state](const mcp::transport::http::HttpResumeFunction &resume) -> mcp::transport::http::HttpResumeFunction
      {
        return [state, resume](mcp::transport::http::HttpResponseContinuation continuation) -> void
        {
          const bool first = state->claimFirst();
          resume(
            [state, first, continuation = std::move(continuation)]() -> mcp::transport::http::ServerResponse
            {
              mcp::transport::http::ServerResponse result = continuation();
              if (first)
              {
                state->holdFirst();
              }
              return result;
            });
        };
      },
      [state]() -> void { state->bodyEnded(); });
  }

  /// Waits (at most the hold limit) until the first continuation returned and its result is held.
  [[nodiscard]] auto awaitFirstHeld() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    return state_->changed.wait_for(lock, state_->holdLimit, [this]() -> bool { return state_->firstHeld; });
  }

  /// Lets the first continuation's result go on to the connection; it is not held at all when
  /// this comes before it returned.
  auto release() const -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->released = true;
    }
    state_->changed.notify_all();
  }

  /// Waits (at most the hold limit) until the first continuation's hold ended. True when another
  /// continuation's result had been posted to the connection by then.
  [[nodiscard]] auto firstPostedLast() const -> bool
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    static_cast<void>(state_->changed.wait_for(lock, state_->holdLimit, [this]() -> bool { return state_->holdEnded; }));
    return state_->firstPostedLast;
  }

private:
  struct State
  {
    explicit State(std::chrono::milliseconds limit)
      : holdLimit(limit)
    {
    }

    auto claimFirst() -> bool
    {
      const std::scoped_lock lock(mutex);
      return !std::exchange(firstClaimed, true);
    }

    auto holdFirst() -> void
    {
      {
        std::unique_lock<std::mutex> lock(mutex);
        firstHeld = true;
        changed.notify_all();
        // The first continuation runs in the first body, which cannot end while it is held
        // here: any body that ended is another continuation's.
        static_cast<void>(changed.wait_for(lock, holdLimit, [this]() -> bool { return bodiesEnded > 0U || released; }));
        firstPostedLast = bodiesEnded > 0U;
        holdEnded = true;
      }
      changed.notify_all();
    }

    auto bodyEnded() -> void
    {
      {
        const std::scoped_lock lock(mutex);
        ++bodiesEnded;
      }
      changed.notify_all();
    }

    std::chrono::milliseconds holdLimit;
    std::mutex mutex;
    std::condition_variable changed;
    bool firstClaimed = false;
    bool firstHeld = false;
    bool holdEnded = false;
    bool released = false;
    bool firstPostedLast = false;
    std::size_t bodiesEnded = 0U;
  };

  std::shared_ptr<State> state_;
};

}  // namespace cm_support
