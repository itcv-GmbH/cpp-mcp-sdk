#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/jsonrpc/response.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/server/subscription_scope.hpp>
#include <mcp/server/subscription_sink.hpp>

namespace mcp::server
{

/**
 * @brief Active `subscriptions/listen` bookkeeping and per-type fan-out.
 *
 * Tracks the set of open subscriptions keyed by their stream and JSON-RPC
 * request ID (SubscriptionScope::stream): on a shared stateless server two
 * callers may hold subscriptions with the same request ID at once.
 * A subscription is opened in two phases so transport-facing callers can
 * order the acknowledgment ahead of any notification:
 *
 *   1. `open` validates the filter against the server's supported set,
 *      stores the entry (pending), and returns the acknowledgment message
 *      that must be delivered first. Notifications emitted before `activate`
 *      are buffered in FIFO order without touching the sink.
 *   2. `activate` drains buffered notifications in order (without overtaking
 *      by concurrent notifications) and marks the entry deliverable.
 * explicitly opted in to, always carrying
 * `io.modelcontextprotocol/subscriptionId` in `params._meta`.
 *
 * Closing a subscription gracefully (`close`, `closeAll`) delivers
 * `notifications/cancelled` referencing the listen request ID followed by
 * the final empty result, then invokes the completion callback with that
 * response; if the subscription overflowed its pending buffer, it ends with
 * the overflow error response instead. Cancelling (`cancel`) removes the
 * entry without any server-to-client message and invokes completion with
 * std::nullopt.
 */
class MCP_SDK_EXPORT SubscriptionRegistry
{
public:
  using Completion = std::function<void(std::optional<jsonrpc::Response>)>;

  SubscriptionRegistry() = default;
  /// Runs the completion of every subscription still open — aborted, with no
  /// message — so destruction never strands a completion the class contract
  /// promises exactly once. closeAll has already completed what it closed.
  ~SubscriptionRegistry();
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
   * @param scope The stream carrying the subscription and its owner.
   * @return Error response when the request is invalid (bad id type, missing
   *         sink, duplicate request id on the same stream); std::nullopt on
   *         success.
   */
  auto open(const jsonrpc::RequestId &requestId,
            const SubscriptionFilter &requested,
            const SubscriptionFilter &supported,
            std::shared_ptr<SubscriptionSink> sink,
            std::vector<jsonrpc::Message> &ackOut,
            Completion completion,
            std::optional<std::vector<std::string>> agreedTaskIds = std::nullopt,
            SubscriptionScope scope = {}) -> std::optional<jsonrpc::Response>;

  // The calls below select subscriptions by request id and, when @p stream
  // is given, by the stream they were opened on (SubscriptionScope::stream).
  // Without @p stream every subscription with that request id matches, which
  // is exact only where one peer owns the registry (stdio, in-process).

  /// Make a pending subscription deliverable, draining any buffered
  /// notifications in FIFO order before enabling direct delivery. Idempotent.
  /// Never waits for a drain another thread started: when a matching entry is
  /// already draining, this call returns at once and the entry becomes
  /// deliverable when that drain finishes.
  auto activate(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream = std::nullopt) -> bool;

  /// Transitions matching pending subscriptions to active without performing
  /// sink I/O (safe to call under a transport lock) when no notifications are
  /// buffered. Returns true when at least one matching subscription exists and
  /// every matching subscription is immediately active; returns false when no
  /// matching subscription exists or when at least one matching subscription
  /// has buffered notifications or overflowed and must be handled via
  /// `activate(...)` outside the transport lock.
  auto activateIfIdle(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream = std::nullopt) -> bool;
  /// True when a matching subscription is registered and activated (or draining).
  auto isActive(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream = std::nullopt) const -> bool;
  /// Number of registered (pending + activated) subscriptions.
  auto activeCount() const -> std::size_t;

  /// Client-initiated cancellation or transport abort: no messages are sent.
  /// Unknown ids are ignored (returns false).
  auto cancel(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream = std::nullopt) -> bool;

  /// Cancellation requested by a caller (`notifications/cancelled`): cancels
  /// the subscriptions with @p requestId that @p owner opened. A subscription
  /// on a per-request stream (non-empty SubscriptionScope::stream) is only
  /// cancelled for an authenticated owner: anonymous callers of a shared
  /// server cannot be told apart, and on Streamable HTTP closing the stream
  /// is the cancellation. Returns the number cancelled.
  auto cancelOwned(const jsonrpc::RequestId &requestId, const std::optional<std::string> &owner) -> std::size_t;

