#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "mcp/runtime/runtime.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/detail/scheduler.hpp>
#include <boost/asio/execution.hpp>
#include <boost/asio/execution_context.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/prefer.hpp>
#include <boost/asio/query.hpp>
#include <boost/asio/require.hpp>
#include <boost/asio/traits/equality_comparable.hpp>
#include <boost/asio/traits/execute_member.hpp>
#include <boost/asio/traits/query_member.hpp>
#include <boost/system/error_code.hpp>
#include <mcp/sdk/error_reporter.hpp>

#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/thread_boundary.hpp"
#include "runtime/runtime_io_access.hpp"

namespace mcp::runtime
{

namespace
{

constexpr std::size_t kMinDefaultHandlerThreads = 4;
class ManagedIoContext final : public boost::asio::io_context
{
public:
  ManagedIoContext() = default;
  auto drainOnShutdown() noexcept -> void
  {
    if (drained_.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }
    try
    {
      this->restart();
      bool sentinelReached = false;
      boost::asio::require(this->get_executor(), boost::asio::execution::blocking_t::never).execute([&sentinelReached]() noexcept -> void { sentinelReached = true; });
      while (!sentinelReached && this->poll_one() > 0)
      {
      }
      this->stop();
    }
    catch (...)
    {
      // Draining queued work during runtime teardown must not throw.
    }
  }

private:
  std::atomic<bool> drained_ {false};
};

}  // namespace
struct Runtime::State
{
  enum class Mode : std::uint8_t
  {
    kOwnedPools,
    kManual,
    kAdopted,
  };

  Mode mode = Mode::kOwnedPools;
  ErrorReporter errorReporter;

  std::unique_ptr<ManagedIoContext> ioContext;
  std::unique_ptr<ManagedIoContext> handlerContext;
  std::unique_ptr<ManagedIoContext> blockingContext;

  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> ioWorkGuard;
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> handlerWorkGuard;
  std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> blockingWorkGuard;

  boost::asio::any_io_executor adoptedIo;
  boost::asio::any_io_executor adoptedHandlers;
  boost::asio::any_io_executor adoptedBlocking;

  std::atomic<bool> shutDown {false};
  std::atomic<bool> servicesShutDownDone {false};
  std::atomic<std::size_t> activeWorkers {0};
  std::mutex stopMutex;
  bool shuttingDownServices = false;
  detail::AsyncScope executeFence;
  detail::AsyncScope serviceShutdownGate;
  detail::AsyncScope serviceShutdownActiveFrames;
  std::optional<detail::AsyncScope::Lease> serviceShutdownPendingLease;
  detail::AsyncScope externalJoinGate;
  std::optional<detail::AsyncScope::Lease> externalJoinPendingLease;
  detail::AsyncScope adoptedHandlerFrames;
  std::shared_ptr<void> retiredRegistry;
  [[nodiscard]] auto runningInOwnedThread() const noexcept -> bool
  {
    if (ioContext != nullptr && ioContext->get_executor().running_in_this_thread())
    {
      return true;
    }
    if (handlerContext != nullptr && handlerContext->get_executor().running_in_this_thread())
    {
      return true;
    }
    return blockingContext != nullptr && blockingContext->get_executor().running_in_this_thread();
  }

  auto stopOwnedContexts() noexcept -> void
  {
    const std::scoped_lock lock(stopMutex);
    if (shutDown.exchange(true, std::memory_order_acq_rel))
    {
      return;
    }
    ioWorkGuard.reset();
    handlerWorkGuard.reset();
    blockingWorkGuard.reset();
    if (ioContext != nullptr)
    {
      ioContext->stop();
    }
    if (handlerContext != nullptr)
    {
      handlerContext->stop();
    }
    if (blockingContext != nullptr)
    {
      blockingContext->stop();
    }
  }

  auto shutdownOwnedServices() noexcept -> void
  {
    if (servicesShutDownDone.load(std::memory_order_acquire) || serviceShutdownActiveFrames.isCurrentThreadActive())
    {
      return;
    }
    bool waitExisting = false;
    {
      const std::scoped_lock lock(stopMutex);
      if (servicesShutDownDone.load(std::memory_order_acquire))
      {
        return;
      }
      if (shuttingDownServices)
      {
        waitExisting = true;
      }
      else
      {
        shuttingDownServices = true;
      }
    }
    if (waitExisting)
    {
      if (!runningInOwnedThread())
      {
        serviceShutdownGate.join();
      }
      return;
    }
    const auto activeShutdownFrame = serviceShutdownActiveFrames.tryEnter();
    static_cast<void>(activeShutdownFrame);
    executeFence.close();
    executeFence.join();
    if (ioContext != nullptr)
    {
      ioContext->drainOnShutdown();
    }
    if (handlerContext != nullptr)
    {
      handlerContext->drainOnShutdown();
    }
    if (blockingContext != nullptr)
    {
      blockingContext->drainOnShutdown();
    }
    servicesShutDownDone.store(true, std::memory_order_release);
    std::optional<detail::AsyncScope::Lease> gateLease;
    {
      const std::scoped_lock lock(stopMutex);
      gateLease = std::move(serviceShutdownPendingLease);
    }
    gateLease.reset();
  }

  auto completeExternalJoinGate() noexcept -> void
  {
    std::optional<detail::AsyncScope::Lease> joinLease;
    {
      const std::scoped_lock lock(stopMutex);
      joinLease = std::move(externalJoinPendingLease);
    }
    joinLease.reset();
  }

  enum class OwnedPoolKind : std::uint8_t
  {
    kIo,
    kHandler,
    kBlocking,
  };

  // Compact 24-byte executor for owned/manual runtimes so it fits inside
  // boost::asio::any_io_executor's small-object buffer (sizeof(shared_ptr<void>) + sizeof(void*))
  // and never heap-allocates during prefer()/require() inside strand_executor_service::post().
  class OwnedExecutor
  {
  public:
    OwnedExecutor(std::shared_ptr<State> state, OwnedPoolKind poolKind, bool blockingNever = false, bool continuation = false) noexcept
      : state_(std::move(state))
      , poolKind_(poolKind)
      , blockingNever_(blockingNever)
      , continuation_(continuation)
    {
    }

