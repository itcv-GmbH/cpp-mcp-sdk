#pragma once

#include <set>
#include <string>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/util/task.hpp>

namespace mcp::client
{

/**
 * @brief Client-side handle of a task a server created
 * (io.modelcontextprotocol/tasks, 2026-07-28 `CreateTaskResult`).
 *
 * Persist it with toJson() to resume polling after a restart (tasks.md "Task
 * Polling": clients SHOULD persist task ids). `answeredInputKeys` remembers
 * the `inputRequests` keys already answered, so a resumed client never
 * presents or answers the same request twice.
 */
struct MCP_SDK_EXPORT TaskHandle
{
  /// Method of the request the task augments (`tools/call`).
  std::string method = "tools/call";
  /// Last observed task state (status, timestamps, ttlMs, pollIntervalMs,
  /// statusMessage). Status payloads (result, error, inputRequests) are not
  /// persisted.
  util::Task task;
  /// `inputRequests` keys this client already answered with `tasks/update`.
  std::set<std::string> answeredInputKeys;

  [[nodiscard]] auto taskId() const noexcept -> const std::string & { return task.taskId; }

  /// Serializes the handle (a JSON object; no secrets are stored).
  [[nodiscard]] auto toJson() const -> jsonrpc::JsonValue;
  /// Restores a handle written by toJson().
  /// @throws std::invalid_argument for a malformed document.
  static auto fromJson(const jsonrpc::JsonValue &json) -> TaskHandle;
};

}  // namespace mcp::client
