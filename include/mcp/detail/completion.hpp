#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>

namespace mcp::detail
{

enum class CompletionStatus : std::uint8_t
{
  kDropped,
  kCancelled,
  kStopped,
  kError,
};

/**
 * @brief Move-only, exactly-once completion handler bound to an executor.
 *
 * Internal SDK primitive (`mcp::detail`, no ABI or API stability promise).
 *
 * - Delivering a value or error schedules the handler onto the bound executor (or runs inline when
 *   no executor is bound).
 * - Invoking a `Completion` more than once aborts in debug builds (`!NDEBUG`) and is ignored in
 *   release builds so the underlying handler never runs twice.
 * - Destroying an uninvoked `Completion` (or having the bound executor destroy a queued delivery
 *   unexecuted during shutdown) delivers a `CompletionStatus::kDropped` error (`"dropped"`),
 *   guaranteeing that every awaiting handler or promise receives an outcome exactly once.
 */
template<typename T = void>
class Completion
{
public:
  using ValueType = std::conditional_t<std::is_void_v<T>, std::monostate, T>;

  struct Error
  {
    CompletionStatus status = CompletionStatus::kError;
    std::string message;
    std::exception_ptr exception;

    [[nodiscard]] auto isDropped() const noexcept -> bool { return status == CompletionStatus::kDropped; }

    [[nodiscard]] static auto dropped(std::string detail = "dropped") -> Error { return Error {CompletionStatus::kDropped, std::move(detail), nullptr}; }

    [[nodiscard]] static auto cancelled(std::string detail = "cancelled") -> Error { return Error {CompletionStatus::kCancelled, std::move(detail), nullptr}; }

    [[nodiscard]] static auto stopped(std::string detail = "stopped") -> Error { return Error {CompletionStatus::kStopped, std::move(detail), nullptr}; }

    [[nodiscard]] static auto failed(std::string detail, std::exception_ptr exceptionPtr = nullptr) -> Error
    {
      return Error {CompletionStatus::kError, std::move(detail), std::move(exceptionPtr)};
    }
  };

  using Result = std::variant<ValueType, Error>;
  using Handler = std::function<void(Result)>;

  Completion() noexcept = default;

  Completion(boost::asio::any_io_executor executor, Handler handler)
    : state_(handler ? std::make_shared<SharedState>(std::move(executor), std::move(handler)) : nullptr)
  {
  }

  explicit Completion(Handler handler)
    : Completion(boost::asio::any_io_executor {}, std::move(handler))
  {
  }

  ~Completion() noexcept
  {
    if (state_ != nullptr)
    {
      state_->deliverFromDestructor();
    }
  }

  Completion(const Completion &) = delete;
  auto operator=(const Completion &) -> Completion & = delete;

  Completion(Completion &&other) noexcept
    : state_(std::move(other.state_))
    , movedFrom_(other.movedFrom_)
  {
    other.movedFrom_ = true;
  }

  auto operator=(Completion &&other) noexcept -> Completion &
  {
    if (this != &other)
    {
      if (state_ != nullptr)
      {
        state_->deliverFromDestructor();
      }
      state_ = std::move(other.state_);
      movedFrom_ = other.movedFrom_;
      other.movedFrom_ = true;
    }
    return *this;
  }

  [[nodiscard]] explicit operator bool() const noexcept { return state_ != nullptr && !state_->isInvoked(); }

  template<typename U = T, std::enable_if_t<!std::is_void_v<U>, int> = 0>
  auto complete(U value) -> void
  {
    deliver(Result {std::in_place_index<0>, std::move(value)});
  }

  template<typename U = T, std::enable_if_t<!std::is_void_v<U>, int> = 0>
  auto tryComplete(U value) -> bool
  {
    if (state_ == nullptr || state_->invoked.exchange(true, std::memory_order_acq_rel))
    {
      return false;
    }
    state_->schedule(Result {std::in_place_index<0>, std::move(value)}, SharedState::DeliveryOrigin::kExplicit);
    return true;
  }

