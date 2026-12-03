#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "mcp/server/tool_task_context.hpp"

#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/mrtr/types.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/tool_call_error.hpp"
#include "mcp/util/task_input_result.hpp"
#include "mcp/util/task_metadata_update.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_record_result.hpp"
#include "mcp/util/task_status.hpp"
#include "mcp/util/task_store_error.hpp"

namespace mcp::server
{

ToolTaskContext::ToolTaskContext(std::string taskId,
                                 jsonrpc::RequestContext requestContext,
                                 std::string toolName,
                                 jsonrpc::JsonValue arguments,
                                 std::shared_ptr<util::TaskReceiver> receiver,
                                 std::shared_ptr<const std::atomic<bool>> serverDestroyed)
  : taskId_(std::move(taskId))
  , requestContext_(std::move(requestContext))
  , toolName_(std::move(toolName))
  , arguments_(std::move(arguments))
  , receiver_(std::move(receiver))
  , serverDestroyed_(std::move(serverDestroyed))
{
}

auto ToolTaskContext::isServerDestroyed() const noexcept -> bool
{
  return serverDestroyed_ && serverDestroyed_->load(std::memory_order_acquire);
}

auto ToolTaskContext::taskId() const noexcept -> const std::string &
{
  return taskId_;
}

auto ToolTaskContext::requestContext() const noexcept -> const jsonrpc::RequestContext &
{
  return requestContext_;
}

auto ToolTaskContext::toolName() const noexcept -> const std::string &
{
  return toolName_;
}

auto ToolTaskContext::arguments() const noexcept -> const jsonrpc::JsonValue &
{
  return arguments_;
}

auto ToolTaskContext::setStatusMessage(std::optional<std::string> statusMessage) -> bool
{
  if (!receiver_ || isServerDestroyed())
  {
    return false;
  }

  util::TaskMetadataUpdate update;
  update.statusMessage = std::move(statusMessage);
  return receiver_->updateTaskMetadata(requestContext_, taskId_, update).error == util::TaskStoreError::kNone;
}

auto ToolTaskContext::setTtl(std::optional<std::int64_t> ttlMs) -> bool
{
  if (!receiver_ || isServerDestroyed())
  {
    return false;
  }

  util::TaskMetadataUpdate update;
  update.ttl = ttlMs;
  return receiver_->updateTaskMetadata(requestContext_, taskId_, update).error == util::TaskStoreError::kNone;
}

auto ToolTaskContext::setPollInterval(std::optional<std::int64_t> pollIntervalMs) -> bool
{
  if (!receiver_ || isServerDestroyed())
  {
    return false;
  }

  util::TaskMetadataUpdate update;
  update.pollInterval = pollIntervalMs;
  return receiver_->updateTaskMetadata(requestContext_, taskId_, update).error == util::TaskStoreError::kNone;
}

auto ToolTaskContext::supportsInputRequest(const jsonrpc::JsonValue &inputRequest) const -> bool
{
  mrtr::InputRequests single;
  single.emplace("request", inputRequest);
  mrtr::InputRequests kept;
  jsonrpc::JsonValue requiredCapabilities;
  return detail::filterInputRequestsByClientCapabilities(single, requestContext_.clientCapabilities, kept, requiredCapabilities) && requiredCapabilities.empty();
}

auto ToolTaskContext::requestInput(mrtr::InputRequests inputRequests, std::optional<std::string> statusMessage) -> std::optional<mrtr::InputResponses>
{
  if (!receiver_ || isServerDestroyed())
  {
    return std::nullopt;
  }

  if (inputRequests.empty())
  {
    throw ToolCallError(jsonrpc::makeInvalidParamsError(std::nullopt, "A task input request needs at least one inputRequests entry"));
  }

  // A server MUST NOT send inputRequests the client did not declare (core
  // 2026-07-28 multi round-trip requests); the check uses the capabilities
  // of the request that created the task.
  mrtr::InputRequests kept;
  jsonrpc::JsonValue requiredCapabilities;
  if (!detail::filterInputRequestsByClientCapabilities(inputRequests, requestContext_.clientCapabilities, kept, requiredCapabilities))
  {
    throw ToolCallError(jsonrpc::makeInvalidParamsError(std::nullopt, "A task input request is malformed or of an unknown kind"));
  }

  if (!requiredCapabilities.empty())
  {
    throw ToolCallError(detail::makeMissingInputCapabilityError(std::move(requiredCapabilities)));
  }

  jsonrpc::JsonValue requestsJson = jsonrpc::JsonValue::object();
  for (auto &[key, value] : inputRequests)
  {
    requestsJson[key] = std::move(value);
  }

  const util::TaskRecordResult requested = receiver_->requestTaskInput(requestContext_, taskId_, std::move(requestsJson), std::nullopt, std::move(statusMessage));
  if (requested.error == util::TaskStoreError::kInputKeyReused)
  {
    throw ToolCallError(jsonrpc::makeInvalidParamsError(std::nullopt, requested.errorMessage.value_or("An inputRequests key was reused within the task")));
  }

  if (requested.error != util::TaskStoreError::kNone)
  {
    // Cancelled, expired or finished meanwhile.
    return std::nullopt;
  }

  const util::TaskInputResult answered = receiver_->waitForTaskInput(requestContext_, taskId_);
  if (answered.error != util::TaskStoreError::kNone || answered.task.status != util::TaskStatus::kInputRequired || !answered.inputResponses.has_value())
  {
    return std::nullopt;
  }

  mrtr::InputResponses responses;
  for (const auto &entry : answered.inputResponses->object_range())
  {
    responses.emplace(std::string(entry.key()), entry.value());
  }

  if (isServerDestroyed() || receiver_->updateTaskStatus(requestContext_, taskId_, util::TaskStatus::kWorking).error != util::TaskStoreError::kNone)
  {
    return std::nullopt;
  }

  return responses;
}

auto ToolTaskContext::isCancelled() const -> bool
{
  return receiver_ && receiver_->isCancellationRequested(taskId_);
}

auto ToolTaskContext::onCancel(std::function<void()> callback) -> bool
{
  return receiver_ && receiver_->onCancellation(taskId_, std::move(callback));
}

auto ToolTaskContext::waitForCancellation(std::chrono::milliseconds timeout) const -> bool
{
  if (!receiver_)
  {
    // Inline context: never cancelled, but keep the documented wait.
    std::this_thread::sleep_for(timeout);
    return false;
  }

  return receiver_->waitForCancellation(taskId_, timeout);
}

}  // namespace mcp::server