    OwnedExecutor(const OwnedExecutor &) noexcept = default;
    auto operator=(const OwnedExecutor &) noexcept -> OwnedExecutor & = default;
    OwnedExecutor(OwnedExecutor &&) noexcept = default;
    auto operator=(OwnedExecutor &&) noexcept -> OwnedExecutor & = default;
    ~OwnedExecutor() noexcept = default;

    [[nodiscard]] auto query(boost::asio::execution::context_t /*prop*/) const noexcept -> boost::asio::execution_context & { return *contextPtr(); }

    [[nodiscard]] auto query(boost::asio::execution::blocking_t /*prop*/) const noexcept -> boost::asio::execution::blocking_t
    {
      return blockingNever_ ? boost::asio::execution::blocking_t(boost::asio::execution::blocking_t::never)
                            : boost::asio::execution::blocking_t(boost::asio::execution::blocking_t::possibly);
    }

    [[nodiscard]] auto query(boost::asio::execution::relationship_t /*prop*/) const noexcept -> boost::asio::execution::relationship_t
    {
      return continuation_ ? boost::asio::execution::relationship_t(boost::asio::execution::relationship_t::continuation)
                           : boost::asio::execution::relationship_t(boost::asio::execution::relationship_t::fork);
    }

    [[nodiscard]] static auto query(boost::asio::execution::outstanding_work_t /*prop*/) noexcept -> boost::asio::execution::outstanding_work_t
    {
      return boost::asio::execution::outstanding_work_t::untracked;
    }

    // Direct context_as member: the concept detection resolves on a plain member instead of
    // the static-query/free fallback chain. Returns this executor's context, exactly as
    // query(context_t) does.
    [[nodiscard]] auto query(boost::asio::execution::context_as_t<boost::asio::execution_context &> /*prop*/) const noexcept -> boost::asio::execution_context &
    {
      return *contextPtr();
    }

    [[nodiscard]] auto require(boost::asio::execution::blocking_t::never_t /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, /*blockingNever=*/true, continuation_};
    }

    [[nodiscard]] auto require(boost::asio::execution::blocking_t::possibly_t /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, /*blockingNever=*/false, continuation_};
    }

