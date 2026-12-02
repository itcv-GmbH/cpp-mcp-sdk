#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/server/request_id_hash.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/server/subscription_sink.hpp>

namespace mcp::server
{

/**
 * @brief Active `subscriptions/listen` bookkeeping and per-type fan-out.
 *
 * Tracks the set of open subscriptions keyed by their JSON-RPC request ID.
 * A subscription is opened in two phases so transport-facing callers can
 * order the acknowledgment ahead of any notification:
 *
 *   1. `open` validates the filter against the server's supported set,
 *      stores the entry (pending), and returns the acknowledgment message
 *      that must be delivered first.
 *   2. `activate` marks the entry deliverable; until then fan-out skips it.
 *
 * Fan-out (`notify*`) delivers only the notification types each subscription
 * explicitly opted in to, always carrying
 * `io.modelcontextprotocol/subscriptionId` in `params._meta`.
 *
 * Closing a subscription gracefully (`close`, `closeAll`) delivers
 * `notifications/cancelled` referencing the listen request ID followed by
 * the final empty result, then invokes the completion callback with that
 * response. Cancelling (`cancel`) removes the entry without any
 * server-to-client message and invokes completion with std::nullopt.
 */
class MCP_SDK_EXPORT SubscriptionRegistry
{
public:
  using Completion = std::function<void(std::optional<jsonrpc::Response>)>;

  SubscriptionRegistry() = default;
  ~SubscriptionRegistry() = default;
  SubscriptionRegistry(const SubscriptionRegistry &) = delete;
  auto operator=(const SubscriptionRegistry &) -> SubscriptionRegistry & = delete;
  SubscriptionRegistry(SubscriptionRegistry &&) = delete;
  auto operator=(SubscriptionRegistry &&) -> SubscriptionRegistry & = delete;

  /**
   * @brief Register a subscription in the pending state.
   *
   * @param requestId JSON-RPC ID of the `subscriptions/listen` request; also
   *        the subscription ID stamped on every stream message.
   * @param requested Filter as sent by the client.
   * @param supported Filter describing what the server can honor.
   * @param sink Delivery endpoint for this subscription's messages.
   * @param ackOut On success receives the acknowledgment message that MUST be
   *        delivered before any notification on the stream.
   * @param completion Invoked exactly once when the subscription closes:
   *        with the final empty result for graceful (server-initiated)
   *        teardown, or std::nullopt for client cancellation/abort.
   * @param agreedTaskIds When set, the task ids the subscription honors and
   *        acknowledges instead of the requested ones (the server keeps only
   *        tasks the caller may access); the requested filter still decides
   *        whether the request opted in to anything.
   * @return Error response when the request is invalid (bad id type, missing
   *         sink, duplicate subscription); std::nullopt on success.
   */
  auto open(const jsonrpc::RequestId &requestId,
            const SubscriptionFilter &requested,
            const SubscriptionFilter &supported,
            std::shared_ptr<SubscriptionSink> sink,
            std::vector<jsonrpc::Message> &ackOut,
            Completion completion,
            std::optional<std::vector<std::string>> agreedTaskIds = std::nullopt) -> std::optional<jsonrpc::Response>;

  /// Make a pending subscription deliverable. Idempotent.
  auto activate(const jsonrpc::RequestId &requestId) -> bool;

  /// True when the subscription is registered and activated.
  auto isActive(const jsonrpc::RequestId &requestId) const -> bool;

  /// Number of registered (pending + activated) subscriptions.
  auto activeCount() const -> std::size_t;

  /// Client-initiated cancellation or transport abort: no messages are sent.
  /// Unknown ids are ignored (returns false).
  auto cancel(const jsonrpc::RequestId &requestId) -> bool;

  /// Server-initiated graceful teardown of one subscription. Unknown ids are
  /// ignored (returns false).
  auto close(const jsonrpc::RequestId &requestId) -> bool;

  /// Server-initiated graceful teardown of every subscription (shutdown).
  /// Returns the number of subscriptions closed.
  auto closeAll() -> std::size_t;

  /// Deliver `notifications/tools/list_changed` to opted-in subscriptions.
  auto notifyToolsListChanged() -> std::size_t;
  /// Deliver `notifications/prompts/list_changed` to opted-in subscriptions.
  auto notifyPromptsListChanged() -> std::size_t;
  /// Deliver `notifications/resources/list_changed` to opted-in subscriptions.
  auto notifyResourcesListChanged() -> std::size_t;
  /// Deliver `notifications/resources/updated` to subscriptions watching `uri`.
  auto notifyResourceUpdated(std::string_view uri) -> std::size_t;
  /// Deliver `notifications/tasks` (io.modelcontextprotocol/tasks extension)
  /// to subscriptions watching `taskId`, carrying the full task state.
  auto notifyTaskUpdated(std::string_view taskId, const jsonrpc::JsonValue &taskState) -> std::size_t;

private:
  struct Entry
  {
    SubscriptionFilter honored;
    std::shared_ptr<SubscriptionSink> sink;
    Completion completion;
    jsonrpc::RequestId requestId;
    bool active = false;
    bool closed = false;
  };

  /// Snapshot of one subscription for delivery outside the registry lock.
  struct DeliveryJob
  {
    jsonrpc::RequestId requestId;
    SubscriptionFilter honored;
    std::shared_ptr<SubscriptionSink> sink;
  };

  static auto requestIdToJson(const jsonrpc::RequestId &requestId) -> jsonrpc::JsonValue;
  auto collectDeliveries(const std::function<bool(const Entry &)> &predicate) -> std::vector<DeliveryJob>;
  auto writeNotification(const DeliveryJob &job, std::string_view method, const jsonrpc::JsonValue &params) -> void;
  auto writeListChangedNotification(const DeliveryJob &job, std::string_view method) -> void;

  mutable std::mutex mutex_;
  std::unordered_map<jsonrpc::RequestId, Entry, RequestIdHash> subscriptions_;
};

}  // namespace mcp::server
