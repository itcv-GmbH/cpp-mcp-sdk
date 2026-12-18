#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>

#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/server/request_id_hash.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::server
{

// The analyzer enables two contradictory internal-linkage checks; these
// helpers intentionally remain TU-local in the anonymous namespace.
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-static-definition-in-anonymous-namespace)
namespace
{
constexpr std::string_view kNotificationsParamKey {"notifications", sizeof("notifications") - 1};
constexpr std::string_view kUriParamKey {"uri", sizeof("uri") - 1};
constexpr std::string_view kRequestIdParamKey {"requestId", sizeof("requestId") - 1};
constexpr std::string_view kMetaParamKey {"_meta", sizeof("_meta") - 1};
constexpr std::string_view kResourceSubscriptionsKey {"resourceSubscriptions", sizeof("resourceSubscriptions") - 1};
constexpr std::string_view kTaskIdsKey {"taskIds", sizeof("taskIds") - 1};
constexpr std::string_view kResultTypeComplete {"complete", sizeof("complete") - 1};
constexpr std::size_t kMaxPendingNotificationsPerSubscription = 4096;
/// Stamp `io.modelcontextprotocol/subscriptionId` into a notification's
/// `params._meta`, creating `_meta` when absent and preserving other keys
/// (e.g. OTel trace context) by mutating the existing object in place.
auto stampSubscriptionId(jsonrpc::JsonValue &params, const jsonrpc::JsonValue &subscriptionId) -> void  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  if (!params.is_object())
  {
    params = jsonrpc::JsonValue::object();
  }

  jsonrpc::JsonValue &meta = params[kMetaParamKey];
  if (!meta.is_object())
  {
    // A missing `_meta` (null sentinel) or malformed non-object `_meta`
    // holds no metadata worth preserving; the stamped subscriptionId must
    // still be attached.
    meta = jsonrpc::JsonValue::object();
  }
  meta[kSubscriptionIdMetaKey] = subscriptionId;
}

auto parseBoolMember(const jsonrpc::JsonValue &object, std::string_view key) -> bool  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  if (object.contains(key) && object[key].is_bool())
  {
    return object[key].as<bool>();
  }
  return false;
}

/// Parses an array-valued filter member (resourceSubscriptions/taskIds).
/// Returns false (with `error` set) when the member is present but not an
/// array of strings.
auto parseStringArrayMember(const jsonrpc::JsonValue &object,
                            std::string_view key,
                            std::string &error,
                            std::vector<std::string> &out) -> bool  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  if (!object.contains(key))
  {
    return true;
  }

  const auto &value = object[key];
  if (!value.is_array())
  {
    error = "expecting \"" + std::string(key) + "\" to be an array of strings";
    return false;
  }

  for (const auto &item : value.array_range())
  {
    if (!item.is_string())
    {
      error = "expecting \"" + std::string(key) + "\" entries to be strings";
      return false;
    }
    out.push_back(item.as<std::string>());
  }
  return true;
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-static-definition-in-anonymous-namespace)
}  // namespace

auto parseSubscriptionFilter(const jsonrpc::JsonValue &value, std::string &error) -> std::optional<SubscriptionFilter>
{
  if (!value.is_object())
  {
    error = "\"notifications\" must be an object";
    return std::nullopt;
  }

  SubscriptionFilter filter;
  filter.toolsListChanged = parseBoolMember(value, "toolsListChanged");
  filter.promptsListChanged = parseBoolMember(value, "promptsListChanged");
  filter.resourcesListChanged = parseBoolMember(value, "resourcesListChanged");

  if (!parseStringArrayMember(value, kResourceSubscriptionsKey, error, filter.resourceSubscriptions))
  {
    return std::nullopt;
  }
  if (!parseStringArrayMember(value, kTaskIdsKey, error, filter.taskIds))
  {
    return std::nullopt;
  }

  return filter;
}