    [[nodiscard]] auto require(boost::asio::execution::relationship_t::fork_t /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, blockingNever_, /*continuation=*/false};
    }

    [[nodiscard]] auto require(boost::asio::execution::relationship_t::continuation_t /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, blockingNever_, /*continuation=*/true};
    }

    [[nodiscard]] auto require(boost::asio::execution::outstanding_work_t::untracked_t /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, blockingNever_, continuation_};
    }
    [[nodiscard]] auto prefer(boost::asio::execution::blocking_t::never_t prop) const noexcept -> OwnedExecutor { return require(prop); }
    [[nodiscard]] auto prefer(boost::asio::execution::blocking_t::possibly_t prop) const noexcept -> OwnedExecutor { return require(prop); }
    [[nodiscard]] auto prefer(boost::asio::execution::relationship_t::fork_t prop) const noexcept -> OwnedExecutor { return require(prop); }
    [[nodiscard]] auto prefer(boost::asio::execution::relationship_t::continuation_t prop) const noexcept -> OwnedExecutor { return require(prop); }
    [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t> /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, blockingNever_, /*continuation=*/false};
    }
    [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t> /*prop*/) const noexcept -> OwnedExecutor
    {
      return {state_, poolKind_, blockingNever_, /*continuation=*/true};
    }
    [[nodiscard]] auto prefer(boost::asio::execution::outstanding_work_t::untracked_t prop) const noexcept -> OwnedExecutor { return require(prop); }

    // Direct prefer_only members for the any_io_executor supportable set: the concept
    // detection resolves on a plain member (the path every MSVC-built executor takes)
    // instead of the prefer_only friend fallback. Each returns exactly what the free
    // dispatch resolved to before: prefer(possibly) for blocking, the identity for
    // tracked (not requirable here), prefer(untracked).
    [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t> /*prop*/) const noexcept -> OwnedExecutor
    {
      return require(boost::asio::execution::blocking_t::possibly);
    }

    [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t> /*prop*/) const noexcept -> OwnedExecutor { return *this; }

    [[nodiscard]] auto prefer(boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t> /*prop*/) const noexcept -> OwnedExecutor
    {
      return require(boost::asio::execution::outstanding_work_t::untracked);
    }

    template<typename Function>
    auto execute(Function &&function) const -> void
    {
      if (state_ == nullptr)
      {
        const auto dropped = std::forward<Function>(function);
        static_cast<void>(dropped);
        return;
      }
      auto wrapped = [weakState = std::weak_ptr<State>(state_), workFn = std::forward<Function>(function)]() mutable -> void
      {
        const auto state = weakState.lock();
        if (!state || state->shutDown.load(std::memory_order_acquire))
        {
          return;
        }
        workFn();
      };
      {
        const auto fence = state_->executeFence.tryEnter();
        if (!fence.has_value() || state_->shutDown.load(std::memory_order_acquire))
        {
          return;
        }
        const auto inner = contextPtr()->get_executor();
        if (blockingNever_ && continuation_)
        {
          boost::asio::require(inner, boost::asio::execution::blocking_t::never, boost::asio::execution::relationship_t::continuation).execute(std::move(wrapped));
        }
        else if (blockingNever_)
        {
          boost::asio::require(inner, boost::asio::execution::blocking_t::never).execute(std::move(wrapped));
        }
        else if (continuation_)
        {
          boost::asio::require(inner, boost::asio::execution::relationship_t::continuation).execute(std::move(wrapped));
        }
        else
        {
          inner.execute(std::move(wrapped));
        }
      }
    }

    auto operator==(const OwnedExecutor &rhs) const noexcept -> bool
    {
      return state_ == rhs.state_ && poolKind_ == rhs.poolKind_ && blockingNever_ == rhs.blockingNever_ && continuation_ == rhs.continuation_;
    }

    auto operator!=(const OwnedExecutor &rhs) const noexcept -> bool { return !(*this == rhs); }

  private:
    [[nodiscard]] auto contextPtr() const noexcept -> ManagedIoContext *
    {
      if (state_->mode == Mode::kManual || poolKind_ == OwnedPoolKind::kIo)
      {
        return state_->ioContext.get();
      }
      if (poolKind_ == OwnedPoolKind::kHandler)
      {
        return state_->handlerContext.get();
      }
      return state_->blockingContext.get();
    }

    std::shared_ptr<State> state_;
    OwnedPoolKind poolKind_ = OwnedPoolKind::kIo;
    bool blockingNever_ = false;
    bool continuation_ = false;
  };

  static_assert(sizeof(OwnedExecutor) <= sizeof(std::shared_ptr<void>) + sizeof(void *), "OwnedExecutor must fit inside boost::asio::any_io_executor small-object buffer");

  template<typename InnerExecutor>
  class AdoptedExecutorWrapper
  {
  public:
    AdoptedExecutorWrapper(InnerExecutor inner, std::shared_ptr<State> state, detail::AsyncScope *activeScope = nullptr) noexcept
      : inner_(std::move(inner))
      , state_(std::move(state))
      , activeScope_(activeScope)
    {
    }

    // No dependent noexcept specifiers on the three forwarding templates below: MSVC and
    // clang evaluate noexcept on function templates in detection contexts unreliably
    // (Asio excludes them for the same reason on its prefer_only friends). The
    // annotations were informational - nothing in the SDK consumes is_nothrow_* on executors.
    template<typename Property>
    auto query(const Property &property) const
      -> std::enable_if_t<boost::asio::can_query<const InnerExecutor &, Property>::value, boost::asio::query_result_t<const InnerExecutor &, Property>>
    {
      return boost::asio::query(inner_, property);
    }

    template<typename Property>
    auto require(const Property &property) const -> std::enable_if_t<boost::asio::can_require<const InnerExecutor &, Property>::value,
                                                                     AdoptedExecutorWrapper<std::decay_t<boost::asio::require_result_t<const InnerExecutor &, Property>>>>
    {
      using NextInner = std::decay_t<boost::asio::require_result_t<const InnerExecutor &, Property>>;
      return AdoptedExecutorWrapper<NextInner>(boost::asio::require(inner_, property), state_, activeScope_);
    }

    template<typename Property>
    auto prefer(const Property &property) const -> std::enable_if_t<boost::asio::can_prefer<const InnerExecutor &, Property>::value,
                                                                    AdoptedExecutorWrapper<std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, Property>>>>
    {
      using NextInner = std::decay_t<boost::asio::prefer_result_t<const InnerExecutor &, Property>>;
      return AdoptedExecutorWrapper<NextInner>(boost::asio::prefer(inner_, property), state_, activeScope_);
    }

    template<typename Function>
    auto execute(Function &&function) const -> void
    {
      if (state_ != nullptr && state_->shutDown.load(std::memory_order_acquire))
      {
        const auto dropped = std::forward<Function>(function);
        static_cast<void>(dropped);
        return;
      }
      if (activeScope_ != nullptr)
      {
        detail::AsyncScope *const scopePtr = activeScope_;
        std::shared_ptr<State> stateKeepAlive = state_;
        inner_.execute(
          [keepAlive = std::move(stateKeepAlive), scopePtr, workFn = std::forward<Function>(function)]() mutable -> void
          {
            static_cast<void>(keepAlive);
            const auto inv = scopePtr->tryEnter();
            static_cast<void>(inv);
            workFn();
          });
        return;
      }
      inner_.execute(std::forward<Function>(function));
    }

    auto operator==(const AdoptedExecutorWrapper &rhs) const noexcept -> bool { return state_ == rhs.state_ && activeScope_ == rhs.activeScope_ && inner_ == rhs.inner_; }

    auto operator!=(const AdoptedExecutorWrapper &rhs) const noexcept -> bool { return !(*this == rhs); }

  private:
    InnerExecutor inner_;
    std::shared_ptr<State> state_;
    detail::AsyncScope *activeScope_ = nullptr;
  };
};
struct Runtime::WorkerGroup
{
  std::shared_ptr<State> state;
  std::vector<std::thread> threads;
  std::vector<std::shared_ptr<std::atomic<bool>>> exitedFlags;

  auto joinAll() noexcept -> void
  {
    for (auto &worker : threads)
    {
      if (worker.joinable())
      {
        try
        {
          worker.join();
        }
        catch (...)
        {
          // Never throw during worker join.
        }
      }
    }
    threads.clear();
    exitedFlags.clear();
  }
  struct WorkerExitGuard
  {
    std::shared_ptr<State> ownedState;
    std::shared_ptr<std::atomic<bool>> exitedFlag;

    WorkerExitGuard(std::shared_ptr<State> stateIn, std::shared_ptr<std::atomic<bool>> exitedIn) noexcept
      : ownedState(std::move(stateIn))
      , exitedFlag(std::move(exitedIn))
    {
    }

    ~WorkerExitGuard() noexcept
    {
      if (exitedFlag != nullptr)
      {
        exitedFlag->store(true, std::memory_order_release);
      }
      if (ownedState != nullptr)
      {
        ownedState->activeWorkers.fetch_sub(1, std::memory_order_acq_rel);
      }
    }

    WorkerExitGuard(const WorkerExitGuard &) = delete;
    auto operator=(const WorkerExitGuard &) -> WorkerExitGuard & = delete;
    WorkerExitGuard(WorkerExitGuard &&) = delete;
    auto operator=(WorkerExitGuard &&) -> WorkerExitGuard & = delete;
  };

