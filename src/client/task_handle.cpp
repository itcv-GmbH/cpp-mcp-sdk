#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

#include "mcp/client/task_handle.hpp"

#include "mcp/jsonrpc/types.hpp"
#include "mcp/util/task.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::client
{

namespace
{

constexpr std::string_view kFormatKey = "format";
constexpr std::string_view kFormatValue = "mcp-cpp-sdk/task-handle/v1";

auto requireString(const jsonrpc::JsonValue &json, std::string_view key) -> std::string  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  if (!json.contains(key) || !json[key].is_string())
  {
    throw std::invalid_argument("Task handle requires string '" + std::string(key) + "'");
  }
  return json[key].as<std::string>();
}

auto optionalInteger(const jsonrpc::JsonValue &json, std::string_view key) -> std::optional<std::int64_t>  // NOLINT(llvm-prefer-static-over-anonymous-namespace)
{
  if (!json.contains(key) || json[key].is_null())
  {
    return std::nullopt;
  }
  if (!json[key].is_int64())
  {
    throw std::invalid_argument("Task handle '" + std::string(key) + "' must be an integer or null");
  }
  return json[key].as<std::int64_t>();
}

}  // namespace

auto TaskHandle::toJson() const -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue json = jsonrpc::JsonValue::object();
  json[kFormatKey] = std::string(kFormatValue);
  json["method"] = method;
  json["taskId"] = task.taskId;
  json["status"] = std::string(util::toString(task.status));
  if (task.statusMessage.has_value())
  {
    json["statusMessage"] = *task.statusMessage;
  }
  json["createdAt"] = task.createdAt;
  json["lastUpdatedAt"] = task.lastUpdatedAt;
  json["ttlMs"] = task.ttl.has_value() ? jsonrpc::JsonValue(*task.ttl) : jsonrpc::JsonValue::null();
  if (task.pollInterval.has_value())
  {
    json["pollIntervalMs"] = *task.pollInterval;
  }

  jsonrpc::JsonValue answered = jsonrpc::JsonValue::array();
  for (const std::string &key : answeredInputKeys)
  {
    answered.push_back(key);
  }
  json["answeredInputKeys"] = std::move(answered);
  return json;
}

auto TaskHandle::fromJson(const jsonrpc::JsonValue &json) -> TaskHandle
{
  if (!json.is_object() || requireString(json, kFormatKey) != kFormatValue)
  {
    throw std::invalid_argument("Not a serialized task handle");
  }

  TaskHandle handle;
  handle.method = requireString(json, "method");
  handle.task.taskId = requireString(json, "taskId");
  if (handle.task.taskId.empty())
  {
    throw std::invalid_argument("Task handle requires a non-empty taskId");
  }

  const std::optional<util::TaskStatus> status = util::taskStatusFromString(requireString(json, "status"));
  if (!status.has_value())
  {
    throw std::invalid_argument("Task handle has an unknown status");
  }
  handle.task.status = *status;
  if (json.contains("statusMessage"))
  {
    handle.task.statusMessage = requireString(json, "statusMessage");
  }
  handle.task.createdAt = requireString(json, "createdAt");
  handle.task.lastUpdatedAt = requireString(json, "lastUpdatedAt");
  handle.task.ttl = optionalInteger(json, "ttlMs");
  handle.task.pollInterval = optionalInteger(json, "pollIntervalMs");

  if (json.contains("answeredInputKeys"))
  {
    if (!json["answeredInputKeys"].is_array())
    {
      throw std::invalid_argument("Task handle 'answeredInputKeys' must be an array of strings");
    }
    for (const auto &key : json["answeredInputKeys"].array_range())
    {
      if (!key.is_string())
      {
        throw std::invalid_argument("Task handle 'answeredInputKeys' must be an array of strings");
      }
      handle.answeredInputKeys.insert(key.as<std::string>());
    }
  }

  return handle;
}

}  // namespace mcp::client
