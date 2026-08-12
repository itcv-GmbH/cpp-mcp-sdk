#pragma once

#include <optional>
#include <string>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/util/task.hpp>
#include <mcp/util/task_store_error.hpp>

namespace mcp::util
{

// Result of a worker waiting for task input (`waitForTaskInput`). Returned
// once the task leaves `input_required` (all outstanding requests answered,
// or the task moved to another status / expired).
struct TaskInputResult
{
  TaskStoreError error = TaskStoreError::kNone;
  std::optional<std::string> errorMessage;
  Task task;
  // Responses collected for the outstanding input requests, keyed by the
  // same identifiers the server issued in `inputRequests`. Empty when the
  // task left `input_required` without any responses being collected.
  std::optional<jsonrpc::JsonValue> inputResponses;
  // Opaque server-owned request state attached when the server moved the
  // task to `input_required`. Never serialized to the wire; meaningful only
  // to the server for correlating and validating responses.
  std::optional<std::string> requestState;
};

}  // namespace mcp::util
