#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace mcp::server
{

/**
 * @brief Settings of a task a tool handler creates with
 * CallToolResult::runAsTask (io.modelcontextprotocol/tasks, 2026-07-28).
 */
struct ToolTaskOptions
{
  /// Time-to-live in milliseconds from `createdAt`; the server MAY discard
  /// the task afterwards (`tasks/get` then answers -32602). Unset applies
  /// ServerConfiguration::defaultTaskTtl (unlimited when that is unset).
  std::optional<std::int64_t> ttlMs;
  /// Suggested polling interval in milliseconds. Unset applies
  /// ServerConfiguration::defaultTaskPollInterval.
  std::optional<std::int64_t> pollIntervalMs;
  /// `statusMessage` of the freshly created (`working`) task.
  std::optional<std::string> statusMessage = std::string("The operation is now in progress.");
};

}  // namespace mcp::server
