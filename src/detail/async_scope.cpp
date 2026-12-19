#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "mcp/detail/async_scope.hpp"

namespace mcp::detail
{

struct AsyncScope::State : std::enable_shared_from_this<AsyncScope::State>
{
  std::mutex mutex;
  std::condition_variable condition;
  std::size_t activeCount = 0;
  std::size_t joinedFrameCount = 0;
  std::uint64_t satisfiedEpoch = 0;
  bool closed = false;
  std::vector<std::weak_ptr<State>> children;
  std::vector<std::function<void()>> onEmptyCallbacks;
  std::vector<std::function<void()>> onIdleCallbacks;

  static auto currentThreadTopFrame() noexcept -> Frame *&
  {
    thread_local Frame *topFrame = nullptr;
    return topFrame;
  }

  auto releaseOne(bool wasMarkedJoining) noexcept -> void
  {
    std::vector<std::function<void()>> emptyCallbacksToRun;
    std::vector<std::function<void()>> idleCallbacksToRun;
    {
      const std::scoped_lock lock(mutex);
      if (wasMarkedJoining && joinedFrameCount > 0)
      {
        --joinedFrameCount;
      }
      --activeCount;
      if (joinedFrameCount > 0 && activeCount <= joinedFrameCount)
      {
        ++satisfiedEpoch;
      }
      if (activeCount == 0 && closed && !onEmptyCallbacks.empty())
      {
        emptyCallbacksToRun.swap(onEmptyCallbacks);
      }
      if (activeCount == 0 && !onIdleCallbacks.empty())
      {
        idleCallbacksToRun.swap(onIdleCallbacks);
      }
    }
    condition.notify_all();
    for (const std::vector<std::function<void()>> *callbacksToRun : {&emptyCallbacksToRun, &idleCallbacksToRun})
    {
      for (const auto &callback : *callbacksToRun)
      {
        if (callback)
        {
          try
          {
            callback();
          }
          catch (...)
          {
            // onEmpty and onIdle callbacks must not propagate exceptions out of scope teardown.
          }
        }
      }
    }
  }

  // NOLINTNEXTLINE(misc-no-recursion)
  auto closeCascade() noexcept -> void
  {
    std::vector<std::weak_ptr<State>> localChildren;
    std::vector<std::function<void()>> callbacksToRun;
    {
      const std::scoped_lock lock(mutex);
      closed = true;
      localChildren = std::move(children);
      if (activeCount == 0 && !onEmptyCallbacks.empty())
      {
        callbacksToRun.swap(onEmptyCallbacks);
      }
    }
    condition.notify_all();

    for (const auto &weakChild : localChildren)
    {
      if (const auto child = weakChild.lock())
      {
        child->closeCascade();
      }
    }

    for (const auto &callback : callbacksToRun)
    {
      if (callback)
      {
        try
        {
          callback();
        }
        catch (...)
        {
          // Suppress exceptions from onEmpty observers during close().
        }
      }
    }
  }

  auto markCurrentThreadJoiningLocked() noexcept -> std::size_t
  {
    std::size_t selfFrames = 0;
    std::size_t newlyMarked = 0;
    for (Frame *cursor = currentThreadTopFrame(); cursor != nullptr; cursor = cursor->previous)
    {
      if (cursor->state == this)
      {
        ++selfFrames;
        if (cursor->joinDepth++ == 0)
        {
          ++joinedFrameCount;
          ++newlyMarked;
        }
      }
    }
    if (selfFrames > 0 && activeCount <= joinedFrameCount)
    {
      ++satisfiedEpoch;
      condition.notify_all();
    }
    else if (newlyMarked > 0)
    {
      condition.notify_all();
    }
    return selfFrames;
  }

