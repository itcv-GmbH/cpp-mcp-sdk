#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/sdk/meta.hpp>

namespace mcp::util
{

inline constexpr std::string_view kRelatedTaskMetadataKey = "io.modelcontextprotocol/related-task";

// The `io.modelcontextprotocol/tasks` extension (2026-07-28 stateless
// protocol). Clients declare support in the `extensions` field of the
// per-request `io.modelcontextprotocol/clientCapabilities`; servers
// advertise it in `capabilities.extensions` of `server/discover`.
inline constexpr std::string_view kTasksExtensionId = mcp::sdk::kExtensionTasksId;

// `_meta` key carrying the client's per-request capability declaration.
inline constexpr std::string_view kClientCapabilitiesMetaKey = mcp::sdk::kMetaClientCapabilitiesKey;

// Modern (extension) task methods. `tasks/update` is new; `tasks/list` and
// `tasks/result` do not exist in the extension and remain legacy-only.
inline constexpr std::string_view kTasksGetMethod = "tasks/get";
inline constexpr std::string_view kTasksUpdateMethod = "tasks/update";
inline constexpr std::string_view kTasksCancelMethod = "tasks/cancel";
inline constexpr std::string_view kTasksResultMethod = "tasks/result";
inline constexpr std::string_view kTasksListMethod = "tasks/list";

// Modern status notifications are `notifications/tasks` delivered over the
// `subscriptions/listen` stream; the legacy `notifications/tasks/status`
// notification is preserved for pre-2026-07-28 peers.
inline constexpr std::string_view kModernTasksStatusNotificationMethod = "notifications/tasks";
inline constexpr std::string_view kLegacyTasksStatusNotificationMethod = "notifications/tasks/status";

// Reserved `resultType` values. The extension introduces "task"; the core
// values "complete"/"input_required" are aliased from mcp::sdk for a single
// source of truth.
inline constexpr std::string_view kTaskResultTypeComplete = mcp::sdk::kResultTypeComplete;
inline constexpr std::string_view kTaskResultTypeInputRequired = mcp::sdk::kResultTypeInputRequired;
inline constexpr std::string_view kTaskResultTypeTask = mcp::sdk::kResultTypeTask;

// Builds an `extensions` settings map declaring support for the tasks
// extension with no extension-specific settings (`{}`). Clients place this
// in `io.modelcontextprotocol/clientCapabilities.extensions` for per-request
// negotiation; servers place it in `server/discover` capabilities.
MCP_SDK_EXPORT auto makeTasksExtensionSettings() -> mcp::sdk::ExtensionsMap;

enum class TaskStatus : std::uint8_t
{
  kWorking,
  kInputRequired,
  kCompleted,
  kFailed,
  kCancelled,
};

MCP_SDK_EXPORT auto toString(TaskStatus status) -> std::string_view;
MCP_SDK_EXPORT auto taskStatusFromString(std::string_view status) -> std::optional<TaskStatus>;
MCP_SDK_EXPORT auto isTerminalTaskStatus(TaskStatus status) -> bool;
MCP_SDK_EXPORT auto isValidTaskStatusTransition(TaskStatus from, TaskStatus targetStatus) -> bool;

}  // namespace mcp::util
