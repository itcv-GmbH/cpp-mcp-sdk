#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "mcp/jsonrpc/responder.hpp"

#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/response_factories.hpp"

namespace mcp::jsonrpc
{

struct Responder::State
{
  RequestId requestId;
  DeliveryCallback delivery;
  std::atomic<bool> completed {false};

  State(RequestId requestIdIn, DeliveryCallback deliveryIn)
    : requestId(std::move(requestIdIn))
    , delivery(std::move(deliveryIn))
  {
  }

  [[nodiscard]] auto tryClaim() noexcept -> bool { return !completed.exchange(true, std::memory_order_acq_rel); }

  auto deliverClaimed(Response response) noexcept -> void
  {
    const DeliveryCallback localDelivery = std::move(delivery);
    if (!localDelivery)
    {
      return;
    }
    try
    {
      localDelivery(std::move(response));
    }
    catch (...)
    {
      // Delivery callbacks must not allow exceptions to escape Responder boundaries.
    }
  }
};

Responder::Responder(RequestId requestId, DeliveryCallback delivery)
  : state_(delivery ? std::make_shared<State>(std::move(requestId), std::move(delivery)) : nullptr)
{
}

Responder::~Responder() noexcept
{
  abandonFromDestructor();
}

Responder::Responder(Responder &&other) noexcept
  : state_(std::move(other.state_))
{
}

auto Responder::operator=(Responder &&other) noexcept -> Responder &
{
  if (this != &other)
  {
    abandonFromDestructor();
    state_ = std::move(other.state_);
  }
  return *this;
}

Responder::operator bool() const noexcept
{
  return state_ != nullptr && !state_->completed.load(std::memory_order_acquire);
}

auto Responder::isCompleted() const noexcept -> bool
{
  return state_ != nullptr && state_->completed.load(std::memory_order_acquire);
}

auto Responder::respond(Response response) noexcept -> bool
{
  if (state_ == nullptr || !state_->tryClaim())
  {
    return false;
  }
  state_->deliverClaimed(std::move(response));
  return true;
}

auto Responder::operator()(Response response) noexcept -> bool
{
  return respond(std::move(response));
}

auto Responder::abandonFromDestructor() noexcept -> void
{
  if (state_ == nullptr || !state_->tryClaim())
  {
    return;
  }
  try
  {
    Response fallback {makeErrorResponse(makeInternalError(std::nullopt, "Request handler dropped responder without producing a response."), state_->requestId)};
    state_->deliverClaimed(std::move(fallback));
  }
  catch (...)
  {
    // Suppress OOM while synthesizing fallback error in noexcept destructor.
  }
}

}  // namespace mcp::jsonrpc