  auto unmarkCurrentThreadJoiningLocked() noexcept -> void
  {
    for (Frame *cursor = currentThreadTopFrame(); cursor != nullptr; cursor = cursor->previous)
    {
      if (cursor->state == this && cursor->joinDepth > 0)
      {
        --cursor->joinDepth;
        if (cursor->joinDepth == 0 && joinedFrameCount > 0)
        {
          --joinedFrameCount;
        }
      }
    }
  }
};

AsyncScope::Invocation::Invocation(ConstructTag /*tag*/, std::shared_ptr<State> state) noexcept
  : state_(std::move(state))
{
  Frame *&top = State::currentThreadTopFrame();
  frame_.state = state_.get();
  frame_.previous = top;
  frame_.joinDepth = 0;
  top = &frame_;
}

AsyncScope::Invocation::~Invocation() noexcept
{
  Frame *&top = State::currentThreadTopFrame();
  if (top == &frame_)
  {
    top = frame_.previous;
  }
  else
  {
    for (Frame *cursor = top; cursor != nullptr; cursor = cursor->previous)
    {
      if (cursor->previous == &frame_)
      {
        cursor->previous = frame_.previous;
        break;
      }
    }
  }

  if (state_ != nullptr && !frame_.holdTransferred)
  {
    state_->releaseOne(frame_.joinDepth > 0);
  }
}

AsyncScope::Lease::Lease(std::shared_ptr<State> state) noexcept
  : state_(std::move(state))
{
}

AsyncScope::Lease::~Lease() noexcept
{
  release();
}

AsyncScope::Lease::Lease(Lease &&other) noexcept
  : state_(std::move(other.state_))
{
}

auto AsyncScope::Lease::operator=(Lease &&other) noexcept -> Lease &
{
  if (this != &other)
  {
    release();
    state_ = std::move(other.state_);
  }
  return *this;
}

auto AsyncScope::Lease::release() noexcept -> void
{
  if (state_ != nullptr)
  {
    const auto local = std::move(state_);
    local->releaseOne(/*wasMarkedJoining=*/false);
  }
}

auto AsyncScope::adopt(Lease &&lease) noexcept -> std::optional<Invocation>
{
  Lease owned = std::move(lease);
  if (owned.state_ == nullptr)
  {
    return std::nullopt;
  }
  return std::optional<Invocation>(std::in_place, ConstructTag {}, std::move(owned.state_));
}

auto AsyncScope::transferToLease(Invocation &invocation) noexcept -> Lease
{
  const std::shared_ptr<State> state = invocation.state_;
  invocation.frame_.holdTransferred = true;
  return Lease(state);
}

AsyncScope::AsyncScope()
  : state_(std::make_shared<State>())
{
}

AsyncScope::AsyncScope(std::shared_ptr<State> state) noexcept
  : state_(std::move(state))
{
}

AsyncScope::~AsyncScope() noexcept
{
  if (state_ != nullptr)
  {
    state_->closeCascade();
  }
}

AsyncScope::AsyncScope(AsyncScope &&other) noexcept
  : state_(std::move(other.state_))
{
}

auto AsyncScope::operator=(AsyncScope &&other) noexcept -> AsyncScope &
{
  if (this != &other)
  {
    if (state_ != nullptr)
    {
      state_->closeCascade();
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

auto AsyncScope::createChild() -> AsyncScope
{
  auto childState = std::make_shared<State>();
  if (state_ == nullptr)
  {
    childState->closed = true;
    return AsyncScope(std::move(childState));
  }

  const std::scoped_lock lock(state_->mutex);
  if (state_->closed)
  {
    childState->closed = true;
  }
  else
  {
    state_->children.erase(std::remove_if(state_->children.begin(), state_->children.end(), [](const std::weak_ptr<State> &entry) -> bool { return entry.expired(); }),
                           state_->children.end());
    state_->children.push_back(childState);
  }
  return AsyncScope(std::move(childState));
}

auto AsyncScope::tryEnter() -> std::optional<Invocation>
{
  if (state_ == nullptr)
  {
    return std::nullopt;
  }

  {
    const std::scoped_lock lock(state_->mutex);
    if (state_->closed)
    {
      return std::nullopt;
    }
    ++state_->activeCount;
  }
  return std::optional<Invocation>(std::in_place, ConstructTag {}, state_);
}

auto AsyncScope::tryAcquire() noexcept -> std::optional<Lease>
{
  if (!tryAcquireRaw())
  {
    return std::nullopt;
  }
  return Lease(state_);
}

auto AsyncScope::tryAcquireRaw() noexcept -> bool
{
  if (state_ == nullptr)
  {
    return false;
  }

  const std::scoped_lock lock(state_->mutex);
  if (state_->closed)
  {
    return false;
  }
  ++state_->activeCount;
  return true;
}

auto AsyncScope::duplicateRaw() noexcept -> void
{
  if (state_ == nullptr)
  {
    return;
  }
  const std::scoped_lock lock(state_->mutex);
  ++state_->activeCount;
}

auto AsyncScope::releaseRaw() noexcept -> void
{
  if (state_ != nullptr)
  {
    state_->releaseOne(/*wasMarkedJoining=*/false);
  }
}
auto AsyncScope::close() noexcept -> void
{
  if (state_ != nullptr)
  {
    state_->closeCascade();
  }
}

auto AsyncScope::isClosed() const noexcept -> bool
{
  if (state_ == nullptr)
  {
    return true;
  }
  const std::scoped_lock lock(state_->mutex);
  return state_->closed;
}

auto AsyncScope::isCurrentThreadActive() const noexcept -> bool
{
  if (state_ == nullptr)
  {
    return false;
  }
  const State *const rawState = state_.get();
  for (const Frame *cursor = State::currentThreadTopFrame(); cursor != nullptr; cursor = cursor->previous)
  {
    if (cursor->state == rawState)
    {
      return true;
    }
  }
  return false;
}

auto AsyncScope::join() noexcept -> void
{
  if (state_ == nullptr)
  {
    return;
  }

  State *const rawState = state_.get();
  std::unique_lock lock(rawState->mutex);
  const std::uint64_t waitEpoch = rawState->satisfiedEpoch;
  const std::size_t selfFrames = rawState->markCurrentThreadJoiningLocked();

  if (selfFrames == 0)
  {
    rawState->condition.wait(lock, [rawState]() -> bool { return rawState->activeCount == 0; });
    return;
  }

  rawState->condition.wait(lock, [rawState, waitEpoch]() -> bool { return rawState->satisfiedEpoch > waitEpoch || rawState->activeCount <= rawState->joinedFrameCount; });
  if (rawState->satisfiedEpoch == waitEpoch && rawState->activeCount <= rawState->joinedFrameCount)
  {
    ++rawState->satisfiedEpoch;
    rawState->condition.notify_all();
  }
  rawState->unmarkCurrentThreadJoiningLocked();
}

auto AsyncScope::join(std::chrono::milliseconds timeout) noexcept -> bool
{
  if (state_ == nullptr)
  {
    return true;
  }

  State *const rawState = state_.get();
  std::unique_lock lock(rawState->mutex);
  const std::uint64_t waitEpoch = rawState->satisfiedEpoch;
  const std::size_t selfFrames = rawState->markCurrentThreadJoiningLocked();

  if (selfFrames == 0)
  {
    return rawState->condition.wait_for(lock, timeout, [rawState]() -> bool { return rawState->activeCount == 0; });
  }

  const bool joined = rawState->condition.wait_for(
    lock, timeout, [rawState, waitEpoch]() -> bool { return rawState->satisfiedEpoch > waitEpoch || rawState->activeCount <= rawState->joinedFrameCount; });
  if (joined && rawState->satisfiedEpoch == waitEpoch && rawState->activeCount <= rawState->joinedFrameCount)
  {
    ++rawState->satisfiedEpoch;
    rawState->condition.notify_all();
  }
  rawState->unmarkCurrentThreadJoiningLocked();
  return joined;
}

auto AsyncScope::joinUntil(const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool
{
  if (!deadline.has_value())
  {
    join();
    return true;
  }

  const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
  return join(std::max(left, std::chrono::milliseconds::zero()));
}

auto AsyncScope::onEmpty(std::function<void()> callback) -> void
{
  if (!callback)
  {
    return;
  }

  if (state_ != nullptr)
  {
    const std::scoped_lock lock(state_->mutex);
    if (!state_->closed || state_->activeCount > 0)
    {
      state_->onEmptyCallbacks.push_back(std::move(callback));
      return;
    }
  }
  callback();
}

auto AsyncScope::onIdle(std::function<void()> callback) -> void
{
  if (!callback)
  {
    return;
  }

  if (state_ != nullptr)
  {
    const std::scoped_lock lock(state_->mutex);
    if (state_->activeCount > 0)
    {
      state_->onIdleCallbacks.push_back(std::move(callback));
      return;
    }
  }
  callback();
}

}  // namespace mcp::detail
