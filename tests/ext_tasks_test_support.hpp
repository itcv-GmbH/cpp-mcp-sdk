#pragma once

// Shared fixtures of the TSK (io.modelcontextprotocol/tasks) tests: modern
// request builders, a task store that reports changes, and bounded waits.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/util/all.hpp>

namespace tsk_test
{

using mcp::jsonrpc::JsonValue;

inline constexpr std::chrono::seconds kBoundedWait {10};

/// `_meta` of a 2026-07-28 request. @p capabilities is the client capability
/// object; @p declareTasks adds the io.modelcontextprotocol/tasks extension.
inline auto modernMeta(bool declareTasks, JsonValue capabilities = JsonValue::object()) -> JsonValue
{
  if (declareTasks)
  {
    if (!capabilities.contains("extensions"))
    {
      capabilities["extensions"] = JsonValue::object();
    }
    capabilities["extensions"][std::string(mcp::util::kTasksExtensionId)] = JsonValue::object();
  }

  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(capabilities);
  return meta;
}

inline auto modernRequest(std::int64_t id, std::string method, JsonValue params, bool declareTasks = true, JsonValue capabilities = JsonValue::object()) -> mcp::jsonrpc::Request
{
  params["_meta"] = modernMeta(declareTasks, std::move(capabilities));
  mcp::jsonrpc::Request request;
  request.id = id;
  request.method = std::move(method);
  request.params = std::move(params);
  return request;
}

inline auto elicitationCapabilities() -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  capabilities["elicitation"] = JsonValue::object();
  return capabilities;
}

/// A form-mode `elicitation/create` input request asking for a name.
inline auto nameElicitation() -> JsonValue
{
  return JsonValue::parse(
    R"({"method":"elicitation/create","params":{"mode":"form","message":"Your name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}})");
}

inline auto acceptedName(std::string name) -> JsonValue
{
  JsonValue response = JsonValue::object();
  response["action"] = "accept";
  response["content"] = JsonValue::object();
  response["content"]["name"] = std::move(name);
  return response;
}

inline auto successResult(const mcp::jsonrpc::Response &response) -> JsonValue
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response).result;
}

inline auto errorOf(const mcp::jsonrpc::Response &response) -> mcp::JsonRpcError
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::ErrorResponse>(response));
  return std::get<mcp::jsonrpc::ErrorResponse>(response).error;
}

/// TaskStore forwarding to an InMemoryTaskStore that lets a test wait,
/// without sleeping, until a task reaches a status.
class ObservedTaskStore final : public mcp::util::TaskStore
{
public:
  explicit ObservedTaskStore(mcp::util::InMemoryTaskStoreOptions options = {})
    : inner_(std::make_shared<mcp::util::InMemoryTaskStore>(std::move(options)))
  {
  }

  /// Blocks (bounded) until @p taskId has @p status; false on timeout.
  auto waitForStatus(const std::string &taskId, mcp::util::TaskStatus status) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock,
                               kBoundedWait,
                               [this, &taskId, status]() -> bool
                               {
                                 const auto entry = statuses_.find(taskId);
                                 return entry != statuses_.end() && entry->second == status;
                               });
  }

  /// Blocks (bounded) until the store holds at least @p count tasks created.
  auto waitForCreated(std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, kBoundedWait, [this, count]() -> bool { return created_.size() >= count; });
  }

  [[nodiscard]] auto createdTaskIds() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return created_;
  }

  /// Every `inputRequests` object surfaced, in order.
  [[nodiscard]] auto surfacedInputRequests() const -> std::vector<JsonValue>
  {
    const std::scoped_lock lock(mutex_);
    return surfaced_;
  }

  /// Blocks (bounded) until @p count inputRequests objects were surfaced.
  auto waitForSurfaced(std::size_t count) -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, kBoundedWait, [this, count]() -> bool { return surfaced_.size() >= count; });
  }

  auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return record(inner_->createTask(std::move(options)), true); }
  auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner_->getTask(taskId, authContext); }
  auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner_->listTasks(authContext); }
  auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return record(inner_->updateTaskStatus(taskId, status, std::move(statusMessage), authContext));
  }
  auto setTaskResult(std::string_view taskId,
                     mcp::util::TaskStatus terminalStatus,
                     std::optional<std::string> statusMessage,
                     JsonValue result,
                     const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    return record(inner_->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext));
  }
  auto setTaskError(std::string_view taskId,
                    mcp::util::TaskStatus terminalStatus,
                    std::optional<std::string> statusMessage,
                    mcp::JsonRpcError error,
                    const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    return record(inner_->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext));
  }
  auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return record(inner_->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext));
  }
  auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
  {
    return inner_->waitForTaskTerminal(taskId, authContext);
  }
  auto onTaskTerminal(std::string_view taskId,
                      const std::optional<std::string> &authContext,
                      ::mcp::detail::Completion<::mcp::util::TaskTerminalResult> completion) -> void override
  {
    inner_->onTaskTerminal(taskId, authContext, std::move(completion));
  }
  auto setTaskInputRequired(std::string_view taskId,
                            JsonValue inputRequests,
                            std::optional<std::string> requestState,
                            std::optional<std::string> statusMessage,
                            const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    const mcp::util::TaskRecordResult result = inner_->setTaskInputRequired(taskId, std::move(inputRequests), std::move(requestState), std::move(statusMessage), authContext);
    if (result.error == mcp::util::TaskStoreError::kNone && result.task.inputRequests.has_value())
    {
      const std::scoped_lock lock(mutex_);
      surfaced_.push_back(*result.task.inputRequests);
    }
    return record(result);
  }
  auto applyTaskInputResponses(std::string_view taskId, const JsonValue &inputResponses, const std::optional<std::string> &authContext) -> mcp::util::TaskInputUpdateResult override
  {
    return inner_->applyTaskInputResponses(taskId, inputResponses, authContext);
  }
  auto waitForTaskInput(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskInputResult override
  {
    return inner_->waitForTaskInput(taskId, authContext);
  }
  auto updateTaskMetadata(std::string_view taskId, const mcp::util::TaskMetadataUpdate &update, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return record(inner_->updateTaskMetadata(taskId, update, authContext));
  }

  /// Bounded wait for a terminal state (the store's own wait is unbounded).
  auto awaitTerminal(const std::string &taskId, const std::optional<std::string> &authContext = std::nullopt) -> mcp::util::TaskTerminalResult
  {
    auto promise = std::make_shared<std::promise<mcp::util::TaskTerminalResult>>();
    std::future<mcp::util::TaskTerminalResult> future = promise->get_future();
    std::thread([inner = inner_, taskId, authContext, promise]() -> void { promise->set_value(inner->waitForTaskTerminal(taskId, authContext)); }).detach();
    REQUIRE(future.wait_for(kBoundedWait) == std::future_status::ready);
    return future.get();
  }

private:
  auto record(mcp::util::TaskRecordResult result, bool created = false) -> mcp::util::TaskRecordResult
  {
    if (result.error == mcp::util::TaskStoreError::kNone)
    {
      {
        const std::scoped_lock lock(mutex_);
        statuses_[result.task.taskId] = result.task.status;
        if (created)
        {
          created_.push_back(result.task.taskId);
        }
      }
      condition_.notify_all();
    }
    return result;
  }

  std::shared_ptr<mcp::util::InMemoryTaskStore> inner_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  std::unordered_map<std::string, mcp::util::TaskStatus> statuses_;
  std::vector<std::string> created_;
  std::vector<JsonValue> surfaced_;
};