  static auto spawnPoolWorkers(const std::shared_ptr<State> &state,
                               ManagedIoContext &context,
                               std::size_t count,
                               const char *threadRoleLabel,
                               std::vector<std::thread> &threadsOut,
                               std::vector<std::shared_ptr<std::atomic<bool>>> &exitedFlagsOut) -> void
  {
    for (std::size_t i = 0; i < count; ++i)
    {
      auto exited = std::make_shared<std::atomic<bool>>(false);
      state->activeWorkers.fetch_add(1, std::memory_order_acq_rel);
      try
      {
        threadsOut.emplace_back(detail::threadBoundary(
          [state, &context, exited]() -> void
          {
            const WorkerExitGuard exitGuard(state, exited);

            while (!state->shutDown.load(std::memory_order_acquire))
            {
              try
              {
                static_cast<void>(context.run());
                break;
              }
              catch (...)
              {
                sdk::reportCurrentException(state->errorReporter, "Runtime::worker");
              }
            }
          },
          state->errorReporter,
          threadRoleLabel));
        exitedFlagsOut.push_back(std::move(exited));
      }
      catch (...)
      {
        state->activeWorkers.fetch_sub(1, std::memory_order_acq_rel);
        throw;
      }
    }
  }

  class SharedRuntimeHolder
  {
  public:
    SharedRuntimeHolder()
      : runtime_(Runtime::create())
    {
    }

    ~SharedRuntimeHolder() noexcept
    {
      if (runtime_ != nullptr)
      {
        runtime_->shutdown();
        runtime_.reset();
      }
    }

    SharedRuntimeHolder(const SharedRuntimeHolder &) = delete;
    auto operator=(const SharedRuntimeHolder &) -> SharedRuntimeHolder & = delete;
    SharedRuntimeHolder(SharedRuntimeHolder &&) = delete;
    auto operator=(SharedRuntimeHolder &&) -> SharedRuntimeHolder & = delete;

    [[nodiscard]] auto get() const noexcept -> std::shared_ptr<Runtime> { return runtime_; }

  private:
    std::shared_ptr<Runtime> runtime_;
  };
  class RetiredRegistry
  {
  public:
    RetiredRegistry() = default;

    ~RetiredRegistry() noexcept { drainAtExit(); }

    RetiredRegistry(const RetiredRegistry &) = delete;
    auto operator=(const RetiredRegistry &) -> RetiredRegistry & = delete;
    RetiredRegistry(RetiredRegistry &&) = delete;
    auto operator=(RetiredRegistry &&) -> RetiredRegistry & = delete;

    auto drainAtExit() noexcept -> void
    {
      std::vector<std::unique_ptr<WorkerGroup>> groups;
      {
        const std::scoped_lock lock(mutex_);
        atExitDrained_.store(true, std::memory_order_release);
        groups.swap(retired_);
      }

      for (auto &group : groups)
      {
        if (group == nullptr)
        {
          continue;
        }
        if (group->state != nullptr && group->state->runningInOwnedThread())
        {
          preserveAtExitOnSelfThread(std::move(group));
        }
        else
        {
          group->joinAll();
          if (group->state != nullptr)
          {
            group->state->shutdownOwnedServices();
            group->state->completeExternalJoinGate();
          }
        }
      }
    }

    [[nodiscard]] auto enqueueRetired(std::unique_ptr<WorkerGroup> group) noexcept -> std::unique_ptr<WorkerGroup>
    {
      if (group == nullptr)
      {
        return nullptr;
      }
      if (atExitDrained_.load(std::memory_order_acquire))
      {
        return group;
      }
      try
      {
        const std::scoped_lock lock(mutex_);
        if (atExitDrained_.load(std::memory_order_acquire))
        {
          return group;
        }
        retired_.push_back(std::move(group));
        return nullptr;
      }
      catch (...)
      {
        return group;
      }
    }

    auto reapFinished() noexcept -> void
    {
      std::vector<std::unique_ptr<WorkerGroup>> readyToJoin;
      {
        const std::scoped_lock lock(mutex_);
        auto it = retired_.begin();
        while (it != retired_.end())
        {
          if (*it != nullptr && (*it)->state != nullptr && (*it)->state->activeWorkers.load(std::memory_order_acquire) == 0)
          {
            readyToJoin.push_back(std::move(*it));
            it = retired_.erase(it);
          }
          else
          {
            ++it;
          }
        }
      }

      for (auto &group : readyToJoin)
      {
        group->joinAll();
        if (group->state != nullptr)
        {
          group->state->shutdownOwnedServices();
          group->state->completeExternalJoinGate();
        }
      }
    }

    auto joinForState(const std::shared_ptr<State> &targetState) noexcept -> void
    {
      if (targetState == nullptr)
      {
        return;
      }
      std::unique_ptr<WorkerGroup> matchingGroup;
      {
        const std::scoped_lock lock(mutex_);
        const auto it = std::find_if(
          retired_.begin(), retired_.end(), [&targetState](const std::unique_ptr<WorkerGroup> &entry) -> bool { return entry != nullptr && entry->state == targetState; });
        if (it != retired_.end())
        {
          matchingGroup = std::move(*it);
          retired_.erase(it);
        }
      }
      if (matchingGroup != nullptr)
      {
        matchingGroup->joinAll();
        targetState->shutdownOwnedServices();
        targetState->completeExternalJoinGate();
      }
    }

    auto preserveAtExitOnSelfThread(std::unique_ptr<WorkerGroup> group) noexcept -> void
    {
      if (group == nullptr)
      {
        return;
      }
      if (group->state != nullptr)
      {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds {250};
        while (group->state->activeWorkers.load(std::memory_order_acquire) > 1 && std::chrono::steady_clock::now() < deadline)
        {
          std::this_thread::yield();
        }
      }
      for (std::size_t idx = 0; idx < group->threads.size() && idx < group->exitedFlags.size(); ++idx)
      {
        if (group->exitedFlags[idx] != nullptr && group->exitedFlags[idx]->load(std::memory_order_acquire) && group->threads[idx].joinable())
        {
          try
          {
            group->threads[idx].join();
          }
          catch (...)
          {
            // Never throw during at-exit sibling worker join.
          }
        }
      }
      // Reached only when std::exit() is called from inside one of the runtime's own worker
      // threads: static destruction runs on that worker thread, so calling std::thread::~thread()
      // on the remaining self entry would terminate. Keeping it anchored in anchoredAtExit_
      // avoids std::terminate() and remains reachable as the process exits immediately afterward.
      const auto stateToComplete = group->state;
      try
      {
        const std::scoped_lock lock(mutex_);
        anchoredAtExit_.push_back(group.release());
      }
      catch (...)
      {
        const WorkerGroup *const leaked = group.release();
        (void)leaked;
      }
      if (stateToComplete != nullptr)
      {
        stateToComplete->completeExternalJoinGate();
      }
    }