  /// Transport abort of one per-request stream (Streamable HTTP: its reader
  /// went away, which is the cancellation): cancels every subscription
  /// opened on @p stream (SubscriptionScope::stream) without any message.
  /// Returns whether one was registered.
  auto cancelStream(std::string_view stream) -> bool;

  /// Server-initiated graceful teardown of one subscription. Unknown ids are
  /// ignored (returns false). Never waits for a sink write in progress: an
  /// entry being drained is marked closed, and the draining thread performs
  /// the closing on that stream. A subscription the caller has not activated
  /// yet, and that has not overflowed, receives no message and its completion
  /// is aborted: its acknowledgment, which must be the first message on the
  /// stream, has not been delivered.
  auto close(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream = std::nullopt) -> bool;

  /// Server-initiated graceful teardown of every subscription (shutdown).
  /// Returns the number of subscriptions closed.
  auto closeAll() -> std::size_t;

  /// Clears the stopped state that closeAll set, so a restarted server
  /// accepts new subscriptions again. Idempotent.
  auto reopen() -> void;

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
  using Key = std::pair<std::string, jsonrpc::RequestId>;

  enum class EntryState : std::uint8_t
  {
    kPending,
    kActivating,
    kActive,
    kOverflowed,
  };

  struct Entry
  {
    SubscriptionFilter honored;
    std::shared_ptr<SubscriptionSink> sink;
    Completion completion;
    SubscriptionScope scope;
    EntryState state = EntryState::kPending;
    /// activate()/activateIfIdle() has run for this entry: the caller has
    /// delivered the acknowledgment that must be the first message on the
    /// stream, so the registry may write to it. Until then close() ends the
    /// entry without any message.
    bool activated = false;
    bool draining = false;
    bool closed = false;
    std::deque<jsonrpc::Message> pendingMessages;
  };
  /// Snapshot of one subscription notification for delivery outside the lock.
  struct DirectDelivery
  {
    Key key;
    std::shared_ptr<SubscriptionSink> sink;
    jsonrpc::Message message;
  };

  /// What a removed entry still owes on its stream.
  enum class ClosingKind : std::uint8_t
  {
    /// The acknowledgment has not been delivered, or the stream write failed:
    /// no message, the completion is aborted.
    kAborted,
    /// The pending buffer overflowed: the overflow error response.
    kOverflowed,
    /// Graceful teardown: the cancelled notification, then the final empty
    /// result, then the completion with that response.
    kGraceful,
  };

  /// An entry removed from the registry, with what it still owes.
  struct ClosingEntry
  {
    jsonrpc::RequestId requestId;
    std::shared_ptr<SubscriptionSink> sink;
    Completion completion;
    ClosingKind kind = ClosingKind::kGraceful;
  };

  static auto requestIdToJson(const jsonrpc::RequestId &requestId) -> jsonrpc::JsonValue;
  static auto matches(const Key &key, const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool;
  static auto buildNotificationMessage(const jsonrpc::RequestId &requestId, std::string_view method, const jsonrpc::JsonValue &params) -> jsonrpc::Message;
  static auto failOverflowedSubscription(const jsonrpc::RequestId &requestId, const std::shared_ptr<SubscriptionSink> &sink, const Completion &completion) -> void;
  /// Performs what @p entry owes (its messages, then its completion), outside
  /// the lock.
  static auto performClosing(const ClosingEntry &entry) -> void;
  auto clearDrainingFlags(const std::vector<Key> &keys, std::size_t startIndex) noexcept -> void;
  auto finishDrainWriteFailure(const Key &key) -> void;
  auto drainPendingKey(const Key &key) -> bool;
  auto dispatchNotification(const std::function<bool(const Entry &)> &predicate, std::string_view method, const jsonrpc::JsonValue &params) -> std::size_t;
  /// Removes and completes the entries selected under the lock (no messages).
  auto cancelMatching(const std::function<bool(const Key &, const Entry &)> &predicate) -> std::size_t;
  mutable std::mutex mutex_;
  std::map<Key, Entry> subscriptions_;
  // Set by closeAll, cleared by reopen(). While set, open() refuses a new
  // subscription: plan 6.6 refuses a request that arrives after close before
  // anything is written to it.
  bool stopped_ = false;
};

}  // namespace mcp::server