auto subscriptionFilterToJson(const SubscriptionFilter &filter) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  if (filter.toolsListChanged)
  {
    result["toolsListChanged"] = true;
  }
  if (filter.promptsListChanged)
  {
    result["promptsListChanged"] = true;
  }
  if (filter.resourcesListChanged)
  {
    result["resourcesListChanged"] = true;
  }
  if (!filter.resourceSubscriptions.empty())
  {
    jsonrpc::JsonValue uris = jsonrpc::JsonValue::array();
    for (const auto &uri : filter.resourceSubscriptions)
    {
      uris.push_back(uri);
    }
    result[kResourceSubscriptionsKey] = std::move(uris);
  }
  if (!filter.taskIds.empty())
  {
    jsonrpc::JsonValue ids = jsonrpc::JsonValue::array();
    for (const auto &taskId : filter.taskIds)
    {
      ids.push_back(taskId);
    }
    result[kTaskIdsKey] = std::move(ids);
  }
  return result;
}

auto intersectSubscriptionFilters(const SubscriptionFilter &requested, const SubscriptionFilter &supported) -> SubscriptionFilter
{
  SubscriptionFilter honored;
  honored.toolsListChanged = requested.toolsListChanged && supported.toolsListChanged;
  honored.promptsListChanged = requested.promptsListChanged && supported.promptsListChanged;
  honored.resourcesListChanged = requested.resourcesListChanged && supported.resourcesListChanged;

  // The resources.subscribe capability is binary; when advertised, all
  // requested URIs are honored (the server decides per change whether the
  // watched resource exists).
  if (!supported.resourceSubscriptions.empty())
  {
    honored.resourceSubscriptions = requested.resourceSubscriptions;
  }

  // Task notifications (io.modelcontextprotocol/tasks extension) are always
  // honored: requesting them is capability-gated upstream by the extension
  // declaration check (-32021 MissingRequiredClientCapability) in
  // Server::openSubscriptionStream, and a server that never pushes task
  // status simply never calls notifyTaskUpdated. Dropping them here would
  // double-gate and break legitimate task subscriptions.
  honored.taskIds = requested.taskIds;
  return honored;
}

auto isSubscriptionFilterEmpty(const SubscriptionFilter &filter) -> bool
{
  return !filter.toolsListChanged && !filter.promptsListChanged && !filter.resourcesListChanged && filter.resourceSubscriptions.empty() && filter.taskIds.empty();
}

auto RequestIdHash::operator()(const jsonrpc::RequestId &id) const noexcept -> std::size_t
{
  if (std::holds_alternative<std::int64_t>(id))
  {
    return std::hash<std::int64_t> {}(std::get<std::int64_t>(id));
  }
  return std::hash<std::string> {}(std::get<std::string>(id));
}

auto SubscriptionRegistry::requestIdToJson(const jsonrpc::RequestId &requestId) -> jsonrpc::JsonValue
{
  if (std::holds_alternative<std::int64_t>(requestId))
  {
    return {std::get<std::int64_t>(requestId)};
  }
  return {std::get<std::string>(requestId)};
}

auto SubscriptionRegistry::matches(const Key &key, const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool
{
  return key.second == requestId && (!stream.has_value() || key.first == *stream);
}

auto SubscriptionRegistry::open(const jsonrpc::RequestId &requestId,
                                const SubscriptionFilter &requested,
                                const SubscriptionFilter &supported,
                                std::shared_ptr<SubscriptionSink> sink,
                                std::vector<jsonrpc::Message> &ackOut,
                                Completion completion,
                                std::optional<std::vector<std::string>> agreedTaskIds,
                                SubscriptionScope scope) -> std::optional<jsonrpc::Response>
{
  if (isSubscriptionFilterEmpty(requested))
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "\"notifications\" filter must opt in to at least one notification type"), requestId);
  }
  if (!sink)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Subscription stream unavailable"), requestId);
  }

  Entry entry;
  entry.honored = intersectSubscriptionFilters(requested, supported);
  if (agreedTaskIds.has_value())
  {
    entry.honored.taskIds = std::move(*agreedTaskIds);
  }
  entry.sink = std::move(sink);
  entry.completion = std::move(completion);
  entry.scope = std::move(scope);
  entry.state = EntryState::kPending;
  entry.draining = false;
  entry.closed = false;

  {
    const std::scoped_lock lock(mutex_);
    if (stopped_)
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Server is shutting down; no new subscriptions"), requestId);
    }
    Key key {entry.scope.stream, requestId};
    if (subscriptions_.find(key) != subscriptions_.end())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Duplicate subscription request id"), requestId);
    }

    // Acknowledgment: MUST be the first message carrying the subscription id.
    // Built from `entry` before the entry is moved into the registry.
    jsonrpc::Notification ack;
    ack.method = std::string(kSubscriptionsAcknowledgedNotificationMethod);
    jsonrpc::JsonValue ackParams = jsonrpc::JsonValue::object();
    stampSubscriptionId(ackParams, requestIdToJson(requestId));
    ackParams[kNotificationsParamKey] = subscriptionFilterToJson(entry.honored);
    ack.params = std::move(ackParams);
    ackOut.emplace_back(std::move(ack));

    subscriptions_.emplace(std::move(key), std::move(entry));
  }

  return std::nullopt;
}