  private:
    std::mutex mutex_;
    std::atomic<bool> atExitDrained_ {false};
    std::vector<std::unique_ptr<WorkerGroup>> retired_;
    std::vector<WorkerGroup *> anchoredAtExit_;
  };

  struct RetiredRegistryHolder
  {
    std::shared_ptr<RetiredRegistry> registry = std::make_shared<RetiredRegistry>();

    RetiredRegistryHolder() = default;
    ~RetiredRegistryHolder() noexcept
    {
      if (registry != nullptr)
      {
        registry->drainAtExit();
      }
    }

    RetiredRegistryHolder(const RetiredRegistryHolder &) = delete;
    auto operator=(const RetiredRegistryHolder &) -> RetiredRegistryHolder & = delete;
    RetiredRegistryHolder(RetiredRegistryHolder &&) = delete;
    auto operator=(RetiredRegistryHolder &&) -> RetiredRegistryHolder & = delete;
  };

  static auto retiredRegistryShared() -> std::shared_ptr<RetiredRegistry>
  {
    static const RetiredRegistryHolder holder;
    return holder.registry;
  }

  static auto retiredRegistryFor(const State &state) noexcept -> RetiredRegistry * { return static_cast<RetiredRegistry *>(state.retiredRegistry.get()); }
};
Runtime::Runtime(std::shared_ptr<State> state, std::unique_ptr<WorkerGroup> workers) noexcept
  : state_(std::move(state))
  , workers_(std::move(workers))
{
}

Runtime::~Runtime() noexcept
{
  shutdown();
}

auto Runtime::create(RuntimeOptions options) -> std::shared_ptr<Runtime>
{
  auto registry = WorkerGroup::retiredRegistryShared();
  registry->reapFinished();

  const std::size_t ioThreads = std::max<std::size_t>(1, options.ioThreads);
  std::size_t handlerThreads = options.handlerThreads;
  if (handlerThreads == 0)
  {
    const auto hardwareCount = static_cast<std::size_t>(std::thread::hardware_concurrency());
    handlerThreads = std::max<std::size_t>(kMinDefaultHandlerThreads, hardwareCount);
  }
  const std::size_t blockingThreads = std::max<std::size_t>(1, options.blockingThreads);

  auto state = std::make_shared<State>();
  state->mode = State::Mode::kOwnedPools;
  state->retiredRegistry = std::move(registry);
  state->errorReporter = std::move(options.errorReporter);
  state->ioContext = std::make_unique<ManagedIoContext>();
  state->handlerContext = std::make_unique<ManagedIoContext>();
  state->blockingContext = std::make_unique<ManagedIoContext>();
  state->serviceShutdownPendingLease = state->serviceShutdownGate.tryAcquire();
  state->serviceShutdownGate.close();
  state->externalJoinPendingLease = state->externalJoinGate.tryAcquire();
  state->externalJoinGate.close();

  state->ioWorkGuard.emplace(boost::asio::make_work_guard(state->ioContext->get_executor()));
  state->handlerWorkGuard.emplace(boost::asio::make_work_guard(state->handlerContext->get_executor()));
  state->blockingWorkGuard.emplace(boost::asio::make_work_guard(state->blockingContext->get_executor()));

  auto workers = std::make_unique<WorkerGroup>();
  workers->state = state;
  workers->threads.reserve(ioThreads + handlerThreads + blockingThreads);
  workers->exitedFlags.reserve(ioThreads + handlerThreads + blockingThreads);

  try
  {
    WorkerGroup::spawnPoolWorkers(state, *state->ioContext, ioThreads, "Runtime::io", workers->threads, workers->exitedFlags);
    WorkerGroup::spawnPoolWorkers(state, *state->handlerContext, handlerThreads, "Runtime::handler", workers->threads, workers->exitedFlags);
    WorkerGroup::spawnPoolWorkers(state, *state->blockingContext, blockingThreads, "Runtime::blocking", workers->threads, workers->exitedFlags);
  }
  catch (...)
  {
    state->stopOwnedContexts();
    workers->joinAll();
    state->shutdownOwnedServices();
    state->completeExternalJoinGate();
    throw;
  }

  return std::shared_ptr<Runtime>(new Runtime(std::move(state), std::move(workers)));
}

auto Runtime::shared() -> std::shared_ptr<Runtime>
{
  static const WorkerGroup::SharedRuntimeHolder holder;
  return holder.get();
}

auto Runtime::manual() -> std::shared_ptr<Runtime>
{
  auto state = std::make_shared<State>();
  state->mode = State::Mode::kManual;
  state->ioContext = std::make_unique<ManagedIoContext>();
  state->serviceShutdownPendingLease = state->serviceShutdownGate.tryAcquire();
  state->serviceShutdownGate.close();
  return std::shared_ptr<Runtime>(new Runtime(std::move(state), nullptr));
}

auto Runtime::adopt(boost::asio::any_io_executor ioExec, boost::asio::any_io_executor handlerExec, boost::asio::any_io_executor blockingExec) -> std::shared_ptr<Runtime>
{
  if (!ioExec || !handlerExec || !blockingExec)
  {
    throw std::invalid_argument("Runtime::adopt requires non-empty executors");
  }

  auto state = std::make_shared<State>();
  state->mode = State::Mode::kAdopted;
  state->servicesShutDownDone.store(true, std::memory_order_release);
  state->adoptedIo = std::move(ioExec);
  state->adoptedHandlers = std::move(handlerExec);
  state->adoptedBlocking = std::move(blockingExec);
  return std::shared_ptr<Runtime>(new Runtime(std::move(state), nullptr));
}

