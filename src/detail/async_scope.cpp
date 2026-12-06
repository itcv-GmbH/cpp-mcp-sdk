#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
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
  bool closed = false;
  std::vector<std::weak_ptr<State>> children;
  std::vector<std::function<void()>> onEmptyCallbacks;

  static auto currentThreadTopFrame() noexcept -> Frame *&
  {
    thread_local Frame *topFrame = nullptr;
    return topFrame;
  }

  auto releaseOne(bool wasMarkedJoining) noexcept -> void
  {
    std::vector<std::function<void()>> callbacksToRun;
    {
      const std::scoped_lock lock(mutex);
      if (wasMarkedJoining && joinedFrameCount > 0)
      {
        --joinedFrameCount;
      }
      --activeCount;
      if (activeCount == 0 && closed && !onEmptyCallbacks.empty())
      {
        callbacksToRun.swap(onEmptyCallbacks);
      }
    }
    condition.notify_all();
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
          // onEmpty callbacks must not propagate exceptions out of scope teardown.
        }
      }
    }
  }

  auto closeCascade() noexcept -> void
  {
    std::vector<std::shared_ptr<State>> worklist;
    std::vector<std::function<void()>> callbacksToRun;
    worklist.push_back(shared_from_this());

    while (!worklist.empty())
    {
      const std::shared_ptr<State> current = std::move(worklist.back());
      worklist.pop_back();
      {
        const std::scoped_lock lock(current->mutex);
        current->closed = true;
        for (const auto &weakChild : current->children)
        {
          if (auto child = weakChild.lock())
          {
            worklist.push_back(std::move(child));
          }
        }
        current->children.clear();
        if (current->activeCount == 0 && !current->onEmptyCallbacks.empty())
        {
          for (auto &callback : current->onEmptyCallbacks)
          {
            callbacksToRun.push_back(std::move(callback));
          }
          current->onEmptyCallbacks.clear();
        }
      }
      current->condition.notify_all();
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
};

AsyncScope::Invocation::Invocation(ConstructTag /*tag*/, std::shared_ptr<State> state) noexcept
  : state_(std::move(state))
{
  Frame *&top = State::currentThreadTopFrame();
  frame_.state = state_.get();
  frame_.previous = top;
  frame_.markedJoining = false;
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

  if (state_ != nullptr)
  {
    state_->releaseOne(frame_.markedJoining);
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

auto AsyncScope::tryAcquire() -> std::optional<Lease>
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
  return Lease(state_);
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

auto AsyncScope::join() noexcept -> void
{
  if (state_ == nullptr)
  {
    return;
  }

  State *const rawState = state_.get();
  std::size_t selfFrames = 0;
  std::size_t newlyMarked = 0;

  std::unique_lock lock(rawState->mutex);
  for (Frame *cursor = State::currentThreadTopFrame(); cursor != nullptr; cursor = cursor->previous)
  {
    if (cursor->state == rawState)
    {
      ++selfFrames;
      if (!cursor->markedJoining)
      {
        cursor->markedJoining = true;
        ++rawState->joinedFrameCount;
        ++newlyMarked;
      }
    }
  }

  if (newlyMarked > 0)
  {
    rawState->condition.notify_all();
  }

  if (selfFrames == 0)
  {
    rawState->condition.wait(lock, [rawState]() -> bool { return rawState->activeCount == 0; });
  }
  else
  {
    rawState->condition.wait(lock, [rawState]() -> bool { return rawState->activeCount <= rawState->joinedFrameCount; });
  }
}

auto AsyncScope::join(std::chrono::milliseconds timeout) noexcept -> bool
{
  if (state_ == nullptr)
  {
    return true;
  }

  State *const rawState = state_.get();
  std::vector<Frame *> newlyMarkedFrames;
  std::size_t selfFrames = 0;

  for (Frame *cursor = State::currentThreadTopFrame(); cursor != nullptr; cursor = cursor->previous)
  {
    if (cursor->state == rawState)
    {
      ++selfFrames;
      if (!cursor->markedJoining)
      {
        newlyMarkedFrames.push_back(cursor);
      }
    }
  }

  std::unique_lock lock(rawState->mutex);
  for (Frame *frame : newlyMarkedFrames)
  {
    frame->markedJoining = true;
    ++rawState->joinedFrameCount;
  }

  if (!newlyMarkedFrames.empty())
  {
    rawState->condition.notify_all();
  }

  bool joined = false;
  if (selfFrames == 0)
  {
    joined = rawState->condition.wait_for(lock, timeout, [rawState]() -> bool { return rawState->activeCount == 0; });
  }
  else
  {
    joined = rawState->condition.wait_for(lock, timeout, [rawState]() -> bool { return rawState->activeCount <= rawState->joinedFrameCount; });
  }

  if (!joined && !newlyMarkedFrames.empty())
  {
    for (Frame *frame : newlyMarkedFrames)
    {
      if (frame->markedJoining)
      {
        frame->markedJoining = false;
        if (rawState->joinedFrameCount > 0)
        {
          --rawState->joinedFrameCount;
        }
      }
    }
  }

  return joined;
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

}  // namespace mcp::detail
