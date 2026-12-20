#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "mcp/detail/cancel_source.hpp"

#include <boost/asio/post.hpp>

namespace mcp::detail
{

struct CancelSource::SlotState
{
  /// Unset for a callback that runs on the cancelling thread (Token::subscribeInline()).
  std::optional<Strand> strand;
  Callback callback;
  std::atomic<bool> active {true};

  SlotState(std::optional<Strand> strandIn, Callback callbackIn)
    : strand(std::move(strandIn))
    , callback(std::move(callbackIn))
  {
  }

  auto invokeIfActive() noexcept -> void
  {
    if (!active.exchange(false, std::memory_order_acq_rel))
    {
      return;
    }
    const Callback local = std::move(callback);
    if (!local)
    {
      return;
    }
    try
    {
      local();
    }
    catch (...)
    {
      // Cancellation callbacks must not escape onto executor worker threads.
    }
  }
  /// Runs an inline callback on the calling thread; posts any other one onto its strand.
  static auto deliver(const std::shared_ptr<SlotState> &slot) noexcept -> void
  {
    if (slot == nullptr)
    {
      return;
    }
    if (!slot->strand.has_value())
    {
      slot->invokeIfActive();
      return;
    }
    try
    {
      boost::asio::post(*slot->strand, [slot]() -> void { slot->invokeIfActive(); });
    }
    catch (...)
    {
      // Executor rejected post (e.g., runtime shut down).
    }
  }
};

struct CancelSource::State : std::enable_shared_from_this<CancelSource::State>
{
  using SlotEntry = std::pair<std::uint64_t, std::shared_ptr<SlotState>>;

  std::mutex mutex;
  std::atomic<bool> cancelled {false};
  std::uint64_t nextId = 1;
  std::vector<SlotEntry> slots;
  std::vector<std::weak_ptr<State>> children;