/// A one-shot gate a tool's work blocks on until the test opens it.
class Gate
{
public:
  auto open() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    condition_.notify_all();
  }

  auto wait() -> bool
  {
    std::unique_lock<std::mutex> lock(mutex_);
    return condition_.wait_for(lock, kBoundedWait, [this]() -> bool { return open_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable condition_;
  bool open_ = false;
};

/// Server with tools and (optionally) the tasks extension enabled.
inline auto makeServer(const std::shared_ptr<ObservedTaskStore> &store, bool enableTasks = true, const std::function<void(mcp::server::ServerConfiguration &)> &adjust = {})
  -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  if (enableTasks)
  {
    configuration.capabilities.setExtension(std::string(mcp::util::kTasksExtensionId));
  }
  configuration.taskStore = store;
  if (adjust)
  {
    adjust(configuration);
  }
  return mcp::server::Server::create(std::move(configuration));
}

inline auto objectSchema() -> JsonValue
{
  return JsonValue::parse(R"({"type":"object"})");
}

inline auto registerTool(mcp::server::Server &server, std::string name, mcp::server::ToolHandler handler, std::optional<std::string> taskSupport = std::nullopt) -> void
{
  mcp::server::ToolDefinition definition;
  definition.name = std::move(name);
  definition.inputSchema = objectSchema();
  if (taskSupport.has_value())
  {
    definition.execution = JsonValue::object();
    (*definition.execution)["taskSupport"] = *taskSupport;
  }
  server.registerTool(std::move(definition), std::move(handler));
}

inline auto callTool(mcp::server::Server &server,
                     std::int64_t id,
                     const std::string &tool,
                     JsonValue arguments = JsonValue::object(),
                     bool declareTasks = true,
                     const std::optional<std::string> &authContext = std::nullopt,
                     JsonValue capabilities = JsonValue::object()) -> mcp::jsonrpc::Response
{
  JsonValue params = JsonValue::object();
  params["name"] = tool;
  params["arguments"] = std::move(arguments);
  mcp::jsonrpc::RequestContext context;
  context.authContext = authContext;
  return server.handleRequest(context, modernRequest(id, "tools/call", std::move(params), declareTasks, std::move(capabilities))).get();
}

inline auto taskRequest(mcp::server::Server &server,
                        std::int64_t id,
                        const std::string &method,
                        const std::string &taskId,
                        const std::optional<std::string> &authContext = std::nullopt,
                        JsonValue extraParams = JsonValue::object(),
                        bool declareTasks = true) -> mcp::jsonrpc::Response
{
  extraParams["taskId"] = taskId;
  mcp::jsonrpc::RequestContext context;
  context.authContext = authContext;
  return server.handleRequest(context, modernRequest(id, method, std::move(extraParams), declareTasks)).get();
}

}  // namespace tsk_test
