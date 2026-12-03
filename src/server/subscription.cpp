#include <algorithm>
#include <cstddef>
#include <cstdint>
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
  bool needsDrain = false;
  for (auto &[key, entry] : subscriptions_)
  {
    if (!matches(key, requestId, stream) || entry.closed)
    {
      continue;
    }

    if (entry.state == EntryState::kPending)
    {
      if (entry.pendingMessages.empty())
      {
        entry.state = EntryState::kActive;
      }
      else
      {
        entry.state = EntryState::kActivating;
        needsDrain = true;
      }
    }
    else if (entry.state == EntryState::kActivating)
    {
      needsDrain = true;
    }
  }
  return !needsDrain;
}

auto SubscriptionRegistry::drainPendingKey(const Key &key) -> void
{
  while (true)
  {
    std::shared_ptr<SubscriptionSink> sink;
    std::deque<jsonrpc::Message> batch;
    {
      const std::scoped_lock lock(mutex_);
      const auto it = subscriptions_.find(key);
      if (it == subscriptions_.end() || it->second.closed)
      {
        drainCv_.notify_all();
        return;
      }
      if (it->second.pendingMessages.empty())
      {
        it->second.draining = false;
        it->second.state = EntryState::kActive;
        drainCv_.notify_all();
        return;
      }
      sink = it->second.sink;
      batch.swap(it->second.pendingMessages);
    }

    for (const jsonrpc::Message &msg : batch)
    {
      if (!sink || !sink->write(msg))
      {
        static_cast<void>(cancel(key.second, std::string_view(key.first)));
        const std::scoped_lock lock(mutex_);
        drainCv_.notify_all();
        return;
      }
    }
  }
}

auto SubscriptionRegistry::activate(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) -> bool
{
  std::vector<Key> keysToDrain;
  std::vector<Key> keysToWait;
  bool matched = false;
  {
    const std::scoped_lock lock(mutex_);
    for (auto &[key, entry] : subscriptions_)
    {
      if (!matches(key, requestId, stream) || entry.closed)
      {
        continue;
      }

      matched = true;
      if (entry.state == EntryState::kActive)
      {
        continue;
      }

      if (entry.state == EntryState::kPending && entry.pendingMessages.empty())
      {
        entry.state = EntryState::kActive;
        continue;
      }

      entry.state = EntryState::kActivating;
      if (!entry.draining)
      {
        entry.draining = true;
        keysToDrain.push_back(key);
      }
      else
      {
        keysToWait.push_back(key);
      }
    }
  }

  for (const Key &key : keysToDrain)
  {
    drainPendingKey(key);
  }

  if (!keysToWait.empty())
  {
    std::unique_lock<std::mutex> lock(mutex_);
    for (const Key &key : keysToWait)
    {
      drainCv_.wait(lock,
                    [this, &key]() -> bool
                    {
                      const auto it = subscriptions_.find(key);
                      return it == subscriptions_.end() || it->second.closed || !it->second.draining;
                    });
    }
  }

  return matched;
}

auto SubscriptionRegistry::isActive(const jsonrpc::RequestId &requestId, std::optional<std::string_view> stream) const -> bool
{
  const std::scoped_lock lock(mutex_);
  return std::any_of(subscriptions_.begin(),
                     subscriptions_.end(),
                     [&requestId, stream](const auto &item) -> bool
                     { return matches(item.first, requestId, stream) && item.second.state != EntryState::kPending && !item.second.closed; });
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
  std::vector<Key> overflowKeys;
  std::size_t activeDeliveries = 0;
  {
    const std::scoped_lock lock(mutex_);
    directJobs.reserve(subscriptions_.size());
    for (auto &[key, entry] : subscriptions_)
    {
      if (entry.closed || !predicate(entry))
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
          overflowKeys.push_back(key);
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

  for (const Key &overflowKey : overflowKeys)
  {
    static_cast<void>(cancel(overflowKey.second, std::string_view(overflowKey.first)));
  }

  for (const DirectDelivery &job : directJobs)
  {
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
    drainCv_.notify_all();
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
  std::vector<std::pair<std::shared_ptr<SubscriptionSink>, Completion>> closing;
  {
    const std::scoped_lock lock(mutex_);
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();)
    {
      if (it->second.closed || !matches(it->first, requestId, stream))
      {
        ++it;
        continue;
      }

      it->second.closed = true;
      closing.emplace_back(it->second.sink, std::move(it->second.completion));
      it = subscriptions_.erase(it);
    }
    drainCv_.notify_all();
  }
  for (const auto &closingEntry : closing)
  {
    const std::shared_ptr<SubscriptionSink> &sink = closingEntry.first;
    const Completion &completion = closingEntry.second;
    // Server-initiated teardown: cancelled notification, then final response.
    jsonrpc::Notification cancelled;
    cancelled.method = std::string(kCancelledNotificationMethod);
    jsonrpc::JsonValue cancelledParams = jsonrpc::JsonValue::object();
    cancelledParams[kRequestIdParamKey] = requestIdToJson(requestId);
    cancelled.params = std::move(cancelledParams);
    if (sink)
    {
      static_cast<void>(sink->write(jsonrpc::Message(std::move(cancelled))));
    }

    jsonrpc::JsonValue result = jsonrpc::JsonValue::object();
    result["resultType"] = std::string(kResultTypeComplete);
    jsonrpc::JsonValue meta = jsonrpc::JsonValue::object();
    meta[kSubscriptionIdMetaKey] = requestIdToJson(requestId);
    result[kMetaParamKey] = std::move(meta);

    const jsonrpc::Response finalResponse {jsonrpc::makeSuccessResponse(requestId, std::move(result))};
    if (sink)
    {
      std::visit([&sink](const auto &response) -> void { static_cast<void>(sink->write(jsonrpc::Message {response})); }, finalResponse);
    }

    if (completion)
    {
      completion(finalResponse);
    }
  }

  return !closing.empty();
}

auto SubscriptionRegistry::closeAll() -> std::size_t
{
  std::vector<Key> keys;
  {
    const std::scoped_lock lock(mutex_);
    keys.reserve(subscriptions_.size());
    for (const auto &[key, entry] : subscriptions_)
    {
      static_cast<void>(entry);
      keys.push_back(key);
    }
  }

  std::size_t closed = 0;
  for (const auto &key : keys)
  {
    if (close(key.second, std::string_view(key.first)))
    {
      ++closed;
    }
  }
  return closed;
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
