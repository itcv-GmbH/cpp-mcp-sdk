#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/server/subscription.hpp>

namespace mcp::client
{

/**
 * @brief Handle for an active `subscriptions/listen` stream (2026-07-28+).
 *
 * Notifications delivered on the stream are dispatched to the handler
 * registered with `Client::listen`; the handle itself tracks liveness and
 * exposes cancellation. The handle does not own the stream: dropping the last
 * handle leaves the subscription open, with its handler, until the server
 * closes the stream or the client stops. Call cancel() to end it.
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
   * request id; on Streamable HTTP it closes the listen response stream,
   * which is the cancellation there (no `notifications/cancelled` is sent).
   * Idempotent: a second call is a no-op. A stream ended this way leaves
   * error() empty. cancel() removes the handler and does not wait for a call
   * of it that is in progress (only Client::stop() waits). The handler itself
   * may call cancel().
   */
  auto cancel() -> void;

  /// True until the stream ends (cancel, graceful close, or transport drop).
  auto isActive() const noexcept -> bool;

  /// The JSON-RPC id of the originating listen request (the value stamped as
  /// `io.modelcontextprotocol/subscriptionId` on every stream message).
  auto subscriptionId() const noexcept -> const jsonrpc::RequestId &;

  /// The filter the server agreed to honor
  /// (`notifications/subscriptions/acknowledged`), for example only the
  /// requested task ids the caller may observe. Set before Client::listen
  /// returns.
  [[nodiscard]] auto acknowledgedFilter() const -> std::optional<server::SubscriptionFilter>;

  /// Why the stream ended, when it did not end by cancel() or a graceful
  /// server close (JSON-RPC error or transport failure).
  [[nodiscard]] auto error() const -> std::optional<std::string>;

private:
  friend class Client;

  /// Transport-specific cancellation; set by Client::listen.
  std::function<void()> transportCancelFn_;
  jsonrpc::RequestId id_ = std::int64_t {0};
  std::atomic<bool> closed_ {false};
  mutable std::mutex stateMutex_;
  std::optional<server::SubscriptionFilter> acknowledged_;
  std::optional<std::string> error_;
};

}  // namespace mcp::client
