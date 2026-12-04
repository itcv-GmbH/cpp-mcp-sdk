#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace mcp::util
{

/// Changes to a non-terminal task's metadata without a status change
/// (TaskStore::updateTaskMetadata). An outer empty optional leaves the field
/// unchanged; an inner empty optional clears it.
struct TaskMetadataUpdate
{
  /// New `statusMessage`.
  std::optional<std::optional<std::string>> statusMessage;
  /// New time-to-live in milliseconds, counted from `createdAt`; cleared
  /// means unlimited.
  std::optional<std::optional<std::int64_t>> ttl;
  /// New suggested polling interval in milliseconds.
  std::optional<std::optional<std::int64_t>> pollInterval;
};

}  // namespace mcp::util