  // NOLINTNEXTLINE(misc-no-recursion)
  auto cancelCascade() noexcept -> void
  {
    std::vector<SlotEntry> localSlots;
    std::vector<std::weak_ptr<State>> localChildren;
    {
      const std::scoped_lock lock(mutex);
      if (cancelled.exchange(true, std::memory_order_acq_rel))
      {
        return;
      }
      localSlots = std::move(slots);
      localChildren = std::move(children);
    }

    for (const auto &entry : localSlots)
    {
      SlotState::deliver(entry.second);
    }

    for (const auto &weakChild : localChildren)
    {
      if (const auto child = weakChild.lock())
      {
        child->cancelCascade();
      }
    }
  }
};

CancelSource::Registration::Registration(std::weak_ptr<State> state, std::uint64_t slotId, std::shared_ptr<SlotState> slot) noexcept
  : state_(std::move(state))
  , slotId_(slotId)
  , slot_(std::move(slot))
{
}

CancelSource::Registration::~Registration() noexcept
{
  release();
}

CancelSource::Registration::Registration(Registration &&other) noexcept
  : state_(std::move(other.state_))
  , slotId_(other.slotId_)
  , slot_(std::move(other.slot_))
{
  other.slotId_ = 0;
}

auto CancelSource::Registration::operator=(Registration &&other) noexcept -> Registration &
{
  if (this != &other)
  {
    release();
    state_ = std::move(other.state_);
    slotId_ = other.slotId_;
    slot_ = std::move(other.slot_);
    other.slotId_ = 0;
  }
  return *this;
}

auto CancelSource::Registration::release() noexcept -> void
{
  if (slot_ == nullptr)
  {
    return;
  }

  slot_->active.store(false, std::memory_order_release);
  if (const auto state = state_.lock())
  {
    const std::scoped_lock lock(state->mutex);
    const auto slotIt = std::find_if(state->slots.begin(), state->slots.end(), [id = slotId_](const State::SlotEntry &entry) -> bool { return entry.first == id; });
    if (slotIt != state->slots.end())
    {
      state->slots.erase(slotIt);
    }
  }
  slot_.reset();
  state_.reset();
  slotId_ = 0;
}

CancelSource::Token::Token(std::shared_ptr<State> state) noexcept
  : state_(std::move(state))
{
}

auto CancelSource::Token::canBeCancelled() const noexcept -> bool
{
  return state_ != nullptr;
}

auto CancelSource::Token::isCancelled() const noexcept -> bool
{
  return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}

auto CancelSource::Token::subscribe(Strand strand, Callback callback) const -> Registration
{
  if (state_ == nullptr || !callback)
  {
    return {};
  }
  return add(std::make_shared<SlotState>(std::move(strand), std::move(callback)));
}

auto CancelSource::Token::subscribeInline(Callback callback) const -> Registration
{
  if (state_ == nullptr || !callback)
  {
    return {};
  }
  return add(std::make_shared<SlotState>(std::nullopt, std::move(callback)));
}

auto CancelSource::Token::add(std::shared_ptr<SlotState> slot) const -> Registration
{
  bool alreadyCancelled = false;
  std::uint64_t slotId = 0;
  {
    const std::scoped_lock lock(state_->mutex);
    if (state_->cancelled.load(std::memory_order_acquire))
    {
      alreadyCancelled = true;
    }
    else
    {
      slotId = state_->nextId++;
      state_->slots.emplace_back(slotId, slot);
    }
  }

  if (alreadyCancelled)
  {
    SlotState::deliver(slot);
    return {state_, 0, std::move(slot)};
  }

  return {state_, slotId, std::move(slot)};
}

struct CancelSource::AsioSignalBridge::Guard
{
  boost::asio::cancellation_signal *signal = nullptr;
  boost::asio::cancellation_type_t cancellationType = boost::asio::cancellation_type::all;
  bool alive = true;
};

CancelSource::AsioSignalBridge::AsioSignalBridge(const Token &token, Strand strand, boost::asio::cancellation_type_t type)
  : guard_(std::make_shared<Guard>())
{
  guard_->signal = &signal_;
  guard_->cancellationType = type;

  if (token.canBeCancelled())
  {
    const std::weak_ptr<Guard> weakGuard = guard_;
    registration_ = token.subscribe(std::move(strand),
                                    [weakGuard]() -> void
                                    {
                                      if (const auto locked = weakGuard.lock())
                                      {
                                        if (locked->alive && locked->signal != nullptr)
                                        {
                                          locked->signal->emit(locked->cancellationType);
                                        }
                                      }
                                    });
  }
}

CancelSource::AsioSignalBridge::~AsioSignalBridge() noexcept
{
  release();
}

auto CancelSource::AsioSignalBridge::release() noexcept -> void
{
  registration_.release();
  if (guard_ != nullptr)
  {
    guard_->alive = false;
    guard_->signal = nullptr;
    guard_.reset();
  }
}

CancelSource::CancelSource()
  : state_(std::make_shared<State>())
{
}

CancelSource::CancelSource(std::shared_ptr<State> state) noexcept
  : state_(std::move(state))
{
}

auto CancelSource::createChild() const -> CancelSource
{
  auto childState = std::make_shared<State>();
  if (state_ == nullptr)
  {
    return CancelSource(std::move(childState));
  }

  const std::scoped_lock lock(state_->mutex);
  if (state_->cancelled.load(std::memory_order_acquire))
  {
    childState->cancelled.store(true, std::memory_order_release);
  }
  else
  {
    state_->children.erase(std::remove_if(state_->children.begin(), state_->children.end(), [](const std::weak_ptr<State> &entry) -> bool { return entry.expired(); }),
                           state_->children.end());
    state_->children.push_back(childState);
  }
  return CancelSource(std::move(childState));
}

auto CancelSource::token() const noexcept -> Token
{
  return Token(state_);
}

auto CancelSource::isCancelled() const noexcept -> bool
{
  return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}

auto CancelSource::cancel() noexcept -> void
{
  if (state_ != nullptr)
  {
    state_->cancelCascade();
  }
}

}  // namespace mcp::detail
