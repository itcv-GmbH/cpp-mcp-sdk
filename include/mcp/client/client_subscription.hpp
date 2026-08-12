#pragma once

#include <atomic>
#include <functional>
#include <memory>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::client
{

/**
 * @brief Handle for an active `subscriptions/listen` stream (2026-07-28+).
 *
 * Notifications delivered on the stream are dispatched to the handler
 * registered with `Client::listen`; the handle itself tracks liveness and
 * exposes cancellation.
 *
 * @par Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 * `cancel()` and `isActive()` may be called concurrently from any thread.
 */
class MCP_SDK_EXPORT ClientSubscription : public std::enable_shared_from_this<ClientSubscription>
{
public:
  ClientSubscription() = default;
  ~ClientSubscription() = default;

  ClientSubscription(const ClientSubscription &) = delete;
  auto operator=(const ClientSubscription &) -> ClientSubscription & = delete;
  ClientSubscription(ClientSubscription &&) = delete;
  auto operator=(ClientSubscription &&) -> ClientSubscription & = delete;

  /**
   * @brief Cancels the subscription.
   *
   * On stdio this sends `notifications/cancelled` referencing the listen
   * request id; on HTTP it closes/aborts the listen response stream (the
   * transport cancel seam). Idempotent: a second call is a no-op.
   */
  auto cancel() -> void;

  /// True until the stream ends (cancel, graceful close, or transport drop).
  auto isActive() const noexcept -> bool;

  /// The JSON-RPC id of the originating listen request (the value stamped as
  /// `io.modelcontextprotocol/subscriptionId` on every stream message).
  auto subscriptionId() const noexcept -> const jsonrpc::RequestId &;

private:
  friend class Client;

  /// Transport-specific cancellation; set by Client::listen.
  std::function<void()> transportCancelFn_;
  jsonrpc::RequestId id_ = std::int64_t {0};
  std::atomic<bool> closed_ {false};
};

}  // namespace mcp::client
