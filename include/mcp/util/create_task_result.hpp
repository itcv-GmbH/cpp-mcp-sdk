#pragma once

#include <optional>
#include <string_view>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/util/task.hpp>

namespace mcp::util
{

struct CreateTaskResult
{
  Task task;
  std::optional<jsonrpc::JsonValue> metadata;
};
MCP_SDK_EXPORT auto createTaskResultToJson(const CreateTaskResult &result) -> jsonrpc::JsonValue;

// Modern (2026-07-28 tasks extension) encoding: `resultType: "task"` with
// the task fields flat at the top level (`CreateTaskResult = Result & Task`).
MCP_SDK_EXPORT auto createTaskResultToJsonModern(const CreateTaskResult &result) -> jsonrpc::JsonValue;

MCP_SDK_EXPORT auto injectRelatedTaskMetadata(jsonrpc::JsonValue &resultObject, std::string_view taskId) -> void;

}  // namespace mcp::util
