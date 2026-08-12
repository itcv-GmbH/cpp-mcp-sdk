#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/util/task_status.hpp>

namespace mcp::util
{

struct Task
{
  std::string taskId;
  TaskStatus status = TaskStatus::kWorking;
  std::optional<std::string> statusMessage;
  std::string createdAt;
  std::string lastUpdatedAt;
  std::optional<std::int64_t> ttl;
  std::optional<std::int64_t> pollInterval;

  // Modern (2026-07-28 tasks extension) status-specific payloads, inlined
  // by `detailedTaskToJson` for `tasks/get` responses and
  // `notifications/tasks` notifications. Legacy serialization (`taskToJson`)
  // never emits these fields.
  std::optional<jsonrpc::JsonValue> inputRequests;  // status == kInputRequired
  std::optional<jsonrpc::JsonValue> result;  // status == kCompleted
  std::optional<JsonRpcError> error;  // status == kFailed
};

MCP_SDK_EXPORT auto taskToJson(const Task &task) -> jsonrpc::JsonValue;

// Modern wire encoding: flat `Task` fields with the status payload inlined.
// `ttlMs` is always present (null when unlimited); `pollIntervalMs` is
// emitted only when set. Used by `tasks/get` responses and
// `notifications/tasks` notifications.
MCP_SDK_EXPORT auto detailedTaskToJson(const Task &task) -> jsonrpc::JsonValue;

// Parses a modern detailed task object (as produced by `detailedTaskToJson`).
// Returns std::nullopt when `value` is not a valid task object.
MCP_SDK_EXPORT auto parseDetailedTask(const jsonrpc::JsonValue &value) -> std::optional<Task>;

}  // namespace mcp::util