auto Runtime::isManual() const noexcept -> bool
{
  return state_ != nullptr && state_->mode == State::Mode::kManual;
}

auto Runtime::isShutdown() const noexcept -> bool
{
  return state_ == nullptr || state_->shutDown.load(std::memory_order_acquire);
}

auto Runtime::poll() -> std::size_t
{
  if (state_ == nullptr || state_->mode != State::Mode::kManual)
  {
    throw std::logic_error("Runtime::poll() is only valid on a manual runtime");
  }
  if (state_->shutDown.load(std::memory_order_acquire))
  {
    return 0;
  }
  if (state_->ioContext->stopped())
  {
    state_->ioContext->restart();
  }
  const std::size_t executed = state_->ioContext->poll();
  if (state_->shutDown.load(std::memory_order_acquire) && !state_->runningInOwnedThread())
  {
    state_->shutdownOwnedServices();
  }
  return executed;
}

auto Runtime::runOne() -> std::size_t
{
  if (state_ == nullptr || state_->mode != State::Mode::kManual)
  {
    throw std::logic_error("Runtime::runOne() is only valid on a manual runtime");
  }
  if (state_->shutDown.load(std::memory_order_acquire))
  {
    return 0;
  }
  if (state_->ioContext->stopped())
  {
    state_->ioContext->restart();
  }
  const std::size_t executed = state_->ioContext->poll_one();
  if (state_->shutDown.load(std::memory_order_acquire) && !state_->runningInOwnedThread())
  {
    state_->shutdownOwnedServices();
  }
  return executed;
}

auto Runtime::shutdown() noexcept -> void
{
  const std::shared_ptr<State> state = state_;
  if (state == nullptr)
  {
    return;
  }

  state->stopOwnedContexts();

  if (state->mode == State::Mode::kManual)
  {
    if (!state->runningInOwnedThread())
    {
      state->shutdownOwnedServices();
    }
    return;
  }

  if (state->mode == State::Mode::kAdopted)
  {
    return;
  }

  std::unique_ptr<WorkerGroup> localWorkers;
  if (state->runningInOwnedThread())
  {
    std::unique_ptr<WorkerGroup> preserveAtExit;
    auto *const registry = WorkerGroup::retiredRegistryFor(*state);
    {
      const std::scoped_lock lock(state->stopMutex);
      localWorkers = std::move(workers_);
      if (localWorkers != nullptr && registry != nullptr)
      {
        preserveAtExit = registry->enqueueRetired(std::move(localWorkers));
      }
    }
    if (registry != nullptr)
    {
      if (preserveAtExit != nullptr)
      {
        registry->preserveAtExitOnSelfThread(std::move(preserveAtExit));
      }
      else
      {
        registry->reapFinished();
      }
    }
    return;
  }

  {
    const std::scoped_lock lock(state->stopMutex);
    localWorkers = std::move(workers_);
  }

  if (localWorkers != nullptr)
  {
    localWorkers->joinAll();
    state->shutdownOwnedServices();
    state->completeExternalJoinGate();
    return;
  }

  if (state->serviceShutdownActiveFrames.isCurrentThreadActive())
  {
    return;
  }
  if (auto *registry = WorkerGroup::retiredRegistryFor(*state); registry != nullptr)
  {
    registry->joinForState(state);
  }
  state->externalJoinGate.join();
  state->shutdownOwnedServices();
}

auto Runtime::reportError(std::string_view component, std::string_view detail) const noexcept -> void
{
  if (state_ != nullptr)
  {
    sdk::reportError(state_->errorReporter, component, detail);
  }
}

static auto isExecutorRunningInCurrentThread(const boost::asio::any_io_executor &exec, const detail::AsyncScope &activeFrames) noexcept -> bool
{
  if (activeFrames.isCurrentThreadActive())
  {
    return true;
  }
  if (!exec)
  {
    return false;
  }
  if (const auto *ioExec = exec.target<boost::asio::io_context::executor_type>(); ioExec != nullptr)
  {
    return ioExec->running_in_this_thread();
  }
  auto &ctx = boost::asio::query(exec, boost::asio::execution::context);
  if (boost::asio::has_service<boost::asio::detail::scheduler>(ctx))
  {
    return boost::asio::use_service<boost::asio::detail::scheduler>(ctx).can_dispatch();
  }
  return false;
}

static auto isAdoptedExecutorStopped(const boost::asio::any_io_executor &exec) noexcept -> bool
{
  if (!exec)
  {
    return true;
  }
  if (const auto *ioExec = exec.target<boost::asio::io_context::executor_type>(); ioExec != nullptr)
  {
    return ioExec->context().stopped();
  }
  auto &ctx = boost::asio::query(exec, boost::asio::execution::context);
  if (boost::asio::has_service<boost::asio::detail::scheduler>(ctx))
  {
    return boost::asio::use_service<boost::asio::detail::scheduler>(ctx).stopped();
  }
  return false;
}

auto RuntimeIoAccess::isIoStopped(const Runtime &runtime) noexcept -> bool
{
  if (runtime.state_ == nullptr || runtime.state_->shutDown.load(std::memory_order_acquire))
  {
    return true;
  }
  if (runtime.state_->mode == Runtime::State::Mode::kManual)
  {
    return false;
  }
  if (runtime.state_->ioContext != nullptr)
  {
    return runtime.state_->ioContext->stopped();
  }
  if (runtime.state_->mode == Runtime::State::Mode::kAdopted)
  {
    return isAdoptedExecutorStopped(runtime.state_->adoptedIo);
  }
  return false;
}