  template<typename U = T, std::enable_if_t<!std::is_void_v<U>, int> = 0>
  auto tryCompleteInline(U value) noexcept -> bool
  {
    if (state_ == nullptr || state_->invoked.exchange(true, std::memory_order_acq_rel))
    {
      return false;
    }
    state_->executor = boost::asio::any_io_executor {};
    state_->invokeHandlerOnce(Result {std::in_place_index<0>, std::move(value)});
    return true;
  }
  template<typename U = T, std::enable_if_t<std::is_void_v<U>, int> = 0>
  auto complete() -> void
  {
    deliver(Result {std::in_place_index<0>, std::monostate {}});
  }

  auto fail(Error error) -> void { deliver(Result {std::in_place_index<1>, std::move(error)}); }

  auto operator()(Result result) -> void { deliver(std::move(result)); }

private:
  struct SharedState : std::enable_shared_from_this<SharedState>
  {
    boost::asio::any_io_executor executor;
    Handler handler;
    std::atomic<bool> invoked {false};
    std::atomic<bool> executed {false};

    SharedState(boost::asio::any_io_executor executorIn, Handler handlerIn)
      : executor(std::move(executorIn))
      , handler(std::move(handlerIn))
    {
    }

    [[nodiscard]] auto isInvoked() const noexcept -> bool { return invoked.load(std::memory_order_acquire); }

    auto invokeHandlerOnce(Result result) noexcept -> void
    {
      if (executed.exchange(true, std::memory_order_acq_rel))
      {
        return;
      }
      const Handler localHandler = std::move(handler);
      if (!localHandler)
      {
        return;
      }
      try
      {
        localHandler(std::move(result));
      }
      catch (...)
      {
        // Completion handlers must not let exceptions escape across executor or destructor frames.
      }
    }

    struct DeliveryGuard
    {
      std::shared_ptr<SharedState> state;

      explicit DeliveryGuard(std::shared_ptr<SharedState> stateIn) noexcept
        : state(std::move(stateIn))
      {
      }

      ~DeliveryGuard() noexcept
      {
        if (state != nullptr && !state->executed.load(std::memory_order_acquire))
        {
          state->invokeHandlerOnce(Result {std::in_place_index<1>, Error::dropped()});
        }
      }

      DeliveryGuard(const DeliveryGuard &) = delete;
      auto operator=(const DeliveryGuard &) -> DeliveryGuard & = delete;
      DeliveryGuard(DeliveryGuard &&) = delete;
      auto operator=(DeliveryGuard &&) -> DeliveryGuard & = delete;
    };

    struct DeliveryTask
    {
      std::shared_ptr<DeliveryGuard> guard;
      std::shared_ptr<Result> result;

      auto operator()() const -> void
      {
        if (guard != nullptr && guard->state != nullptr && result != nullptr)
        {
          guard->state->invokeHandlerOnce(std::move(*result));
        }
      }
    };

    enum class DeliveryOrigin : std::uint8_t
    {
      kExplicit,
      kDestructor,
    };

    auto schedule(Result result, DeliveryOrigin /*origin*/) noexcept -> void
    {
      const auto localExecutor = std::move(executor);
      if (!localExecutor)
      {
        invokeHandlerOnce(std::move(result));
        return;
      }

      try
      {
        auto guard = std::make_shared<DeliveryGuard>(this->shared_from_this());
        auto boxed = std::make_shared<Result>(std::move(result));
        DeliveryTask task {std::move(guard), std::move(boxed)};
        boost::asio::post(localExecutor, std::move(task));
      }
      catch (...)
      {
        invokeHandlerOnce(Result {std::in_place_index<1>, Error::dropped()});
      }
    }

    auto deliverExplicit(Result result) -> void
    {
      if (invoked.exchange(true, std::memory_order_acq_rel))
      {
#ifndef NDEBUG
        std::abort();
#else
        return;
#endif
      }
      schedule(std::move(result), DeliveryOrigin::kExplicit);
    }

    auto deliverFromDestructor() noexcept -> void
    {
      if (invoked.exchange(true, std::memory_order_acq_rel))
      {
        return;
      }
      schedule(Result {std::in_place_index<1>, Error::dropped()}, DeliveryOrigin::kDestructor);
    }
  };

  auto deliver(Result result) -> void
  {
    if (state_ == nullptr)
    {
#ifndef NDEBUG
      if (!movedFrom_)
      {
        std::abort();
      }
#endif
      return;
    }
    state_->deliverExplicit(std::move(result));
  }

  std::shared_ptr<SharedState> state_;
  bool movedFrom_ = false;
};

}  // namespace mcp::detail
