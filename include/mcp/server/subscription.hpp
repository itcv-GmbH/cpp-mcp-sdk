#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::server
{

inline constexpr std::string_view kSubscriptionsListenMethod {"subscriptions/listen", sizeof("subscriptions/listen") - 1};
inline constexpr std::string_view kSubscriptionsAcknowledgedNotificationMethod {"notifications/subscriptions/acknowledged", sizeof("notifications/subscriptions/acknowledged") - 1};
inline constexpr std::string_view kCancelledNotificationMethod {"notifications/cancelled", sizeof("notifications/cancelled") - 1};
inline constexpr std::string_view kToolsListChangedNotificationMethod {"notifications/tools/list_changed", sizeof("notifications/tools/list_changed") - 1};
inline constexpr std::string_view kPromptsListChangedNotificationMethod {"notifications/prompts/list_changed", sizeof("notifications/prompts/list_changed") - 1};
inline constexpr std::string_view kResourcesListChangedNotificationMethod {"notifications/resources/list_changed", sizeof("notifications/resources/list_changed") - 1};
inline constexpr std::string_view kResourcesUpdatedNotificationMethod {"notifications/resources/updated", sizeof("notifications/resources/updated") - 1};
inline constexpr std::string_view kSubscriptionIdMetaKey {"io.modelcontextprotocol/subscriptionId", sizeof("io.modelcontextprotocol/subscriptionId") - 1};

/**
 * @brief The set of notification types a client opts in to on a
 * `subscriptions/listen` request.
 *
 * Each notification type is opt-in; the server MUST NOT send notification
 * types the client has not explicitly requested.
 */
struct MCP_SDK_EXPORT SubscriptionFilter
{
  /// Receive `notifications/tools/list_changed` when tools change.
  bool toolsListChanged = false;
  /// Receive `notifications/prompts/list_changed` when prompts change.
  bool promptsListChanged = false;
  /// Receive `notifications/resources/list_changed` when the resource list changes.
  bool resourcesListChanged = false;
  /// Receive `notifications/resources/updated` for these resource URIs.
  std::vector<std::string> resourceSubscriptions;
  /// Receive `notifications/tasks` for these task ids (io.modelcontextprotocol/tasks extension).
  std::vector<std::string> taskIds;
};

/// Parse a `SubscriptionFilter` from a JSON-RPC params `notifications` object.
/// Returns nullopt with `error` set when the value is not a well-formed filter.
MCP_SDK_EXPORT auto parseSubscriptionFilter(const jsonrpc::JsonValue &value, std::string &error) -> std::optional<SubscriptionFilter>;

/// Serialize a filter to its JSON wire form (only opted-in types appear).
MCP_SDK_EXPORT auto subscriptionFilterToJson(const SubscriptionFilter &filter) -> jsonrpc::JsonValue;

/**
 * @brief Compute the subset of `requested` the server agreed to honor.
 *
 * Booleans are intersected. `resourceSubscriptions` is honored wholesale
 * (all requested URIs) when the server advertises the `resources.subscribe`
 * capability (represented by a non-empty `supported.resourceSubscriptions`),
 * and dropped entirely otherwise.
 */
MCP_SDK_EXPORT auto intersectSubscriptionFilters(const SubscriptionFilter &requested, const SubscriptionFilter &supported) -> SubscriptionFilter;

/// True when no notification type is opted in.
MCP_SDK_EXPORT auto isSubscriptionFilterEmpty(const SubscriptionFilter &filter) -> bool;

}  // namespace mcp::server