auto RuntimeIoAccess::runningInHandlerThread(const Runtime &runtime) noexcept -> bool
{
  if (runtime.state_ == nullptr)
  {
    return false;
  }
  if (runtime.state_->mode == Runtime::State::Mode::kManual && runtime.state_->ioContext != nullptr)
  {
    return runtime.state_->ioContext->get_executor().running_in_this_thread();
  }
  if (runtime.state_->handlerContext != nullptr)
  {
    return runtime.state_->handlerContext->get_executor().running_in_this_thread();
  }
  if (runtime.state_->mode == Runtime::State::Mode::kAdopted)
  {
    return isExecutorRunningInCurrentThread(runtime.state_->adoptedHandlers, runtime.state_->adoptedHandlerFrames);
  }
  return false;
}

auto RuntimeIoAccess::runningInIoThread(const Runtime &runtime) noexcept -> bool
{
  if (runtime.state_ == nullptr)
  {
    return false;
  }
  // Manual and owned runtimes drive their handlers on ioContext (manual: the thread
  // that calls poll(); owned: the I/O workers); adopted runtimes on the caller's.
  if (runtime.state_->ioContext != nullptr)
  {
    return runtime.state_->ioContext->get_executor().running_in_this_thread();
  }
  if (runtime.state_->mode == Runtime::State::Mode::kAdopted)
  {
    // The adopted I/O executor carries no frame scope of its own (only the handler
    // wrapper does), so the executor's own answer decides.
    const detail::AsyncScope unframed;
    return isExecutorRunningInCurrentThread(runtime.state_->adoptedIo, unframed);
  }
  return false;
}

auto RuntimeIoAccess::isHandlerStopped(const Runtime &runtime) noexcept -> bool
{
  if (runtime.state_ == nullptr || runtime.state_->shutDown.load(std::memory_order_acquire))
  {
    return true;
  }
  if (runtime.state_->mode == Runtime::State::Mode::kManual)
  {
    return false;
  }
  const boost::asio::io_context *ctx = runtime.state_->handlerContext.get();
  if (ctx != nullptr)
  {
    return ctx->stopped();
  }
  if (runtime.state_->mode == Runtime::State::Mode::kAdopted)
  {
    return isAdoptedExecutorStopped(runtime.state_->adoptedHandlers);
  }
  return false;
}

}  // namespace mcp::runtime

namespace boost::asio::traits
{

// Fallback-path specializations for the two executors nested in Runtime::State.
//
// Asio gates its expression-SFINAE trait deduction on MSVC to C++20 mode (asio
// detail/config.hpp: BOOST_ASIO_HAS_WORKING_EXPRESSION_SFINAE needs _MSC_VER >= 1929
// AND _MSVC_LANG >= 202000). The SDK is C++17 on MSVC, so there every detection
// trait (query_member, require_member, prefer_member, execute_member,
// equality_comparable) falls back to the user-specialisation path - which Asio
// fills in for its own types but not for ours. Without these specializations
// is_executor is false for both executors and any_io_executor's polymorphic
// constructor SFINAE-rejects them: the MSVC-only C2440 of pipelines 32671/32677
// and the all-false clause map of 32683. Forcing the deduced path on MSVC/C++17
// instead breaks Asio's own machinery (pipeline 32686: C3889 in
// strand_executor_service, C2665 in io_object_impl, C2664 for io_context's own
// executor) - Asio's C++20 gate on MSVC is a real workaround, not conservatism.
//
// Each specialization mirrors exactly what the member it describes does. The
// guards keep them out of the deduced builds (GCC, Clang, MSVC C++20), where
// Asio deduces the same facts from the members themselves. Documented pattern:
// Boost.Asio "Proposed Standard Executors", section "Traits for Deducing
// Conformance to the Executor Concept".

using RuntimeOwnedExecutor = mcp::runtime::Runtime::State::OwnedExecutor;
using RuntimeAdoptedExecutor = mcp::runtime::Runtime::State::AdoptedExecutorWrapper<boost::asio::any_io_executor>;

#if !defined(BOOST_ASIO_HAS_DEDUCED_EXECUTE_MEMBER_TRAIT)
template<typename Function>
struct execute_member<RuntimeOwnedExecutor, Function>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef void result_type;
};

template<typename Function>
struct execute_member<RuntimeAdoptedExecutor, Function>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef void result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_EXECUTE_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_EQUALITY_COMPARABLE_TRAIT)
template<>
struct equality_comparable<RuntimeOwnedExecutor>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
};

template<>
struct equality_comparable<RuntimeAdoptedExecutor>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_EQUALITY_COMPARABLE_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_QUERY_MEMBER_TRAIT)
template<>
struct query_member<RuntimeOwnedExecutor, boost::asio::execution::context_as_t<boost::asio::execution_context &>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef boost::asio::execution_context &result_type;
};

template<>
struct query_member<RuntimeAdoptedExecutor, boost::asio::execution::context_as_t<boost::asio::execution_context &>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef boost::asio::query_result_t<const boost::asio::any_io_executor &, boost::asio::execution::context_as_t<boost::asio::execution_context &>> result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_QUERY_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_REQUIRE_MEMBER_TRAIT)
template<>
struct require_member<RuntimeOwnedExecutor, boost::asio::execution::blocking_t::never_t>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef RuntimeOwnedExecutor result_type;
};

template<>
struct require_member<RuntimeAdoptedExecutor, boost::asio::execution::blocking_t::never_t>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef RuntimeAdoptedExecutor result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_REQUIRE_MEMBER_TRAIT)

#if !defined(BOOST_ASIO_HAS_DEDUCED_PREFER_MEMBER_TRAIT)
// The five prefer_only properties of any_io_executor's supportable set. The owned
// executor's members copy itself (the blocking preference clears blockingNever;
// the outstanding-work preferences and the relationship preferences copy the
// flag); the wrapper's forwarding templates return the wrapper around the inner
// result - any_io_executor for every property in the set.
template<>
struct prefer_member<RuntimeOwnedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef RuntimeOwnedExecutor result_type;
};

template<>
struct prefer_member<RuntimeOwnedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef RuntimeOwnedExecutor result_type;
};

template<>
struct prefer_member<RuntimeOwnedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef RuntimeOwnedExecutor result_type;
};

template<>
struct prefer_member<RuntimeOwnedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef RuntimeOwnedExecutor result_type;
};

