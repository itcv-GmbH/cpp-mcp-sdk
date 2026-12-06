#pragma once

#include <functional>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::jsonrpc
{

/**
 * @brief Move-only, exactly-once response handle for asynchronous request handlers.
 *
 * The first call to `respond()` (or `operator()`) delivers the response and returns `true`.
 * Any subsequent call on the same `Responder` (or on a default-constructed or moved-from handle)
 * is refused and returns `false` without delivering a second response.
 *
 * If an active `Responder` is destroyed without `respond()` having been called, an internal error
 * response (`-32603`) is delivered automatically so every admitted request completes once.
 */
class MCP_SDK_EXPORT Responder
{
public:
  using DeliveryCallback = std::function<void(Response)>;

  Responder() noexcept = default;
  Responder(RequestId requestId, DeliveryCallback delivery);
  ~Responder() noexcept;

  Responder(const Responder &) = delete;
  auto operator=(const Responder &) -> Responder & = delete;

  Responder(Responder &&other) noexcept;
  auto operator=(Responder &&other) noexcept -> Responder &;

  /// True when this handle refers to an uncompleted request.
  [[nodiscard]] explicit operator bool() const noexcept;

  /// True once a response has been delivered through this handle.
  [[nodiscard]] auto isCompleted() const noexcept -> bool;

  /// Delivers @p response if not yet completed. Returns `false` if already completed or empty.
  auto respond(Response response) noexcept -> bool;

  /// Equivalent to `respond(std::move(response))`.
  auto operator()(Response response) noexcept -> bool;

private:
  struct State;

  auto abandonFromDestructor() noexcept -> void;

  std::shared_ptr<State> state_;
};

}  // namespace mcp::jsonrpc