auto SubscriptionRegistry::activateIfIdle(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool
{
  const std::scoped_lock lock(mutex_);
  bool matched = false;
  bool needsDrain = false;
  for (auto &[key, entry] : subscriptions_)
  {
    if (!matches(key, requestId, stream) || entry.closed)
    {
      continue;
    }

    matched = true;
    if (entry.state == EntryState::kPending)
    {
      if (entry.pendingMessages.empty())
      {
        entry.state = EntryState::kActive;
        entry.activated = true;
      }
      else
      {
        entry.state = EntryState::kActivating;
        entry.activated = true;
        needsDrain = true;
      }
    }
    else if (entry.state == EntryState::kActivating || entry.state == EntryState::kOverflowed)
    {
      needsDrain = true;
    }
  }
  return matched && !needsDrain;
}

auto SubscriptionRegistry::failOverflowedSubscription(const jsonrpc::RequestId &requestId, const std::shared_ptr<SubscriptionSink> &sink, const Completion &completion) -> void
{
  const jsonrpc::Response errorResponse {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Subscription pending notification buffer overflowed"), requestId)};
  bool delivered = false;
  if (sink)
  {
    delivered = std::visit([&sink](const auto &response) -> bool { return sink->write(jsonrpc::Message {response}); }, errorResponse);
  }
  if (completion)
  {
    completion(delivered ? std::optional<jsonrpc::Response>(errorResponse) : std::nullopt);
  }
}

auto SubscriptionRegistry::performClosing(const ClosingEntry &entry) -> void
{
  if (entry.kind == ClosingKind::kAborted)
  {
    // No message may precede the acknowledgment (or the stream write that
    // failed ended the entry): the completion decides the outcome, aborted.
    if (entry.completion)
    {
      entry.completion(std::nullopt);
    }
    return;
  }
  if (entry.kind == ClosingKind::kOverflowed)
  {
    failOverflowedSubscription(entry.requestId, entry.sink, entry.completion);
    return;
  }

  // Server-initiated graceful teardown: the cancelled notification, then the
  // final empty result, then the completion with that response.
  const std::shared_ptr<SubscriptionSink> &sink = entry.sink;
  const Completion &completion = entry.completion;
  jsonrpc::Notification cancelled;
  cancelled.method = std::string(kCancelledNotificationMethod);
  jsonrpc::JsonValue cancelledParams = jsonrpc::JsonValue::object();
  cancelledParams[kRequestIdParamKey] = requestIdToJson(entry.requestId);
  cancelled.params = std::move(cancelledParams);
  if (sink)
  {
    static_cast<void>(sink->write(jsonrpc::Message(std::move(cancelled))));
  }

  jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
  result["resultType"] = std::string(kResultTypeComplete);
  jsonrpc::JsonValue meta = jsonrpc::JsonValue::object();
  meta[kSubscriptionIdMetaKey] = requestIdToJson(entry.requestId);
  result[kMetaParamKey] = std::move(meta);

  const jsonrpc::Response finalResponse {jsonrpc::makeSuccessResponse(entry.requestId, std::move(result))};
  if (sink)
  {
    std::visit([&sink](const auto &response) -> void { static_cast<void>(sink->write(jsonrpc::Message {response})); }, finalResponse);
  }

  if (completion)
  {
    completion(finalResponse);
  }
}

auto SubscriptionRegistry::clearDrainingFlags(const std::vector<Key> &keys, std::size_t startIndex) noexcept -> void
{
  if (startIndex >= keys.size())
  {
    return;
  }
  const std::scoped_lock lock(mutex_);
  for (std::size_t i = startIndex; i < keys.size(); ++i)
  {
    const auto it = subscriptions_.find(keys[i]);
    if (it != subscriptions_.end())
    {
      it->second.draining = false;
    }
  }
}

auto SubscriptionRegistry::finishDrainWriteFailure(const Key &key) -> void
{
  // The sink write failed: the stream is gone. An entry close() deferred to
  // this drain still owes its completion; the failed write cannot deliver
  // the closing messages, so the completion decides the outcome.
  std::optional<ClosingEntry> deferred;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = subscriptions_.find(key);
    if (it == subscriptions_.end())
    {
      return;
    }
    Entry &entry = it->second;
    if (entry.closed)
    {
      deferred = ClosingEntry {
        key.second,
        std::move(entry.sink),
        std::move(entry.completion),
        entry.state == EntryState::kOverflowed ? ClosingKind::kOverflowed : ClosingKind::kGraceful,
      };
    }
    else
    {
      entry.closed = true;
      deferred = ClosingEntry {key.second, nullptr, std::move(entry.completion), ClosingKind::kAborted};
    }
    subscriptions_.erase(it);
  }
  if (deferred.has_value())
  {
    performClosing(*deferred);
  }
}

auto SubscriptionRegistry::drainPendingKey(const Key &key) -> bool
{
  // Drains the pending buffer of @p key into its sink. Returns true when the
  // entry is active at return. Every other exit finishes the entry itself:
  // a close this drain reconciled (performClosing), an overflow (error
  // response), a failed write (finishDrainWriteFailure), or a cancellation
  // that removed the entry (nothing owed). The `draining` flag is cleared
  // only with the transition to active; every other exit removes the entry,
  // so no drain outlives the entry it drains.
  while (true)
  {
    std::shared_ptr<SubscriptionSink> sink;
    std::deque<jsonrpc::Message> batch;
    std::optional<ClosingEntry> deferred;
    {
      const std::scoped_lock lock(mutex_);
      const auto it = subscriptions_.find(key);
      if (it == subscriptions_.end())
      {
        return false;
      }
      Entry &entry = it->second;
      if (entry.closed)
      {
        // close() must not wait for the write in progress on this stream, so
        // it deferred its closing here: perform it now, after the messages
        // written before the close, on this thread.
        deferred = ClosingEntry {
          key.second,
          std::move(entry.sink),
          std::move(entry.completion),
          entry.state == EntryState::kOverflowed ? ClosingKind::kOverflowed : ClosingKind::kGraceful,
        };
        subscriptions_.erase(it);
      }
      else if (entry.state == EntryState::kOverflowed)
      {
        entry.closed = true;
        deferred = ClosingEntry {key.second, std::move(entry.sink), std::move(entry.completion), ClosingKind::kOverflowed};
        subscriptions_.erase(it);
      }
      else if (entry.pendingMessages.empty())
      {
        entry.state = EntryState::kActive;
        entry.draining = false;
        return true;
      }
      else
      {
        sink = entry.sink;
        batch.swap(entry.pendingMessages);
      }
    }

    if (deferred.has_value())
    {
      performClosing(*deferred);
      return false;
    }

    for (const jsonrpc::Message &message : batch)
    {
      if (!sink || !sink->write(message))
      {
        finishDrainWriteFailure(key);
        return false;
      }
      const std::scoped_lock lock(mutex_);
      const auto it = subscriptions_.find(key);
      if (it == subscriptions_.end() || it->second.closed || it->second.state == EntryState::kOverflowed)
      {
        // The entry was cancelled, closed or overflowed while the write ran:
        // stop writing this batch; the loop above reconciles whatever is
        // left (a deferred closing, nothing owed, or the overflow error).
        break;
      }
    }
    // The batch was written in full (or the entry changed under it): loop to
    // pick up anything buffered meanwhile, or finish as active.
  }
}

auto SubscriptionRegistry::activate(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool
{
  std::vector<Key> keysToDrain;
  std::vector<ClosingEntry> overflowedEntries;
  bool anyActivated = false;
  bool anyDeferred = false;
  {
    const std::scoped_lock lock(mutex_);
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();)
    {
      const Key &key = it->first;
      Entry &entry = it->second;
      if (!matches(key, requestId, stream) || entry.closed)
      {
        ++it;
        continue;
      }

      if (entry.state == EntryState::kOverflowed)
      {
        if (!entry.draining)
        {
          entry.closed = true;
          overflowedEntries.push_back(ClosingEntry {key.second, std::move(entry.sink), std::move(entry.completion), ClosingKind::kOverflowed});
          it = subscriptions_.erase(it);
          continue;
        }
        // The drain in progress fails this entry with the overflow error; it
        // never becomes deliverable.
        ++it;
        continue;
      }

      if (entry.state == EntryState::kActive || (entry.state == EntryState::kPending && entry.pendingMessages.empty()))
      {
        entry.state = EntryState::kActive;
        entry.activated = true;
        anyActivated = true;
        ++it;
        continue;
      }

      entry.state = EntryState::kActivating;
      entry.activated = true;
      if (!entry.draining)
      {
        entry.draining = true;
        keysToDrain.push_back(key);
      }
      else
      {
        // A concurrent activate is draining this entry right now, and that
        // drain may be waiting on this thread's sink code: never wait for
        // it. The entry becomes deliverable when that drain finishes.
        anyDeferred = true;
      }
      ++it;
    }
  }

  std::size_t nextDrainIndex = 0;
  struct RemainingDrainsGuard
  {
    SubscriptionRegistry *registry = nullptr;
    const std::vector<Key> *keys = nullptr;
    std::size_t *nextIndex = nullptr;

    RemainingDrainsGuard(SubscriptionRegistry *registryIn, const std::vector<Key> *keysIn, std::size_t *nextIndexIn) noexcept
      : registry(registryIn)
      , keys(keysIn)
      , nextIndex(nextIndexIn)
    {
    }
    RemainingDrainsGuard(const RemainingDrainsGuard &) = delete;
    auto operator=(const RemainingDrainsGuard &) -> RemainingDrainsGuard & = delete;
    RemainingDrainsGuard(RemainingDrainsGuard &&) = delete;
    auto operator=(RemainingDrainsGuard &&) -> RemainingDrainsGuard & = delete;

    /// A sink write that throws ends the drains here: the entries left must
    /// not stay marked draining with no drain running.
    ~RemainingDrainsGuard() noexcept { registry->clearDrainingFlags(*keys, *nextIndex); }
  };
  const RemainingDrainsGuard remainingGuard(this, &keysToDrain, &nextDrainIndex);

  for (; nextDrainIndex < keysToDrain.size(); ++nextDrainIndex)
  {
    anyActivated = drainPendingKey(keysToDrain[nextDrainIndex]) || anyActivated;
  }

  for (const ClosingEntry &overflowed : overflowedEntries)
  {
    performClosing(overflowed);
  }

  return anyActivated || anyDeferred;
}

auto SubscriptionRegistry::isActive(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) const -> bool
{
  const std::scoped_lock lock(mutex_);
  return std::any_of(
    subscriptions_.begin(),
    subscriptions_.end(),
    [&requestId, stream](const auto &item) -> bool
    { return matches(item.first, requestId, stream) && (item.second.state == EntryState::kActivating || item.second.state == EntryState::kActive) && !item.second.closed; });
}

auto SubscriptionRegistry::activeCount() const -> std::size_t
{
  const std::scoped_lock lock(mutex_);
  return subscriptions_.size();
}

auto SubscriptionRegistry::buildNotificationMessage(const jsonrpc::RequestId &requestId, std::string_view method, const jsonrpc::JsonValue &params) -> jsonrpc::Message
{
  jsonrpc::Notification notification;
  notification.method = std::string(method);
  jsonrpc::JsonValue notificationParams = params.is_object() ? params : jsonrpc::JsonValue::object();
  stampSubscriptionId(notificationParams, requestIdToJson(requestId));
  notification.params = std::move(notificationParams);
  return {std::move(notification)};
}

auto SubscriptionRegistry::dispatchNotification(const std::function<bool(const Entry &)> &predicate, std::string_view method, const jsonrpc::JsonValue &params) -> std::size_t
{
  std::vector<DirectDelivery> directJobs;
  std::size_t activeDeliveries = 0;
  {
    const std::scoped_lock lock(mutex_);
    directJobs.reserve(subscriptions_.size());
    for (auto &[key, entry] : subscriptions_)
    {
      if (entry.closed || entry.state == EntryState::kOverflowed || !predicate(entry))
      {
        continue;
      }

      jsonrpc::Message message = buildNotificationMessage(key.second, method, params);
      if (entry.state == EntryState::kActive)
      {
        directJobs.push_back(DirectDelivery {key, entry.sink, std::move(message)});
        ++activeDeliveries;
      }
      else
      {
        if (entry.pendingMessages.size() >= kMaxPendingNotificationsPerSubscription)
        {
          // Tombstone overflowed pending/activating entries so activation or
          // the in-flight drain closes the stream with an error instead of
          // silently deleting or stranding an acknowledged stream.
          entry.pendingMessages.clear();
          entry.state = EntryState::kOverflowed;
          continue;
        }
        entry.pendingMessages.push_back(std::move(message));
        if (entry.state == EntryState::kActivating)
        {
          ++activeDeliveries;
        }
      }
    }
  }

  for (const DirectDelivery &job : directJobs)
  {
    {
      const std::scoped_lock lock(mutex_);
      const auto it = subscriptions_.find(job.key);
      if (it == subscriptions_.end() || it->second.closed)
      {
        // The subscription closed (or was cancelled) between this snapshot
        // and the write: its final response, if any, is already on the
        // stream. Drop the delivery instead of writing it after the final.
        continue;
      }
    }
    if (job.sink)
    {
      const bool delivered = job.sink->write(job.message);
      if (!delivered)
      {
        // The underlying stream is gone (client disconnect, transport
        // termination, or a reader too slow for the stream's buffer). Treat it
        // as cancellation so the subscription does not linger; no response is
        // sent for a cancelled subscription.
        static_cast<void>(cancel(job.key.second, std::string_view(job.key.first)));
      }
    }
  }

  return activeDeliveries;
}
auto SubscriptionRegistry::cancelMatching(const std::function<bool(const Key &, const Entry &)> &predicate) -> std::size_t
{
  std::vector<Completion> completions;
  {
    const std::scoped_lock lock(mutex_);
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();)
    {
      if (it->second.closed || !predicate(it->first, it->second))
      {
        ++it;
        continue;
      }
      it->second.closed = true;
      completions.push_back(std::move(it->second.completion));
      it = subscriptions_.erase(it);
    }
  }
  for (const Completion &completion : completions)
  {
    if (completion)
    {
      completion(std::nullopt);
    }
  }
  return completions.size();
}