template<>
struct prefer_member<RuntimeOwnedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = true;
  typedef RuntimeOwnedExecutor result_type;
};

template<>
struct prefer_member<RuntimeAdoptedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef RuntimeAdoptedExecutor result_type;
};

template<>
struct prefer_member<RuntimeAdoptedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef RuntimeAdoptedExecutor result_type;
};

template<>
struct prefer_member<RuntimeAdoptedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef RuntimeAdoptedExecutor result_type;
};

template<>
struct prefer_member<RuntimeAdoptedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef RuntimeAdoptedExecutor result_type;
};

template<>
struct prefer_member<RuntimeAdoptedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>
{
  static constexpr bool is_valid = true;
  static constexpr bool is_noexcept = false;
  typedef RuntimeAdoptedExecutor result_type;
};
#endif  // !defined(BOOST_ASIO_HAS_DEDUCED_PREFER_MEMBER_TRAIT)

}  // namespace boost::asio::traits

// The executor-returning methods and the clause probes follow the specializations:
// an explicit specialization must be declared before the instantiation point that
// uses it, and the conversions below are the first uses.
namespace mcp::runtime
{

auto Runtime::ioExecutor() const -> boost::asio::any_io_executor
{
  if (state_->mode == State::Mode::kAdopted)
  {
    return State::AdoptedExecutorWrapper<boost::asio::any_io_executor>(state_->adoptedIo, state_);
  }
  return State::OwnedExecutor(state_, State::OwnedPoolKind::kIo);
}

auto Runtime::handlerExecutor() const -> boost::asio::any_io_executor
{
  if (state_->mode == State::Mode::kAdopted)
  {
    return State::AdoptedExecutorWrapper<boost::asio::any_io_executor>(state_->adoptedHandlers, state_, &state_->adoptedHandlerFrames);
  }
  return State::OwnedExecutor(state_, State::OwnedPoolKind::kHandler);
}

auto Runtime::blockingExecutor() const -> boost::asio::any_io_executor
{
  if (state_->mode == State::Mode::kAdopted)
  {
    return State::AdoptedExecutorWrapper<boost::asio::any_io_executor>(state_->adoptedBlocking, state_);
  }
  return State::OwnedExecutor(state_, State::OwnedPoolKind::kBlocking);
}

// ---- TEMPORARY MSVC clause diagnostic (probe round 1; revert after the Windows lane reports) ----
using DiagWrapper = Runtime::State::AdoptedExecutorWrapper<boost::asio::any_io_executor>;
using DiagProps = boost::asio::any_io_executor::supportable_properties_type;
static_assert(boost::asio::execution::is_executor<Runtime::State::OwnedExecutor>::value, "DIAG-A1: is_executor<OwnedExecutor> is FALSE");
static_assert(boost::asio::execution::is_executor<DiagWrapper>::value, "DIAG-A2: is_executor<AdoptedExecutorWrapper> is FALSE");
static_assert(boost::asio::execution::detail::is_valid_target_executor<Runtime::State::OwnedExecutor, DiagProps>::value,
              "DIAG-A3: is_valid_target_executor<OwnedExecutor> is FALSE");
static_assert(boost::asio::execution::detail::is_valid_target_executor<DiagWrapper, DiagProps>::value, "DIAG-A4: is_valid_target_executor<DiagWrapper> is FALSE");
static_assert(boost::asio::can_query<const Runtime::State::OwnedExecutor &, boost::asio::execution::context_as_t<boost::asio::execution_context &>>::value,
              "DIAG-B1: can_query context_as is FALSE");
static_assert(boost::asio::can_require<const Runtime::State::OwnedExecutor &, boost::asio::execution::blocking_t::never_t>::value, "DIAG-B2: can_require blocking_never is FALSE");
static_assert(boost::asio::can_prefer<const Runtime::State::OwnedExecutor &, boost::asio::execution::blocking_t::never_t>::value, "DIAG-B3: can_prefer blocking_never is FALSE");
static_assert(boost::asio::can_prefer<const Runtime::State::OwnedExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::blocking_t::possibly_t>>::value,
              "DIAG-B4: can_prefer prefer_only_possibly is FALSE");
static_assert(boost::asio::can_prefer<const Runtime::State::OwnedExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>::value,
              "DIAG-B5: can_prefer prefer_only_tracked is FALSE");
static_assert(boost::asio::can_prefer<const Runtime::State::OwnedExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::untracked_t>>::value,
              "DIAG-B6: can_prefer prefer_only_untracked is FALSE");
static_assert(boost::asio::can_prefer<const Runtime::State::OwnedExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::fork_t>>::value,
              "DIAG-B7: can_prefer prefer_only_fork is FALSE");
static_assert(boost::asio::can_prefer<const Runtime::State::OwnedExecutor &, boost::asio::execution::prefer_only<boost::asio::execution::relationship_t::continuation_t>>::value,
              "DIAG-B8: can_prefer prefer_only_continuation is FALSE");
static_assert(boost::asio::can_query<const DiagWrapper &, boost::asio::execution::context_as_t<boost::asio::execution_context &>>::value,
              "DIAG-C1: wrapper can_query context_as is FALSE");
static_assert(boost::asio::can_prefer<const DiagWrapper &, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>::value,
              "DIAG-C2: wrapper can_prefer prefer_only_tracked is FALSE");
static_assert(boost::asio::traits::query_member<Runtime::State::OwnedExecutor, boost::asio::execution::context_as_t<boost::asio::execution_context &>>::is_valid,
              "DIAG-D1: query_member context_as is FALSE");
static_assert(
  boost::asio::traits::prefer_member<Runtime::State::OwnedExecutor, boost::asio::execution::prefer_only<boost::asio::execution::outstanding_work_t::tracked_t>>::is_valid,
  "DIAG-D2: prefer_member prefer_only_tracked is FALSE");
static_assert(boost::asio::traits::require_member<Runtime::State::OwnedExecutor, boost::asio::execution::blocking_t::never_t>::is_valid,
              "DIAG-D3: require_member blocking_never is FALSE");

}  // namespace mcp::runtime