auto SubscriptionRegistry::cancel(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool
{
  return cancelMatching([&requestId, stream](const Key &key, const Entry &) -> bool { return matches(key, requestId, stream); }) > 0;
}

auto SubscriptionRegistry::cancelOwned(const jsonrpc::RequestId &requestId, const std::optional<std::string> &owner) -> std::size_t
{
  return cancelMatching(
    [&requestId, &owner](const Key &key, const Entry &entry) -> bool
    {
      const bool perRequestStream = !entry.scope.stream.empty();
      return key.second == requestId && entry.scope.owner == owner && (!perRequestStream || owner.has_value());
    });
}

auto SubscriptionRegistry::cancelStream(std::string_view stream) -> bool
{
  return cancelMatching([stream](const Key &key, const Entry &) -> bool { return !stream.empty() && key.first == stream; }) > 0;
}

auto SubscriptionRegistry::close(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool
{
  std::vector<ClosingEntry> closing;
  bool matched = false;
  {
    const std::scoped_lock lock(mutex_);
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();)
    {
      Entry &entry = it->second;
      if (entry.closed || !matches(it->first, requestId, stream))
      {
        ++it;
        continue;
      }
      entry.closed = true;
      matched = true;
      if (entry.draining)
      {
        // A drain is writing this stream right now and may be waiting on
        // this thread's sink code: close() never waits for it. The drain
        // reconciles `closed` at its next lock acquisition and performs the
        // closing there, in this stream's order.
        ++it;
        continue;
      }

      ClosingKind kind = ClosingKind::kGraceful;
      if (entry.state == EntryState::kOverflowed)
      {
        // An overflowed entry ends with the overflow error response whether
        // or not the subscription was activated.
        kind = ClosingKind::kOverflowed;
      }
      else if (!entry.activated)
      {
        // The acknowledgment, which must be the first message on the stream,
        // has not been delivered: no stream message may precede it. End the
        // entry like a cancellation: no messages, the completion aborted.
        kind = ClosingKind::kAborted;
      }
      closing.push_back(ClosingEntry {it->first.second, std::move(entry.sink), std::move(entry.completion), kind});
      it = subscriptions_.erase(it);
    }
  }

  std::exception_ptr firstException;
  for (const ClosingEntry &closingEntry : closing)
  {
    try
    {
      performClosing(closingEntry);
    }
    catch (...)
    {
      if (!firstException)
      {
        firstException = std::current_exception();
      }
    }
  }

  if (firstException)
  {
    std::rethrow_exception(firstException);
  }

  return matched;
}

auto SubscriptionRegistry::closeAll() -> std::size_t
{
  std::vector<Key> keys;
  {
    const std::scoped_lock lock(mutex_);
    stopped_ = true;
    keys.reserve(subscriptions_.size());
    for (const auto &[key, entry] : subscriptions_)
    {
      static_cast<void>(entry);
      keys.push_back(key);
    }
  }

  std::size_t closed = 0;
  std::exception_ptr firstException;
  for (const auto &key : keys)
  {
    try
    {
      if (close(key.second, std::string_view(key.first)))
      {
        ++closed;
      }
    }
    catch (...)
    {
      if (!firstException)
      {
        firstException = std::current_exception();
      }
    }
  }
  if (firstException)
  {
    std::rethrow_exception(firstException);
  }
  return closed;
}

auto SubscriptionRegistry::reopen() -> void
{
  const std::scoped_lock lock(mutex_);
  stopped_ = false;
}

SubscriptionRegistry::~SubscriptionRegistry()
{
  // Abort every subscription still open. The completion contract promises
  // exactly one outcome, and destruction is the last chance to deliver it;
  // closeAll has already completed what it closed. No message is written.
  std::vector<Completion> completions;
  {
    const std::scoped_lock lock(mutex_);
    for (auto &item : subscriptions_)
    {
      Entry &entry = item.second;
      entry.closed = true;
      completions.push_back(std::move(entry.completion));
    }
    subscriptions_.clear();
  }
  for (const Completion &completion : completions)
  {
    if (completion)
    {
      try
      {
        completion(std::nullopt);
      }
      catch (...)
      {
        // The destructor is noexcept and the registry has no error reporter:
        // a completion that throws can neither propagate nor be reported.
      }
    }
  }
}

auto SubscriptionRegistry::notifyToolsListChanged() -> std::size_t
{
  return dispatchNotification([](const Entry &entry) -> bool { return entry.honored.toolsListChanged; }, kToolsListChangedNotificationMethod, jsonrpc::JsonValue::object());
}

auto SubscriptionRegistry::notifyPromptsListChanged() -> std::size_t
{
  return dispatchNotification([](const Entry &entry) -> bool { return entry.honored.promptsListChanged; }, kPromptsListChangedNotificationMethod, jsonrpc::JsonValue::object());
}

auto SubscriptionRegistry::notifyResourcesListChanged() -> std::size_t
{
  return dispatchNotification([](const Entry &entry) -> bool { return entry.honored.resourcesListChanged; }, kResourcesListChangedNotificationMethod, jsonrpc::JsonValue::object());
}

auto SubscriptionRegistry::notifyResourceUpdated(std::string_view uri) -> std::size_t
{
  const std::string uriString(uri);
  jsonrpc::JsonValue params = jsonrpc::JsonValue::object();
  params[kUriParamKey] = uriString;
  return dispatchNotification(
    [&uriString](const Entry &entry) -> bool
    {
      const auto &watched = entry.honored.resourceSubscriptions;
      return std::find(watched.begin(), watched.end(), uriString) != watched.end();
    },
    kResourcesUpdatedNotificationMethod,
    params);
}

auto SubscriptionRegistry::notifyTaskUpdated(std::string_view taskId, const jsonrpc::JsonValue &taskState) -> std::size_t
{
  const std::string taskIdString(taskId);
  return dispatchNotification(
    [&taskIdString](const Entry &entry) -> bool
    {
      const auto &watched = entry.honored.taskIds;
      return std::find(watched.begin(), watched.end(), taskIdString) != watched.end();
    },
    util::kModernTasksStatusNotificationMethod,
    taskState);
}

}  // namespace mcp::server
